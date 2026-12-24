// 待办写回旁路表实现 —— PSRAM 素材缓存 + entity 白名单重建 + content 文本手术。
#include "xiaomi_todo_xfer.h"

#include "cJSON.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include <stdio.h>
#include <string.h>

namespace {
constexpr const char *kTag = "todo_xfer";

// memmem 是 GNU 扩展，newlib 下不保证可见 —— 自带一个有限长度搜索。
const char *find_bytes(const char *hay, size_t hay_len, const char *needle,
                       size_t needle_len)
{
    if (!hay || !needle || needle_len == 0 || hay_len < needle_len) return nullptr;
    const size_t last = hay_len - needle_len;
    for (size_t i = 0; i <= last; i++) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, needle_len) == 0) {
            return hay + i;
        }
    }
    return nullptr;
}

struct TodoXferSlot {
    bool used = false;
    bool etag_valid = false;
    char id[24] = {};
    char etag[24] = {};
    char *entity_json = nullptr;   // PSRAM，NUL 结尾
    uint16_t entity_len = 0;
    char *content_json = nullptr;  // 清单才有，PSRAM，NUL 结尾
    uint16_t content_len = 0;
};

TodoXferSlot *s_slots = nullptr;

TodoXferSlot *find_slot(const char *id)
{
    if (!s_slots || !id || !id[0]) return nullptr;
    for (size_t i = 0; i < kXiaomiTodoXferMaxSlots; i++) {
        if (s_slots[i].used && strcmp(s_slots[i].id, id) == 0) {
            return &s_slots[i];
        }
    }
    return nullptr;
}

TodoXferSlot *alloc_slot()
{
    if (!s_slots) return nullptr;
    for (size_t i = 0; i < kXiaomiTodoXferMaxSlots; i++) {
        if (!s_slots[i].used) return &s_slots[i];
    }
    return nullptr;
}

void release_slot(TodoXferSlot *slot)
{
    if (!slot) return;
    if (slot->entity_json) {
        heap_caps_free(slot->entity_json);
        slot->entity_json = nullptr;
    }
    if (slot->content_json) {
        heap_caps_free(slot->content_json);
        slot->content_json = nullptr;
    }
    *slot = TodoXferSlot{};
}

char *psram_strdup(const char *src)
{
    if (!src) return nullptr;
    const size_t n = strlen(src);
    char *p = static_cast<char *>(
        heap_caps_malloc(n + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!p) return nullptr;
    memcpy(p, src, n + 1);
    return p;
}

// 找到 `"key"` 之后紧跟的 `:` 与数值 token 的起点，返回数值首位。
// 只匹配【紧跟指定 key】的字段，避免撞上 content 里同名字段。
const char *find_int_value_after(const char *from, const char *json_end,
                                 const char *key)
{
    // 构造 `"key"` 字面量用于搜索
    char needle[32];
    const int n = snprintf(needle, sizeof(needle), "\"%s\"", key);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(needle)) return nullptr;

    const size_t needle_len = static_cast<size_t>(n);
    for (const char *p = from; p && p + needle_len <= json_end; p++) {
        p = static_cast<const char *>(find_bytes(p, (size_t)(json_end - p), needle, needle_len));
        if (!p) return nullptr;
        const char *q = p + needle_len;
        // 允许 key 与冒号之间有空白
        while (q < json_end && (*q == ' ' || *q == '\t')) q++;
        if (q >= json_end || *q != ':') continue;  // 不是本字段，继续找
        q++;
        while (q < json_end && (*q == ' ' || *q == '\t')) q++;
        // 数值（可能带负号）或 true/false
        if (q < json_end &&
            ((*q >= '0' && *q <= '9') || *q == '-' || *q == 't' || *q == 'f')) {
            return q;
        }
    }
    return nullptr;
}

// 取数值 token 的结束位置（不含）。
const char *int_value_end(const char *start, const char *json_end)
{
    const char *q = start;
    if (q < json_end && (*q == 't' || *q == 'f')) {
        // true / false
        while (q < json_end && ((*q >= 'a' && *q <= 'z'))) q++;
        return q;
    }
    if (q < json_end && *q == '-') q++;
    while (q < json_end && *q >= '0' && *q <= '9') q++;
    return q;
}

