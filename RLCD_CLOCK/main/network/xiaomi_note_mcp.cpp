// 小米笔记/待办 MCP 工具处理器 — 路由 self.notes.* 到 note/todo 后端。
//
// 设计原则（拟人化场景驱动）：
//   · 工具描述已引导 LLM 做摘要/追问/鼓励，handler 只负责返回结构化数据
//   · 读操作走 snapshot（同步后本地缓存，快）；写操作走异步队列（慢但可靠）
//   · create_todo/create_note 是同步 HTTP（LLM 会等结果后才说话）
//   · complete_todo 系列走异步写队列，立即返回"已提交"，LLM 告知用户即可
#include "xiaozhi_mcp.h"

#include "xiaomi_note_client.h"
#include "xiaomi_note_state.h"
#include "xiaomi_todo_xfer.h"

#include <cJSON.h>
#include <esp_attr.h>
#include <esp_log.h>

#include <cstring>
#include <cstdio>
#include <ctime>

namespace {

constexpr char kTag[] = "notes_mcp";
uint32_t s_notes_seq = 0;

// ── 工具名（与 xiaozhi_mcp_schema.h 保持一致）────────────────────
constexpr char kToolGetTodoList[] = "self.notes.get_todo_list";
constexpr char kToolGetTodoStats[] = "self.notes.get_todo_stats";
constexpr char kToolCompleteTodo[] = "self.notes.complete_todo";
constexpr char kToolCompleteAll[] = "self.notes.complete_all_todos";
constexpr char kToolGetLatestNote[] = "self.notes.get_latest_note";
constexpr char kToolSearchNotes[] = "self.notes.search_notes";
constexpr char kToolReadNote[] = "self.notes.read_note";
constexpr char kToolCreateTodo[] = "self.notes.create_todo";
constexpr char kToolCreateNote[] = "self.notes.create_note";

// ── 辅助：从 snapshot 中筛选 ───────────────────────────────────

struct MatchResult {
    const XiaomiNoteEntry *entry = nullptr;
    int index = -1;
};

// 模糊匹配：query 与 subject/snippet 做子串匹配（大小写不敏感的近似）
// 找不到精确匹配时退化为"包含 query 首字符"的第一条
MatchResult find_entry_by_query(const XiaomiNoteSnapshot &snap,
                                const char *query,
                                uint8_t type_filter,  // 0xFF = 不过滤
                                bool unfinished_only)
{
    MatchResult best;
    if (!query || !query[0]) return best;

    // 第一轮：精确子串匹配
    for (size_t i = 0; i < snap.count; i++) {
        const XiaomiNoteEntry &e = snap.entries[i];
        if (e.status != 0) continue;  // 跳过已删除
        if (type_filter != 0xFF && e.type != type_filter) continue;
        if (unfinished_only && e.is_finish) continue;
        if (strstr(e.subject, query) || strstr(e.snippet, query)) {
            best.entry = &e;
            best.index = static_cast<int>(i);
            return best;
        }
    }
    // 第二轮：单字/短词模糊
    for (size_t i = 0; i < snap.count; i++) {
        const XiaomiNoteEntry &e = snap.entries[i];
        if (e.status != 0) continue;
        if (type_filter != 0xFF && e.type != type_filter) continue;
        if (unfinished_only && e.is_finish) continue;
        // 检查 query 的每个字符是否出现在 subject 中（适合中文短词）
        bool partial = true;
        for (const char *p = query; *p; p++) {
            if (!strchr(e.subject, *p) && !strchr(e.snippet, *p)) {
                partial = false;
                break;
            }
        }
        if (partial) {
            best.entry = &e;
            best.index = static_cast<int>(i);
            return best;
        }
    }
    return best;
}

// ── get_todo_list ──────────────────────────────────────────────

bool handle_get_todo_list(char *result, size_t result_len)
{
    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    cJSON *root = cJSON_CreateObject();
    if (!root) return false;

    cJSON *todos = cJSON_CreateArray();
    if (!todos) { cJSON_Delete(root); return false; }

    int total = 0, done = 0;
    for (size_t i = 0; i < snap.count; i++) {
        const XiaomiNoteEntry &e = snap.entries[i];
        if (e.status != 0) continue;
        if (e.type != kNoteTypeTodo && e.type != kNoteTypeTodoChecklist) continue;
        total++;
        if (e.is_finish) done++;

        cJSON *item = cJSON_CreateObject();
        if (!item) continue;
        cJSON_AddNumberToObject(item, "index", i);
        cJSON_AddStringToObject(item, "title", e.subject);
        cJSON_AddBoolToObject(item, "done", e.is_finish != 0);
        cJSON_AddItemToArray(todos, item);
    }

    cJSON_AddNumberToObject(root, "total", total);
    cJSON_AddNumberToObject(root, "done", done);
    cJSON_AddItemToObject(root, "todos", todos);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return false;
    snprintf(result, result_len, "%s", json);
    cJSON_free(json);
    return true;
}

// ── get_todo_stats ─────────────────────────────────────────────

bool handle_get_todo_stats(char *result, size_t result_len)
{
    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    int total = 0, done = 0;
    for (size_t i = 0; i < snap.count; i++) {
        const XiaomiNoteEntry &e = snap.entries[i];
        if (e.status != 0) continue;
        if (e.type != kNoteTypeTodo && e.type != kNoteTypeTodoChecklist) continue;
        total++;
        if (e.is_finish) done++;
    }
    snprintf(result, result_len,
             "{\"total\":%d,\"done\":%d,\"remaining\":%d}",
             total, done, total - done);
    return true;
}

// ── complete_todo（单条）────────────────────────────────────────

bool handle_complete_todo(const char *query, char *result, size_t result_len)
{
    if (!query || !query[0]) {
        snprintf(result, result_len, "{\"error\":\"missing query\"}");
        return false;
    }
    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    MatchResult m = find_entry_by_query(snap, query,
                                        0xFF, true /*unfinished only*/);
    if (!m.entry) {
        // 也尝试匹配已完成的（用户可能想取消勾选）
        m = find_entry_by_query(snap, query, 0xFF, false);
        if (!m.entry) {
            snprintf(result, result_len,
                     "{\"error\":\"no matching todo found for '%s'\"}", query);
            return false;
        }
    }
    if (m.entry->type != kNoteTypeTodo && m.entry->type != kNoteTypeTodoChecklist) {
        snprintf(result, result_len,
                 "{\"error\":\"'%s' is not a todo item\"}", m.entry->subject);
        return false;
    }
    // 切换完成态：已完成→取消，未完成→勾选
    const bool new_finish = !m.entry->is_finish;
    xiaomi_note_request_todo_write(m.entry->id, SIZE_MAX, new_finish);
    snprintf(result, result_len,
             "{\"ok\":true,\"title\":\"%s\",\"now_done\":%s}",
             m.entry->subject, new_finish ? "true" : "false");
    return true;
}

// ── complete_all_todos ─────────────────────────────────────────

bool handle_complete_all(char *result, size_t result_len)
{
    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    int count = 0;
    for (size_t i = 0; i < snap.count; i++) {
        const XiaomiNoteEntry &e = snap.entries[i];
        if (e.status != 0) continue;
        if (e.type != kNoteTypeTodo && e.type != kNoteTypeTodoChecklist) continue;
        if (e.is_finish) continue;
        xiaomi_note_request_todo_write(e.id, SIZE_MAX, true);
        count++;
    }
    if (count == 0) {
        snprintf(result, result_len,
                 "{\"ok\":true,\"message\":\"all todos are already done\"}");
    } else {
        snprintf(result, result_len,
                 "{\"ok\":true,\"marked\":%d,\"message\":\"%d todos marked done\"}",
                 count, count);
    }
    return true;
}

// ── get_latest_note ────────────────────────────────────────────

bool handle_get_latest_note(char *result, size_t result_len)
{
    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    const XiaomiNoteEntry *latest = nullptr;
    for (size_t i = 0; i < snap.count; i++) {
        const XiaomiNoteEntry &e = snap.entries[i];
        if (e.status != 0 || e.type != kNoteTypeNote) continue;
        if (!latest || e.modify_date > latest->modify_date) {
            latest = &e;
        }
    }
    if (!latest) {
        snprintf(result, result_len, "{\"error\":\"no notes found\"}");
        return false;
    }
    snprintf(result, result_len,
             "{\"title\":\"%s\",\"preview\":\"%s\",\"id\":\"%s\",\"modified\":%lu}",
             latest->subject, latest->snippet, latest->id,
             (unsigned long)latest->modify_date);
    return true;
}

// ── search_notes ───────────────────────────────────────────────

bool handle_search_notes(const char *keyword, char *result, size_t result_len)
{
    if (!keyword || !keyword[0]) {
        snprintf(result, result_len, "{\"error\":\"missing keyword\"}");
        return false;
    }
    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    cJSON *root = cJSON_CreateObject();
    if (!root) return false;
    cJSON *matches = cJSON_CreateArray();
    if (!matches) { cJSON_Delete(root); return false; }

    int count = 0;
    for (size_t i = 0; i < snap.count && count < 10; i++) {
        const XiaomiNoteEntry &e = snap.entries[i];
        if (e.status != 0 || e.type != kNoteTypeNote) continue;
        if (!strstr(e.subject, keyword) && !strstr(e.snippet, keyword)) continue;

        cJSON *item = cJSON_CreateObject();
        if (!item) continue;
        cJSON_AddNumberToObject(item, "index", i);
        cJSON_AddStringToObject(item, "title", e.subject);
        cJSON_AddStringToObject(item, "preview", e.snippet);
        cJSON_AddStringToObject(item, "id", e.id);
        cJSON_AddItemToArray(matches, item);
        count++;
    }

    cJSON_AddNumberToObject(root, "count", count);
    cJSON_AddItemToObject(root, "notes", matches);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return false;
    snprintf(result, result_len, "%s", json);
    cJSON_free(json);
    return true;
}

// ── read_note ──────────────────────────────────────────────────

bool handle_read_note(const char *query, char *result, size_t result_len)
{
    if (!query || !query[0]) {
        snprintf(result, result_len, "{\"error\":\"missing query\"}");
        return false;
    }
    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    MatchResult m = find_entry_by_query(snap, query,
                                        kNoteTypeNote, false);
    if (!m.entry) {
        snprintf(result, result_len,
                 "{\"error\":\"no matching note found for '%s'\"}", query);
        return false;
    }
    // 先返回元数据 + 摘要；内容异步拉取，LLM 可以先说摘要
    // 如果内容已在缓存，一并返回
    const char *content = xiaomi_note_get_fetched_content();
    if (content && content[0]) {
        snprintf(result, result_len,
                 "{\"title\":\"%s\",\"id\":\"%s\",\"content\":\"%s\"}",
                 m.entry->subject, m.entry->id, content);
    } else {
        // 触发异步拉取
        xiaomi_note_request_content(m.entry->id);
        snprintf(result, result_len,
                 "{\"title\":\"%s\",\"id\":\"%s\",\"preview\":\"%s\","
                 "\"fetching\":true}",
                 m.entry->subject, m.entry->id, m.entry->snippet);
    }
    return true;
}

// ── create_todo ────────────────────────────────────────────────

bool handle_create_todo(const char *title, char *result, size_t result_len)
{
    if (!title || !title[0]) {
        snprintf(result, result_len, "{\"error\":\"missing title\"}");
        return false;
    }
    // 通过 noteapi 创建待办
    // 构建最小 record envelope（扁平 contentJson）
    char record_json[1024];
    const long long now_ms = static_cast<long long>(time(nullptr)) * 1000;
    snprintf(record_json, sizeof(record_json),
             "{\"type\":\"entity\",\"contentJson\":{"
             "\"listType\":0,\"content\":\"%s\",\"plainText\":\"%s\","
             "\"isFinish\":0,\"markFinishTime\":0,"
             "\"remindType\":0,\"remindRepeatType\":0,\"remindTime\":0,"
             "\"firstRemindTime\":0,\"customSortId\":1048576,"
             "\"createTime\":%lld,\"lastModifiedTime\":%lld,"
             "\"inputType\":0,\"expireTime\":0,\"hideType\":0,"
             "\"folderId\":0,\"colorLabel\":0,\"source\":0,"
             "\"localStatus\":0,\"serverStatus\":0,"
             "\"audioFileField\":\"\",\"audioFileName\":\"\",\"audioFileSize\":0,"
             "\"id\":0,\"assets\":[]}}",
             title, title, now_ms, now_ms);

    // 调用 noteapi_post 创建（POST /mic/todo/pc/v1/user/records）
    // 需要先加载凭据
    XiaomiNoteContentCredential cred;
    if (!cred.preload()) {
        snprintf(result, result_len,
                 "{\"error\":\"credentials not configured, please log in first\"}");
        return false;
    }

    // POST record=create_todo 的最简路径：用 noteapi_post
    const char *extra_keys[] = {"record"};
    const char *extra_values[] = {record_json};
    static EXT_RAM_BSS_ATTR char resp_buf[4096];
    size_t resp_len = noteapi_post_public(&cred, kTodoApiPath,
                                   extra_keys, extra_values, 1,
                                   ++s_notes_seq,
                                   resp_buf, sizeof(resp_buf));
    if (resp_len == 0) {
        snprintf(result, result_len,
                 "{\"error\":\"create todo request failed, try again later\"}");
        return false;
    }
    snprintf(result, result_len,
             "{\"ok\":true,\"title\":\"%s\",\"message\":\"todo created, will sync to Mi Notes\"}",
             title);
    return true;
}

// ── create_note ────────────────────────────────────────────────

bool handle_create_note(const char *title, const char *content,
                        char *result, size_t result_len)
{
    if (!title || !title[0]) {
        snprintf(result, result_len, "{\"error\":\"missing title\"}");
        return false;
    }
    if (!content) content = "";

    // 构建 note entry（复刻 PC 端 note_envelope）
    char entry_json[2048];
    const long long now_ms = static_cast<long long>(time(nullptr)) * 1000;
    char snippet[200];
    snprintf(snippet, sizeof(snippet), "%s", content);
    // 换行→空格
    for (char *p = snippet; *p; p++) {
        if (*p == '\n' || *p == '\r') *p = ' ';
    }

    // 构建 extraInfo JSON 字符串（先单独构建，避免嵌套 snprintf 格式问题）
    char extra_info[256];
    snprintf(extra_info, sizeof(extra_info),
             "{\"title\":\"%s\",\"clientUuid\":\"esp32-rlcd\"}", title);

    snprintf(entry_json, sizeof(entry_json),
             "{\"type\":\"note\",\"subject\":\"%s\","
             "\"modifyDate\":%lld,\"alertDate\":0,"
             "\"relationType\":0,\"colorId\":\"\","
             "\"content\":\"%s\",\"snippet\":\"%s\","
             "\"folderId\":\"0\",\"createDate\":%lld,"
             "\"setting\":{\"stickyTime\":0,\"version\":0,\"themeId\":0,\"totalSize\":0},"
             "\"extraInfo\":\"%s\"}",
             title, now_ms, content, snippet, now_ms, extra_info);

    // POST /mic/note/pc/v3.1/user/note
    XiaomiNoteContentCredential cred;
    if (!cred.preload()) {
        snprintf(result, result_len,
                 "{\"error\":\"credentials not configured, please log in first\"}");
        return false;
    }

    char path[128];
    snprintf(path, sizeof(path), "%s/note", kNoteApiBasePath);
    const char *extra_keys[] = {"entry", "ckey"};
    const char *extra_values[] = {entry_json, "esp32-rlcd-create"};
    static EXT_RAM_BSS_ATTR char resp_buf[4096];
    size_t resp_len = noteapi_post_public(&cred, path,
                                   extra_keys, extra_values, 2,
                                   ++s_notes_seq,
                                   resp_buf, sizeof(resp_buf));
    if (resp_len == 0) {
        snprintf(result, result_len,
                 "{\"error\":\"create note request failed, try again later\"}");
        return false;
    }
    snprintf(result, result_len,
             "{\"ok\":true,\"title\":\"%s\",\"message\":\"note created, will sync to Mi Notes\"}",
             title);
    return true;
}

// ── 统一入口 ───────────────────────────────────────────────────

bool handle_notes_tool(const XiaozhiMcpNotesRequest &req,
                       char *result, size_t result_len)
{
    const char *tool = req.tool_name;
    if (!tool) return false;

    ESP_LOGI(kTag, "notes tool: %s query=%s keyword=%s title=%s",
             tool,
             req.query ? req.query : "",
             req.keyword ? req.keyword : "",
             req.title ? req.title : "");

    if (strcmp(tool, kToolGetTodoList) == 0) {
        return handle_get_todo_list(result, result_len);
    }
    if (strcmp(tool, kToolGetTodoStats) == 0) {
        return handle_get_todo_stats(result, result_len);
    }
    if (strcmp(tool, kToolCompleteTodo) == 0) {
        return handle_complete_todo(req.query, result, result_len);
    }
    if (strcmp(tool, kToolCompleteAll) == 0) {
        return handle_complete_all(result, result_len);
    }
    if (strcmp(tool, kToolGetLatestNote) == 0) {
        return handle_get_latest_note(result, result_len);
    }
    if (strcmp(tool, kToolSearchNotes) == 0) {
        return handle_search_notes(req.keyword ? req.keyword : req.query,
                                   result, result_len);
    }
    if (strcmp(tool, kToolReadNote) == 0) {
        return handle_read_note(req.query, result, result_len);
    }
    if (strcmp(tool, kToolCreateTodo) == 0) {
        return handle_create_todo(req.title ? req.title : req.query,
                                  result, result_len);
    }
    if (strcmp(tool, kToolCreateNote) == 0) {
        return handle_create_note(req.title ? req.title : req.query,
                                  req.query, result, result_len);
    }

    snprintf(result, result_len, "{\"error\":\"unknown notes tool: %s\"}", tool);
    return false;
}

} // namespace

// ── 注册（供 main/services 调用）────────────────────────────────

// 注册入口：main 或 services 初始化时调用一次
void xiaomi_note_mcp_register()
{
    xiaozhi_mcp_register_notes_handler(handle_notes_tool);
}