// 把 [json, json_end) 中紧随 key 的数值替换成 replacement，写入 out。
// 这是通用文本手术内核：只替换目标 token，其余字节逐一原样拷贝。
size_t splice_int_field(const char *json, size_t json_len, const char *key,
                        const char *replacement, char *out, size_t out_size)
{
    const char *json_end = json + json_len;
    const char *val = find_int_value_after(json, json_end, key);
    if (!val) return 0;
    const char *val_end = int_value_end(val, json_end);
    if (val_end <= val) return 0;

    const size_t prefix = static_cast<size_t>(val - json);
    const size_t suffix = static_cast<size_t>(json_end - val_end);
    const size_t repl_len = strlen(replacement);
    const size_t total = prefix + repl_len + suffix;
    if (total + 1 > out_size) return 0;

    memcpy(out, json, prefix);
    memcpy(out + prefix, replacement, repl_len);
    memcpy(out + prefix + repl_len, val_end, suffix);
    out[total] = '\0';
    return total;
}

// 在 content JSON 里定位第 index 个 subTodoEntities 元素的起始位置。
// 做法：先找到 "subTodoEntities" 的 '['，再按括号配对逐个切出元素。
const char *find_subitem_span(const char *content, size_t len, size_t index,
                              const char **out_elem_end)
{
    const char *end = content + len;
    const char *arr = static_cast<const char *>(
        find_bytes(content, len, "\"subTodoEntities\"", 17));
    if (!arr) return nullptr;
    const char *p = arr + 17;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p >= end || *p != ':') return nullptr;
    p++;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p >= end || *p != '[') return nullptr;
    p++;  // 进入数组

    size_t cur = 0;
    int depth = 0;
    bool in_str = false;
    const char *elem_start = nullptr;
    for (const char *q = p; q < end; q++) {
        const char c = *q;
        if (in_str) {
            if (c == '\\') { q++; continue; }  // 跳过转义
            if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') {
            in_str = true;
            if (depth == 0 && !elem_start) elem_start = q;
            continue;
        }
        if (c == '{') {
            if (depth == 0) elem_start = q;
            depth++;
            continue;
        }
        if (c == '}') {
            depth--;
            if (depth == 0) {
                if (cur == index) {
                    if (out_elem_end) *out_elem_end = q + 1;
                    return elem_start;
                }
                cur++;
                elem_start = nullptr;
            }
            continue;
        }
        if (c == ']' && depth == 0) break;
        if (depth == 0 && !elem_start && c != ' ' && c != '\t' && c != '\n' && c != '\r') {
            elem_start = q;
        }
    }
    return nullptr;
}
}  // namespace

bool xiaomi_todo_xfer_store(const char *id, const char *etag,
                            const char *entity_json, const char *content_json)
{
    if (!id || !id[0] || !entity_json || !entity_json[0]) return false;

    if (!s_slots) {
        s_slots = static_cast<TodoXferSlot *>(heap_caps_calloc(
            kXiaomiTodoXferMaxSlots, sizeof(TodoXferSlot),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!s_slots) {
            ESP_LOGW(kTag, "slot table alloc failed (%u slots)",
                     (unsigned)kXiaomiTodoXferMaxSlots);
            return false;
        }
    }

    TodoXferSlot *slot = find_slot(id);
    if (slot) {
        // 同一轮同步里重复出现：刷新素材，但保留已分配缓冲以外的一切
        if (slot->entity_json) heap_caps_free(slot->entity_json);
        if (slot->content_json) heap_caps_free(slot->content_json);
        slot->entity_json = nullptr;
        slot->content_json = nullptr;
    } else {
        slot = alloc_slot();
        if (!slot) {
            ESP_LOGW(kTag, "slot table full (%u), id=%s degrades to read-only",
                     (unsigned)kXiaomiTodoXferMaxSlots, id);
            return false;
        }
    }

    char *ent = psram_strdup(entity_json);
    if (!ent) {
        ESP_LOGW(kTag, "entity dup failed (len=%u)", (unsigned)strlen(entity_json));
        if (slot->used) release_slot(slot);
        return false;
    }

    char *cnt = nullptr;
    if (content_json && content_json[0]) {
        cnt = psram_strdup(content_json);
        if (!cnt) {
            // content 拿不到则清单写不回，但一级 isFinish 仍可写 —— 保留 entity
            ESP_LOGW(kTag, "content dup failed (len=%u), checklist write degraded",
                     (unsigned)strlen(content_json));
        }
    }

    slot->used = true;
    slot->etag_valid = (etag && etag[0]);
    snprintf(slot->id, sizeof(slot->id), "%s", id);
    snprintf(slot->etag, sizeof(slot->etag), "%s", etag ? etag : "");
    slot->entity_json = ent;
    slot->entity_len = static_cast<uint16_t>(strlen(ent));
    slot->content_json = cnt;
    slot->content_len = cnt ? static_cast<uint16_t>(strlen(cnt)) : 0;
    return true;
}

void xiaomi_todo_xfer_reset()
{
    if (!s_slots) return;
    for (size_t i = 0; i < kXiaomiTodoXferMaxSlots; i++) {
        if (s_slots[i].used) release_slot(&s_slots[i]);
    }
}

bool xiaomi_todo_xfer_has_slot(const char *id)
{
    // 只看"条目在不在"，不看 eTag 是否有效 —— 见 .h 里的区分说明。
    return find_slot(id) != nullptr;
}

bool xiaomi_todo_xfer_can_write(const char *id)
{
    TodoXferSlot *slot = find_slot(id);
    return slot && slot->etag_valid && slot->entity_json;
}

// 组装发送用的 entity（白名单重建，见 .h 的详细说明）。
//
// 字段集与 noteapi_pc.py:512 `build_record` 严格对齐；每个字段都带默认值，
// 因为服务端对必需字段做非空校验（缺字段 → 10008 "entity content is empty"）。
size_t xiaomi_todo_xfer_build_entity(const char *id, bool finish,
                                     char *out, size_t out_size,
                                     bool keep_source_is_finish)
{
    TodoXferSlot *slot = find_slot(id);
    if (!slot || !slot->entity_json || !out || out_size < 64) return 0;

    cJSON *src = cJSON_ParseWithLength(slot->entity_json, slot->entity_len);
    if (!src) return 0;

    // 取字段：优先服务端返回的值，缺失时用 build_record 同款默认值。
    auto get_int = [&](const char *name, long long dflt) -> long long {
        const cJSON *it = cJSON_GetObjectItem(src, name);
        if (it && cJSON_IsNumber(it)) return (long long)it->valuedouble;
        if (it && cJSON_IsBool(it)) return cJSON_IsTrue(it) ? 1 : 0;
        return dflt;
    };
    auto get_str = [&](const char *name, const char *dflt) -> const char * {
        const cJSON *it = cJSON_GetObjectItem(src, name);
        return (it && cJSON_IsString(it)) ? it->valuestring : dflt;
    };

    const char *content = get_str("content", "");
    const char *plain = get_str("plainText", "");
    if (!plain[0]) plain = content;
    const long long remind_time = get_int("remindTime", 0);

    cJSON *dst = cJSON_CreateObject();
    if (!dst) {
        cJSON_Delete(src);
        return 0;
    }

    // ★ 字段顺序与内容对齐 noteapi_pc.py build_record 的 ent 字典。
    cJSON_AddNumberToObject(dst, "listType", get_int("listType", 0));
    cJSON_AddStringToObject(dst, "content", content);
    cJSON_AddStringToObject(dst, "plainText", plain);
    // ★ isFinish 计算：
    //   单条待办 → 用 finish 参数（直接覆盖）。
    //   清单子项 → 解析 content 内的 subTodoEntities，全部完成才为 1。
    long long is_finish_val;
    if (keep_source_is_finish) {
        // 清单：从 content JSON 计算 "所有子项是否都完成"
        is_finish_val = get_int("isFinish", 0);  // 默认保留源值
        cJSON *cnt = cJSON_Parse(content);
        if (cnt) {
            cJSON *subs = cJSON_GetObjectItem(cnt, "subTodoEntities");
            if (subs && cJSON_IsArray(subs)) {
                int total = cJSON_GetArraySize(subs);
                int done_cnt = 0;
                for (int si = 0; si < total; si++) {
                    cJSON *sub = cJSON_GetArrayItem(subs, si);
                    if (sub) {
                        cJSON *f = cJSON_GetObjectItem(sub, "isFinish");
                        if (f && cJSON_IsBool(f) && cJSON_IsTrue(f)) done_cnt++;
                        else if (f && cJSON_IsNumber(f) && f->valuedouble != 0) done_cnt++;
                    }
                }
                is_finish_val = (total > 0 && done_cnt == total) ? 1 : 0;
            }
            cJSON_Delete(cnt);
        }
    } else {
        is_finish_val = finish ? 1 : 0;
    }
    cJSON_AddNumberToObject(dst, "isFinish", is_finish_val);
    cJSON_AddNumberToObject(dst, "markFinishTime", get_int("markFinishTime", 0));
    cJSON_AddNumberToObject(dst, "remindType",
                            get_int("remindType", remind_time ? 2 : 0));
    cJSON_AddNumberToObject(dst, "remindRepeatType",
                            get_int("remindRepeatType", 0));
    cJSON_AddNumberToObject(dst, "remindTime", remind_time);
    cJSON_AddNumberToObject(dst, "firstRemindTime", get_int("firstRemindTime", 0));
    cJSON_AddNumberToObject(dst, "customSortId",
                            get_int("customSortId", 1048576));
    cJSON_AddNumberToObject(dst, "createTime", get_int("createTime", 0));
    cJSON_AddNumberToObject(dst, "lastModifiedTime",
                            get_int("lastModifiedTime", 0));
    cJSON_AddNumberToObject(dst, "inputType", get_int("inputType", 0));
    cJSON_AddNumberToObject(dst, "expireTime", get_int("expireTime", 0));
    cJSON_AddNumberToObject(dst, "hideType", get_int("hideType", 0));
    cJSON_AddNumberToObject(dst, "folderId", get_int("folderId", 0));
    cJSON_AddNumberToObject(dst, "colorLabel", get_int("colorLabel", 0));
    cJSON_AddNumberToObject(dst, "source", get_int("source", 0));
    cJSON_AddNumberToObject(dst, "localStatus", get_int("localStatus", 0));
    cJSON_AddNumberToObject(dst, "serverStatus", get_int("serverStatus", 0));
    cJSON_AddStringToObject(dst, "audioFileField", get_str("audioFileField", ""));
    cJSON_AddStringToObject(dst, "audioFileName", get_str("audioFileName", ""));
    cJSON_AddNumberToObject(dst, "audioFileSize", get_int("audioFileSize", 0));
    // ★ id 恒发 0，【不要】从源 entity 读。
    //   两条理由：
    //   1) Python 侧 build_record 找的是 "entityId"/"entity_id"，而服务端 entity
    //      里的字段名是 "id" —— 所以 Python 实际发出的是 default=0，且它成功。
    //      照抄这个行为，而不是"更忠实"地读 id。
    //   2) 源 entity 的 id 是雪花 ID（>2^53），cJSON 走 valuedouble(double)，
    //      转 long long 会落到附近【不同的】数值上，服务端校验必然不匹配。
    //   update 的目标 id 已经在 URL 路径里，body 里这个字段只是占位。
    cJSON_AddNumberToObject(dst, "id", 0);

    char *printed = cJSON_PrintUnformatted(dst);
    size_t written = 0;
    if (printed) {
        const size_t n = strlen(printed);
        if (n + 1 <= out_size) {
            memcpy(out, printed, n + 1);
            written = n;
        }
        cJSON_free(printed);
    }
    cJSON_Delete(dst);
    cJSON_Delete(src);
    return written;
}

size_t xiaomi_todo_xfer_content_apply_multi(const char *src_content,
                                            size_t src_len,
                                            const size_t *indices,
                                            const bool *finishes, size_t count,
                                            char *out, size_t out_size)
{
    if (!src_content || !out || out_size == 0 || src_len == 0) return 0;
    if (!indices || !finishes || count == 0) return 0;
    if (count > 16) {
        ESP_LOGW(kTag, "content_apply_multi: count=%u 超上限", (unsigned)count);
        return 0;
    }

    // 逐个子项做文本手术，把结果累积进 out。
    //   关键是每次都用【上一次的输出】作为下一次的输入 —— 因为替换
    //   "true"→"false" 会让文本变长 1 字节，所有后续偏移都会移动。
    //   逐次重定位（而不是先算好所有 span 再一次性拼）天然规避这个问题。
    char *cur = static_cast<char *>(
        heap_caps_malloc(out_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!cur) return 0;
    if (src_len + 1 > out_size) {
        heap_caps_free(cur);
        return 0;
    }
    memcpy(cur, src_content, src_len);
    cur[src_len] = '\0';
    size_t cur_len = src_len;

    char *tmp = static_cast<char *>(
        heap_caps_malloc(out_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!tmp) {
        heap_caps_free(cur);
        return 0;
    }

    size_t ok_count = 0;
    for (size_t k = 0; k < count; k++) {
        const size_t n = xiaomi_todo_xfer_content_apply(
            cur, cur_len, indices[k], finishes[k], tmp, out_size);
        if (n == 0) {
            // ★ 单个子项定位失败不整体失败：其余子项仍应写回。
            //   （服务端子项数与本地不一致时，越界的那几条会被这里跳过。）
            ESP_LOGW(kTag, "content_apply_multi: idx=%u 手术失败，跳过",
                     (unsigned)indices[k]);
            continue;
        }
        memcpy(cur, tmp, n + 1);
        cur_len = n;
        ok_count++;
    }
    heap_caps_free(tmp);

    if (ok_count == 0) {
        heap_caps_free(cur);
        return 0;
    }
    memcpy(out, cur, cur_len + 1);
    heap_caps_free(cur);
    ESP_LOGI(kTag, "content_apply_multi: %u/%u 个子项已合并",
             (unsigned)ok_count, (unsigned)count);
    return cur_len;
}

size_t xiaomi_todo_xfer_content_apply(const char *src_content,
                                      size_t src_len, size_t index,
                                      bool finish, char *out, size_t out_size)
{
    if (!src_content || !out || out_size == 0 || src_len == 0) return 0;

    const char *elem_end = nullptr;
    const char *elem = find_subitem_span(src_content, src_len, index, &elem_end);
    if (!elem || !elem_end) {
        ESP_LOGW(kTag, "content_apply: find_subitem_span FAILED idx=%u",
                 (unsigned)index);
        // 诊断：打印 content 前 200 字节的 hex
        char hex[401] = {};
        size_t dump_len = src_len < 200 ? src_len : 200;
        for (size_t i = 0; i < dump_len; i++) {
            snprintf(hex + i * 2, 3, "%02x", (unsigned char)src_content[i]);
        }
        ESP_LOGW(kTag, "  content hex (%u bytes): %s", (unsigned)dump_len, hex);
        return 0;
    }

    // 对子元素做文本手术（子项的 isFinish 是布尔 true/false）
    const size_t elem_len = static_cast<size_t>(elem_end - elem);
    const size_t prefix = static_cast<size_t>(elem - src_content);
    const size_t suffix = src_len - prefix - elem_len;

    // ★ 缓冲必须比 elem_len 大：当 "true"(4B) 被替换为 "false"(5B) 时，
    //   输出会比输入长 1 字节。多留 8 字节余量。
    char *elem_patched = static_cast<char *>(
        heap_caps_malloc(elem_len + 8, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!elem_patched) return 0;
    const size_t patched_len = splice_int_field(
        elem, elem_len, "isFinish", finish ? "true" : "false",
        elem_patched, elem_len + 8);
    if (patched_len == 0) {
        heap_caps_free(elem_patched);
        return 0;
    }

    const size_t total = prefix + patched_len + suffix;
    if (total + 1 > out_size) {
        heap_caps_free(elem_patched);
        return 0;
    }
    memcpy(out, src_content, prefix);
    memcpy(out + prefix, elem_patched, patched_len);
    memcpy(out + prefix + patched_len, elem_end, suffix);
    out[total] = '\0';
    heap_caps_free(elem_patched);
    return total;
}

size_t xiaomi_todo_xfer_build_content(const char *id, size_t index, bool finish,
                                      char *out, size_t out_size)
{
    TodoXferSlot *slot = find_slot(id);
    if (!slot || !slot->content_json || !out) {
        ESP_LOGW(kTag, "build_content: slot=%p content=%p out=%p",
                 (void *)slot,
                 slot ? (void *)slot->content_json : nullptr,
                 (void *)out);
        return 0;
    }

    ESP_LOGI(kTag, "build_content: id=%s idx=%u content_len=%u preview=%.120s",
             id, (unsigned)index, (unsigned)slot->content_len,
             slot->content_json);

    return xiaomi_todo_xfer_content_apply(slot->content_json, slot->content_len,
                                          index, finish, out, out_size);
}

const char *xiaomi_todo_xfer_etag(const char *id)
{
    TodoXferSlot *slot = find_slot(id);
    if (!slot || !slot->etag_valid) return nullptr;
    return slot->etag;
}

void xiaomi_todo_xfer_invalidate_etag(const char *id)
{
    TodoXferSlot *slot = find_slot(id);
    if (slot) slot->etag_valid = false;
}

char *xiaomi_todo_xfer_content_snapshot(const char *id, size_t *out_len)
{
    TodoXferSlot *slot = find_slot(id);
    if (!slot || !slot->content_json || slot->content_len == 0) return nullptr;
    char *copy = psram_strdup(slot->content_json);
    if (!copy) return nullptr;
    if (out_len) *out_len = slot->content_len;
    return copy;
}

void xiaomi_todo_xfer_update_content(const char *id, const char *new_content)
{
    TodoXferSlot *slot = find_slot(id);
    if (!slot || !new_content) return;
    if (slot->content_json) heap_caps_free(slot->content_json);
    slot->content_json = psram_strdup(new_content);
    slot->content_len = slot->content_json
                            ? static_cast<uint16_t>(strlen(slot->content_json))
                            : 0;
}

void xiaomi_todo_xfer_update_entity_content(const char *id,
                                            const char *new_content)
{
    TodoXferSlot *slot = find_slot(id);
    if (!slot || !slot->entity_json || !new_content) {
        ESP_LOGW(kTag, "update_entity_content: slot=%p ent=%p cnt=%p",
                 (void *)slot,
                 slot ? (void *)slot->entity_json : nullptr,
                 (void *)new_content);
        return;
    }

    ESP_LOGI(kTag, "update_entity_content: id=%s old_ent_len=%u new_cnt_len=%u",
             id, (unsigned)slot->entity_len, (unsigned)strlen(new_content));

    cJSON *ent = cJSON_Parse(slot->entity_json);
    if (!ent) {
        ESP_LOGW(kTag, "update_entity_content: cJSON_Parse failed");
        return;
    }
    cJSON_DeleteItemFromObject(ent, "content");
    cJSON_AddStringToObject(ent, "content", new_content);
    char *printed = cJSON_PrintUnformatted(ent);
    cJSON_Delete(ent);
    if (!printed) {
        ESP_LOGW(kTag, "update_entity_content: PrintUnformatted failed");
        return;
    }

    heap_caps_free(slot->entity_json);
    slot->entity_json = psram_strdup(printed);
    slot->entity_len = slot->entity_json
                           ? static_cast<uint16_t>(strlen(slot->entity_json))
                           : 0;
    ESP_LOGI(kTag, "update_entity_content: new_ent_len=%u ok=%d",
             (unsigned)slot->entity_len, slot->entity_json ? 1 : 0);
    cJSON_free(printed);
}

size_t xiaomi_todo_xfer_count()
{
    if (!s_slots) return 0;
    size_t n = 0;
    for (size_t i = 0; i < kXiaomiTodoXferMaxSlots; i++) {
        if (s_slots[i].used) n++;
    }
    return n;
}
