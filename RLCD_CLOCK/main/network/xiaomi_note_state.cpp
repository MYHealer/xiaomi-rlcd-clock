// 小米笔记状态管理实现 — NVS 凭据 + 内存快照。
#include "xiaomi_note_state.h"
#include "xiaomi_note_client.h"
#include "xiaomi_todo_xfer.h"
#include "app_event_group.h"

#include "app_metadata.h"
#include "internal_stack_call.h"
#include "network_config_nvs.h"
#include "network_http_transaction_lock.h"
#include "ui/ui_todo_page.h"

#include "cJSON.h"
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <string.h>

using network_config_nvs::read_nvs_string;
using network_config_nvs::ScopedNvsHandle;

namespace {
constexpr const char *kNvsNamespace = "xiaomi_notes";
constexpr const char *kKeyServiceToken = "svc_token";
constexpr const char *kKeySsecurity = "ssecurity";
constexpr const char *kKeyCUserId = "cuid";
constexpr const char *kKeyPassToken = "pass_token";
constexpr const char *kKeyUserId = "user_id";
constexpr const char *kKeySyncTag = "sync_tag";
constexpr const char *kKeySyncStatus = "sync_status";

constexpr const char *kNvsActionReadingCredential = "reading xiaomi note credential";
constexpr const char *kNvsActionWritingCredential = "writing xiaomi note credential";
constexpr const char *kNvsActionReadingSyncTag = "reading xiaomi note sync tag";
constexpr const char *kNvsActionWritingSyncTag = "writing xiaomi note sync tag";

// ★ 快照双缓冲（2026-09-15）。
//
// 为什么必须双缓冲（实测症状：连勾多条时 UI 完全卡死）：
//   原实现是【原地更新】同一份 s_note_entries —— 同步任务从下标 0 开始
//   逐条覆写，UI 中途会读到"一半新一半旧"的混合数据。为了防这个，
//   旧代码用了两道锁：clear() 把 count 清 0，begin_write() 把版本置奇数，
//   而 snapshot_read() 遇奇数版本【直接返回空快照】。
//   后果：整个同步过程（9 条待办 + 100+ 笔记 ≈ 20 秒）UI 读到 count=0 ——
//   待办列表被清空，勾选处理里 snapshot_read() 拿不到 entry 直接 return，
//   于是"一次勾选多个"时后续按键全部落空，表现为 UI 阻塞。
//
// 双缓冲的解法：同步写【后台缓冲】，写完只切一次指针（32 位平台上是
// 原子写），UI 读【前台缓冲】。任何时刻读到的都是完整的一份数据，
// 不存在"读到一半"，也就永远不需要返回空快照 —— 同步期间 UI 照常可用。
//
// 内存代价：232B × 500 = 116KB，走 PSRAM（与前台缓冲同规格）。
EXT_RAM_BSS_ATTR XiaomiNoteEntry s_note_back[kXiaomiNoteMaxEntries];
EXT_RAM_BSS_ATTR XiaomiNoteEntry s_note_entries[kXiaomiNoteMaxEntries];
// UI 读的前台缓冲指针（end_write 时切换）。
XiaomiNoteEntry *volatile s_note_entries_front = s_note_entries;
// 后台写入指针：begin_write 时指向"非前台"的那一份。
XiaomiNoteEntry *volatile s_note_write_buf = s_note_entries;
// 后台正在累积的条数；end_write 时才发布到 s_note_count。
volatile size_t s_note_write_count = 0;
volatile uint32_t s_note_version = 0;
volatile size_t s_note_count = 0;
XiaomiNoteSyncStatus s_sync_status = XiaomiNoteSyncStatus::kIdle;

esp_err_t open_note_nvs(nvs_open_mode_t mode, nvs_handle_t *out, const char *action)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = 0;
    esp_err_t err = nvs_open(kNvsNamespace, mode, out);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs open %s failed: %s", action, esp_err_to_name(err));
    }
    return err;
}

bool read_nvs_credential(const char *key, char *buf, size_t buf_size)
{
    nvs_handle_t nvs = 0;
    if (open_note_nvs(NVS_READONLY, &nvs, kNvsActionReadingCredential) != ESP_OK) {
        return false;
    }
    esp_err_t err = read_nvs_string(nvs, key, buf, buf_size);
    nvs_close(nvs);
    return err == ESP_OK && buf[0] != '\0';
}

bool write_nvs_credential(const char *key, const char *value)
{
    nvs_handle_t nvs = 0;
    if (open_note_nvs(NVS_READWRITE, &nvs, kNvsActionWritingCredential) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_set_str(nvs, key, value);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs write %s failed: %s", key, esp_err_to_name(err));
    }
    return err == ESP_OK;
}

} // namespace

bool xiaomi_note_credentials_configured()
{
    // ssecurity (~24 chars) and cUserId (~28 chars) need at least 32 bytes.
    // service_token (~532 chars) is skipped — too large for a quick check.
    char buf[32];
    return xiaomi_note_load_ssecurity(buf, sizeof(buf)) &&
           xiaomi_note_load_cuser_id(buf, sizeof(buf));
}

bool xiaomi_note_load_service_token(char *buf, size_t buf_size)
{
    return read_nvs_credential(kKeyServiceToken, buf, buf_size);
}

bool xiaomi_note_load_ssecurity(char *buf, size_t buf_size)
{
    return read_nvs_credential(kKeySsecurity, buf, buf_size);
}

bool xiaomi_note_load_cuser_id(char *buf, size_t buf_size)
{
    return read_nvs_credential(kKeyCUserId, buf, buf_size);
}

bool xiaomi_note_save_service_token(const char *value)
{
    return write_nvs_credential(kKeyServiceToken, value);
}

bool xiaomi_note_save_ssecurity(const char *value)
{
    return write_nvs_credential(kKeySsecurity, value);
}

bool xiaomi_note_save_cuser_id(const char *value)
{
    return write_nvs_credential(kKeyCUserId, value);
}

bool xiaomi_note_load_pass_token(char *buf, size_t buf_size)
{
    return read_nvs_credential(kKeyPassToken, buf, buf_size);
}

bool xiaomi_note_save_pass_token(const char *value)
{
    return write_nvs_credential(kKeyPassToken, value);
}

bool xiaomi_note_load_user_id(char *buf, size_t buf_size)
{
    return read_nvs_credential(kKeyUserId, buf, buf_size);
}

bool xiaomi_note_save_user_id(const char *value)
{
    return write_nvs_credential(kKeyUserId, value);
}

bool xiaomi_note_load_sync_tag(char *buf, size_t buf_size)
{
    return read_nvs_credential(kKeySyncTag, buf, buf_size);
}

bool xiaomi_note_save_sync_tag(const char *value)
{
    return write_nvs_credential(kKeySyncTag, value);
}

void xiaomi_note_snapshot_clear()
{
    // ★ 只清【后台缓冲】，绝不动前台 —— 前台是 UI 正在读的那份，
    //   清掉就等于把列表从屏幕上抹掉（旧实现的卡顿根因）。
    //   真正的"清空"由 begin_write 选好后台缓冲后完成。
    memset(const_cast<XiaomiNoteEntry *>(s_note_write_buf), 0,
           sizeof(XiaomiNoteEntry) * kXiaomiNoteMaxEntries);
    s_note_write_count = 0;
}

void xiaomi_note_snapshot_begin_write()
{
    // 选定后台缓冲 = 当前【非前台】的那一份，并把它清零。
    // 全程不碰前台缓冲，UI 读到的始终是上一轮完整数据。
    s_note_write_buf = (s_note_entries == s_note_write_buf) ? s_note_back
                                                             : s_note_entries;
    memset(const_cast<XiaomiNoteEntry *>(s_note_write_buf), 0,
           sizeof(XiaomiNoteEntry) * kXiaomiNoteMaxEntries);
    s_note_write_count = 0;
}

void xiaomi_note_snapshot_write_entry(size_t index, const XiaomiNoteEntry *entry)
{
    if (index < kXiaomiNoteMaxEntries && entry) {
        memcpy(&const_cast<XiaomiNoteEntry *>(s_note_write_buf)[index], entry,
               sizeof(XiaomiNoteEntry));
    }
}

void xiaomi_note_snapshot_set_count(size_t count)
{
    s_note_write_count = count < kXiaomiNoteMaxEntries ? count
                                                      : kXiaomiNoteMaxEntries;
}

void xiaomi_note_snapshot_end_write()
{
    // ★ 提交：先把新数据挂到前台，再发布 count。
    //   顺序很重要 —— UI 先看到新 entries 指针、再看到新 count，
    //   绝不会出现"新指针配旧 count"的越界读。
    s_note_entries_front = const_cast<XiaomiNoteEntry *>(s_note_write_buf);
    s_note_count = s_note_write_count;
    s_note_version += 2;   // 保持偶数（兼容既有版本号语义）

    // ★ 新快照已发布 → 通知待办页。
    //   两件事靠它收尾：
    //   1) 勾选意图的补发 —— 写回成功会作废该条 eTag，只有本轮同步重建过
    //      旁路表之后才重新可写。这里是"素材刚好就绪"的时刻。
    //   2) 列表重建 —— 设备上勾选后立刻整页重画，状态马上落到反射屏上。
    //
    // ★★ 本函数运行在【网络任务】上下文：被调用方内部只做"补发意图 + 置标志 +
    //    notify_ui_task()"，绝不直接操作 LVGL。UI 侧在持有 Lvgl_lock 的
    //    update_todo_page() 里消费该请求完成重建。
    //    （2026-09-17：旧实现是同步直调 show_todo_list() 去 LVGL 池里
    //      lv_obj_del，与 LVGL 任务并发写坏 TLSF free-list → StoreProhibited。）
    xiaomi_todo_page_on_new_snapshot();
}

XiaomiNoteSnapshot xiaomi_note_snapshot_read()
{
    XiaomiNoteSnapshot snap = {};
    snap.version = s_note_version;
    // ★ 不再因"写进行中"返回空快照 —— 双缓冲下前台数据始终完整可用。
    snap.entries = s_note_entries_front;
    snap.count = s_note_count;
    return snap;
}

XiaomiNoteSyncStatus xiaomi_note_sync_status_load()
{
    return s_sync_status;
}

void xiaomi_note_sync_status_store(XiaomiNoteSyncStatus status)
{
    s_sync_status = status;
}

// ── 异步笔记内容拉取 ──────────────────────────────────────────
// UI 任务设置请求，独立任务执行拉取，UI 任务读取结果。

static char s_content_request_id[24] = {};  // 待拉取的笔记 ID
static volatile bool s_content_loading = false;
static char *s_content_buffer = nullptr;    // PSRAM 分配，32KB

// ★ 预载凭据（2026-09-16）。放在 PSRAM 静态区而非任务栈：
//   XiaomiNoteContentCredential 是 3×512=1536 字节，而 content_fetch_task
//   在碎片化时会降级到 PSRAM 栈，往栈上再堆 1.5KB 只会加剧压力。
//   由 xiaomi_note_request_content() 在【内部 RAM 栈的任务】上填充，
//   content_fetch_task 只读 —— 任务内因此不再有任何 NVS/flash 访问。
static EXT_RAM_BSS_ATTR XiaomiNoteContentCredential s_content_cred;
static volatile bool s_content_cred_ready = false;

// 独立任务：拉取笔记内容（栈降至 16KB 也安全，因为不再访问 NVS）
static void content_fetch_task(void *param)
{
    (void)param;

    ESP_LOGI(TAG, "content fetch task started for id=%s", s_content_request_id);

    // Buffer: 64KB PSRAM —— 万字中文笔记 UTF-8 约 30KB，留 2 倍余量。
    constexpr size_t kContentBufSize = 65536;
    if (!s_content_buffer) {
        s_content_buffer = static_cast<char *>(
            heap_caps_malloc(kContentBufSize, MALLOC_CAP_SPIRAM));
    }
    if (!s_content_buffer) {
        ESP_LOGW(TAG, "content fetch: buffer alloc failed");
        s_content_loading = false;
        s_content_request_id[0] = '\0';
        vTaskDeleteWithCaps(NULL);  // 栈可能来自 PSRAM，必须 WithCaps
        return;
    }
    s_content_buffer[0] = '\0';

    // 串行化：与同步/其它 HTTP 请求共用事务锁。
    // 并发 TLS 会被小米服务端拒绝（实测第二次连接 read r=-1, no data）。
    const bool got_lock = acquire_network_http_transaction_lock(pdMS_TO_TICKS(30000));
    if (!got_lock) {
        ESP_LOGW(TAG, "content fetch: http transaction lock timeout");
    }

    // Fetch content via API（凭据已由调用方预载，此处只读不碰 flash）
    bool ok = s_content_cred_ready &&
              xiaomi_note_fetch_content(s_content_request_id, s_content_buffer,
                                        kContentBufSize, &s_content_cred);

    if (got_lock) {
        release_network_http_transaction_lock();
    }

    if (!ok) {
        ESP_LOGW(TAG, "content fetch failed for id=%s", s_content_request_id);
        s_content_buffer[0] = '\0';
    } else if (s_content_buffer) {
        // ★ 必须判空：2026-09-15 coredump 显示栈溢出会把 ok 与 s_content_buffer
        //   一起写坏 —— ok 仍为真但指针已变 NULL，此处直接 strlen(NULL) 崩溃
        //   (LoadProhibited, excvaddr=0x0)。加判空后同类事故只降级为"加载失败"。
        ESP_LOGI(TAG, "content fetched: id=%s len=%d",
                 s_content_request_id, (int)strlen(s_content_buffer));
    }

    s_content_loading = false;
    vTaskDeleteWithCaps(NULL);  // 栈可能来自 PSRAM，必须 WithCaps 否则泄漏整个栈
}

void xiaomi_note_request_content(const char *note_id)
{
    if (!note_id || !note_id[0]) {
        ESP_LOGW(TAG, "content request: empty note_id, aborting");
        return;
    }

    ESP_LOGI(TAG, "content request: clearing previous, id=%s", note_id);

    // Clear any previous result
    xiaomi_note_clear_fetched_content();

    strncpy(s_content_request_id, note_id, sizeof(s_content_request_id) - 1);
    s_content_request_id[sizeof(s_content_request_id) - 1] = '\0';

    // ★ 在【本函数所在任务】上预载凭据（2026-09-16 根治）。
    //
    // 本函数由 UI/menu 任务调用，其栈在内部 RAM，读 NVS 合法。
    // 若把读取留在 content_fetch_task 内，一旦该任务降级到 PSRAM 栈，
    // NVS 读会触发关 cache → esp_task_stack_is_sane_cache_disabled()
    // 断言失败 (cache_utils.c:127) → 点开二级界面即重启（两次 coredump 实证）。
    //
    // 预载后【任务内不再有任何 flash 访问】，PSRAM 栈降级从此无害 ——
    // 这是把"任务不碰 flash"从注释约定变成代码结构上的保证。
    // 预载可能来自 PSRAM 栈任务（如 AI 任务的笔记 MCP 工具），
    // 读 NVS 会关 Flash cache，统一切到内部栈执行。
    s_content_cred_ready = internal_stack_call(
        [](void *) { return s_content_cred.preload(); }, nullptr);
    if (!s_content_cred_ready) {
        ESP_LOGW(TAG, "content request: credentials not configured, aborting");
        s_content_loading = false;
        s_content_request_id[0] = '\0';
        return;
    }

    s_content_loading = true;

    ESP_LOGI(TAG, "content request: spawning task, id=%s loading=%d",
             s_content_request_id, (int)s_content_loading);

    // Spawn dedicated task.
    // 绑 Core 0（网络任务核）：Core 1 被 LVGL/UI 占用。
    //
    // 栈尺寸沿革：
    //   16KB → 24KB（2026-09-15）：当时误判为"栈溢出"，实为 PSRAM 栈碰 NVS。
    //   24KB → 16KB（2026-09-16）：凭据已移出任务，且原 16KB 溢出真因是
    //     cJSON_Parse 递归 + TLS；那部分已把 sign_buf(2KB) 与凭据(1.5KB)
    //     移出栈。保留 20KB 作为两者之间的折中 —— 低于 16KB 才可能真溢出，
    //     高于 24KB 只会提高内部 RAM 分配失败率、逼着走 PSRAM 退路。
    constexpr uint32_t kContentFetchStack = 20480;  // 20KB
    BaseType_t ret = xTaskCreatePinnedToCore(
        content_fetch_task,
        "content_fetch",
        kContentFetchStack,
        nullptr,
        5,      // Priority
        nullptr,
        0       // Core 0
    );

    ESP_LOGI(TAG, "content request: xTaskCreate ret=%d", (int)ret);

    if (ret != pdPASS) {
        // 内部 SRAM 不足退路：PSRAM 栈。
        // ★ 曾经这条退路是致命的（任务内读 NVS → cache_utils.c:127 断言）。
        //   凭据预载后任务内无 flash 访问，此退路现在是安全的。
        ESP_LOGW(TAG, "content fetch task create failed (%u bytes), retry PSRAM stack",
                 (unsigned)kContentFetchStack);
        ret = xTaskCreatePinnedToCoreWithCaps(
            content_fetch_task,
            "content_fetch_ps",
            kContentFetchStack,
            nullptr,
            5,
            nullptr,
            0,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
        );
        ESP_LOGI(TAG, "content request: retry(PSRAM) xTaskCreate ret=%d", (int)ret);
    }

    if (ret != pdPASS) {
        ESP_LOGW(TAG, "content fetch task creation failed!");
        s_content_loading = false;
        s_content_request_id[0] = '\0';
    }
}

bool xiaomi_note_has_pending_content_request()
{
    return s_content_loading && s_content_request_id[0] != '\0';
}

const char *xiaomi_note_get_fetched_content()
{
    return s_content_buffer;
}

bool xiaomi_note_content_loading()
{
    return s_content_loading;
}

void xiaomi_note_clear_fetched_content()
{
    if (s_content_buffer) {
        heap_caps_free(s_content_buffer);
        s_content_buffer = nullptr;
    }
    s_content_request_id[0] = '\0';
    s_content_loading = false;
}

// ══════════════════════════════════════════════════════════════════
// 待办写回（阶段C）
// ══════════════════════════════════════════════════════════════════
//
// 为什么是"队列 + 常驻单任务"而不是"每次起一个任务"：
//   1. 并发 TLS 会被小米服务端拒绝（实测第二次连接 read r=-1, no data），
//      而写回与同步/内容拉取共用同一把事务锁 —— 单任务天然串行。
//   2. eTag 是乐观锁且【用一次即分叉】（实测 update 后值必变）。多条写
//      并发会在同一条目上交错，导致 code=0 但云端无效果。
//   3. 8KB 动态栈在本项目内部 SRAM 碎片化后常分配失败（实测 ret=-1），
//      常驻任务只需创建一次，规避反复分配。
namespace {

constexpr size_t kTodoWriteQueueMax = 24;
// 单个清单一次写回最多合并多少子项变更（与 kXiaomiTodoMaxSubItems 同量级）。
constexpr size_t kSubWriteMax = 16;
// 写任务被唤醒后的收拢窗口（ms）：等同一批 UI flush 的入队全部到齐再出队合并。
// 取值权衡：太短则合并不全（同清单被拆成多次 POST，eTag 必然冲突）；
// 太长则用户感知到写回延迟。UI 侧 flush 是同步循环连续调用，几百毫秒足够。
constexpr uint32_t kWriteCollectWindowMs = 400;
// 12KB：写回链路比 content_fetch 轻（单次 POST，响应 ~4KB，无 30KB 流式解析）。
// ★ 实测内部 SRAM largest 仅 15.8KB，20KB 栈必然分配失败（2026-09-15 实测）。
constexpr uint32_t kTodoWriteStack = 12288;

// 合并后的写回单元：一个清单的【全部】子项变更并入一条，或一条整条待办。
//
// ★ 为什么按 id 合并（实测 2026-09-16）：
//   服务端把一个清单当作【一个 entity】，eTag 是 entity 级的且用一次即分叉。
//   若同一清单勾 3 个子项就发 3 次 POST，第 1 次成功即作废 eTag，第 2、3 次
//   必然 conflictType="eTag" 被拒 —— 用户看到"勾了 4 个只上去 1 个"。
//   所以队列里同一 id 的所有子项变更必须收拢成【一次】POST。
struct TodoWriteItem {
    char id[24];
    // 整条写回：item_index == kTodoWriteWhole，用 finish 作为目标完成态。
    bool whole;
    bool whole_finish;
    // 子项写回：本单元要一次性写回的子项下标与目标态。
    size_t sub_indices[kSubWriteMax];
    bool sub_finishes[kSubWriteMax];
    size_t sub_count;
    // ★ 子项写回的素材快照：入队时刻的 content 原文（PSRAM，随出队释放）。
    //   必须是"快照"而不是执行时再取 —— 见 write_one 里关于"连勾只上去一个"
    //   的长注释。整条写回不需要，保持 nullptr。
    char *base_content;
    size_t base_content_len;
};

EXT_RAM_BSS_ATTR TodoWriteItem s_write_queue[kTodoWriteQueueMax];
volatile size_t s_write_head = 0;
volatile size_t s_write_tail = 0;
volatile bool s_writer_running = false;
volatile XiaomiTodoWriteResult s_write_result = XiaomiTodoWriteResult::kIdle;
char s_write_failed_id[24] = {};
// 本批次是否出现过 eTag 冲突（-2）—— 批次结束后据此触发重新同步补 eTag。
bool s_write_conflict_seen = false;

// ★ 常驻写任务的唤醒信号（二进制）。任务无数据时阻塞在这里，
//   不占用 CPU，也不需要反复重建任务 —— 见 request 里的长注释。
StaticSemaphore_t s_writer_wake_buf;
SemaphoreHandle_t s_writer_wake = nullptr;
// 常驻任务是否已创建（nullptr 任务句柄无法区分"未创建"与"已退出"，
// 故单独立此标志）。
bool s_todo_writer_task_alive = false;

size_t write_queue_depth()
{
    const size_t head = s_write_head;
    const size_t tail = s_write_tail;
    return head >= tail ? head - tail : (kTodoWriteQueueMax - tail + head);
}

// 组装并发送一条写回。成功返回 true。
bool write_one(const TodoWriteItem &item)
{
    if (!xiaomi_todo_xfer_can_write(item.id)) {
        ESP_LOGW(TAG, "todo write: id=%s 无写回素材（eTag 缺失或已失效）",
                 item.id);
        return false;
    }
    const char *etag = xiaomi_todo_xfer_etag(item.id);
    if (!etag || !etag[0]) {
        ESP_LOGW(TAG, "todo write: id=%s etag 为空，无法写回", item.id);
        return false;
    }
    if (item.whole) {
        ESP_LOGI(TAG, "todo write: id=%s 整条 finish=%d etag=%s 开始",
                 item.id, item.whole_finish ? 1 : 0, etag);
    } else {
        ESP_LOGI(TAG, "todo write: id=%s 子项 %u 个 etag=%s 开始",
                 item.id, (unsigned)item.sub_count, etag);
        for (size_t k = 0; k < item.sub_count; k++) {
            ESP_LOGI(TAG, "todo write:   sub[%u]=%d",
                     (unsigned)item.sub_indices[k],
                     item.sub_finishes[k] ? 1 : 0);
        }
    }

    // 8KB 组装缓冲：entity 原文实测 531~821 字节，清单 content 约 200 字节，
    // 合成后的 record 信封为两者之和 —— 8KB 有 8 倍余量。
    constexpr size_t kBuildBufSize = 8192;
    char *entity_buf = static_cast<char *>(
        heap_caps_malloc(kBuildBufSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    char *record_buf = static_cast<char *>(
        heap_caps_malloc(kBuildBufSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    char *resp_buf = static_cast<char *>(
        heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!entity_buf || !record_buf || !resp_buf) {
        ESP_LOGW(TAG, "todo write: build buffer alloc failed");
        if (entity_buf) heap_caps_free(entity_buf);
        if (record_buf) heap_caps_free(record_buf);
        if (resp_buf) heap_caps_free(resp_buf);
        return false;
    }

    bool ok = false;
    char *saved_content = nullptr;  // 清单子项：POST 成功后更新旁路表 content 缓存
    do {
        // 1) 组装 entity
        size_t ent_len = 0;
        if (item.whole) {
            // 白名单重建（只发 build_record 的 24 字段，isFinish 取本次意图）
            ent_len = xiaomi_todo_xfer_build_entity(item.id, item.whole_finish,
                                                     entity_buf, kBuildBufSize);
            if (ent_len == 0) {
                ESP_LOGW(TAG, "todo write: entity 重建失败 id=%s", item.id);
                break;
            }
        } else {
            // 清单子项：改的是 content 内 subTodoEntities[k].isFinish，
            // 而 content 是 entity 里的一个【JSON 字符串值】，必须连带更新。
            // 用 cJSON 做这一步：解析 entity → 替换 content 字符串 →
            // 重新序列化。清单 entity 的字段集固定，重建不涉及未知字段。
            if (!item.base_content || item.base_content_len == 0) {
                ESP_LOGW(TAG, "todo write: id=%s 缺素材快照，放弃本条", item.id);
                break;
            }
            if (item.sub_count == 0) {
                ESP_LOGW(TAG, "todo write: id=%s 子项变更为空，放弃本条", item.id);
                break;
            }
            char *content_buf = static_cast<char *>(heap_caps_malloc(
                kBuildBufSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (!content_buf) {
                ESP_LOGW(TAG, "todo write: content buf alloc failed");
                break;
            }
            // ★ 素材来源必须是【本条入队时刻】的 content，而不是旁路表的当前值。
            //
            //   实测 2026-09-16（"取消 4 个子项，云端只取消了 1 个"的根因）：
            //   写任务是串行队列，UI 连勾几下会有多条子项意图排队。原先每条都在
            //   这里调 xiaomi_todo_xfer_build_content —— 它从旁路表取 content，
            //   而后一条执行时前一条已经把结果写回旁路表了，于是每条都基于
            //   "前一条的中间态"再派生出自己那个 bit，服务端按顺序收到后互相
            //   覆盖，最终只留下最后一条。用户看到的就是"勾了 4 个只上去 1 个"。
            //
            //   正解：① 每条意图在自己入队时就把"我要基于的 content 原文"拷下来；
            //        ② 同一清单的多个子项变更在队列里合并成一次 POST（eTag 是
            //           entity 级的，用一次即分叉，发多次必然第二次起冲突）。
            const size_t c_len = xiaomi_todo_xfer_content_apply_multi(
                item.base_content, item.base_content_len, item.sub_indices,
                item.sub_finishes, item.sub_count, content_buf, kBuildBufSize);
            if (c_len == 0) {
                ESP_LOGW(TAG, "todo write: content 手术失败 id=%s 子项数=%u",
                         item.id, (unsigned)item.sub_count);
                heap_caps_free(content_buf);
                break;
            }

            // ★ 从已修补的 content_buf 计算正确的顶层 isFinish。
            //   不能用 keep_source_is_finish=true —— 它从 entity_json 读原始
            //   content（两个子项都 done）→ 算出 isFinish=1 → 服务端覆盖修改。
            bool all_sub_done = false;
            {
                cJSON *cnt = cJSON_Parse(content_buf);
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
                        all_sub_done = (total > 0 && done_cnt == total);
                    }
                    cJSON_Delete(cnt);
                }
            }

            // 更新旁路表 content 缓存
            xiaomi_todo_xfer_update_content(item.id, content_buf);

            // 白名单重建 entity —— 用修补后的 isFinish（而非原始值）。
            char *entity_raw = static_cast<char *>(heap_caps_malloc(
                kBuildBufSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (!entity_raw) {
                heap_caps_free(content_buf);
                break;
            }
            const size_t raw_len = xiaomi_todo_xfer_build_entity(
                item.id, all_sub_done, entity_raw, kBuildBufSize,
                false /* 不从源 content 读 isFinish，用刚算的值 */);
            if (raw_len == 0) {
                ESP_LOGW(TAG, "todo write: entity 重建失败 id=%s", item.id);
                heap_caps_free(entity_raw);
                heap_caps_free(content_buf);
                break;
            }

            cJSON *ent_json = cJSON_Parse(entity_raw);
            heap_caps_free(entity_raw);
            if (!ent_json) {
                ESP_LOGW(TAG, "todo write: entity 解析失败 id=%s", item.id);
                heap_caps_free(content_buf);
                break;
            }
            // 用子项手术后的 content 覆盖重建 entity 里的 content
            cJSON_DeleteItemFromObject(ent_json, "content");
            cJSON_AddStringToObject(ent_json, "content", content_buf);
            saved_content = content_buf;  // 保存，POST 成功后更新旁路表
            // 不在这里 free —— POST 成功后才需要，失败则放弃

            char *rebuilt = cJSON_PrintUnformatted(ent_json);
            cJSON_Delete(ent_json);
            if (!rebuilt) {
                ESP_LOGW(TAG, "todo write: entity 重建失败 id=%s", item.id);
                break;
            }
            const size_t rbl = strlen(rebuilt);
            if (rbl + 1 > kBuildBufSize) {
                ESP_LOGW(TAG, "todo write: entity 重建过大 %u", (unsigned)rbl);
                cJSON_free(rebuilt);
                break;
            }
            memcpy(entity_buf, rebuilt, rbl + 1);
            ent_len = rbl;
            cJSON_free(rebuilt);
        }

        if (ent_len < 2 || entity_buf[ent_len - 1] != '}') {
            ESP_LOGW(TAG, "todo write: entity 非对象字面量");
            break;
        }

        // 2) 套信封：★ 发送必须【扁平】—— contentJson 内直接摊开 entity 字段。
        //    嵌套发送服务端恒返回 10008 "entity content is empty"（实测）。
        //    ★ assets 是 contentJson 的【兄弟字段】（在 contentJson 内部），
        //      对齐 Python build_record 的 `{**ent, "assets": []}`：
        //          {"type":"entity","contentJson":{...字段...,"assets":[]}}
        //      entity_buf 是 `{...}` 且末字节为 '}'，故用 (ent_len - 1) 吃掉那个
        //      闭合括号，再补 `,"assets":[]}}` —— 两个括号分别闭合 contentJson
        //      和顶层。少写一个会让服务端拿不到合法 JSON，回含糊的
        //      code=-1 "服务维护中,请等待"（曾长期误判为字段/签名问题）。
        const int rn = snprintf(record_buf, kBuildBufSize,
                                "{\"type\":\"entity\",\"contentJson\":%.*s,"
                                "\"assets\":[]}}",
                                (int)(ent_len - 1), entity_buf);
        if (rn <= 0 || static_cast<size_t>(rn) >= kBuildBufSize) {
            ESP_LOGW(TAG, "todo write: record 组装失败 (%d)", rn);
            break;
        }

        // 3) POST
        const int code = xiaomi_note_update_todo(item.id, etag, record_buf,
                                                 resp_buf, 4096);
        // ★ -2 = eTag 冲突（服务端 code=0 但 conflictType="eTag"，拒绝写入）。
        //   标记下来，批次结束后触发重新同步刷新 eTag（拿旧 eTag 重试无效）。
        if (code == -2) {
            s_write_conflict_seen = true;
            xiaomi_todo_xfer_invalidate_etag(item.id);
            ESP_LOGW(TAG, "todo write: id=%s eTag 陈旧，已作废，等重新同步",
                     item.id);
        }
        if (code != 0) {
            ESP_LOGW(TAG, "todo write: id=%s item=%s code=%d 失败", item.id,
                     item.whole ? "整条" : "子项",
                     code);
            break;
        }

        // ★ eTag 作废已移到 writer 循环层（见 todo_writer_task）。
        //   原因：清单待办的所有子项共享同一个 eTag。若 write_one 内部作废，
        //   后续 POST 会拿到已失效的 eTag → 服务端静默丢弃。
        //   修法：write_one 只写不废；writer 在【下一个不同 ID】或【队列空】时
        //   才把上一个 ID 的 eTag 作废 —— 同 ID 的所有子项合并为一次 POST，
        //   合并不掉的（跨批次）共用同一轮 eTag。
        ESP_LOGI(TAG, "todo write: id=%s item=%s 成功", item.id,
                 item.whole ? "整条" : "子项");
        // 清单子项：POST 成功后更新旁路表 content 缓存，
        // 否则同一清单的第二个子项写回会用旧 content（第一个子项 isFinish 未更新）。
        if (saved_content) {
            xiaomi_todo_xfer_update_content(item.id, saved_content);
            // ★ 同步更新 entity_json 里的 content 字段 —— 否则 build_entity
            // 从 entity_json 读到的还是原始 content，连勾多条时第二条以后
            // 的写回 isFinish 算错。
            xiaomi_todo_xfer_update_entity_content(item.id, saved_content);
        }
        ok = true;
    } while (false);

    if (saved_content) heap_caps_free(saved_content);
    heap_caps_free(entity_buf);
    heap_caps_free(record_buf);
    heap_caps_free(resp_buf);
    return ok;
}

void todo_writer_task(void *param)
{
    (void)param;
    ESP_LOGI(TAG, "todo writer task started (resident)");

    for (;;) {
        // 无批次时阻塞等待唤醒 —— 不占 CPU，也不退出（栈只分配一次）。
        if (xSemaphoreTake(s_writer_wake, portMAX_DELAY) != pdTRUE) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        // ★★ 收拢窗口：唤醒后先等一小段静默期再出队。
        //
        //   实测 2026-09-16（连勾 4 个子项只上去 1 个）：
        //   UI 侧的 flush_pending_when_writable() 是【逐条】调 request() 的，
        //   而 request() 会立刻唤醒本任务。若唤醒即出队，第一条入队后立刻被
        //   取走，紧随其后的第二、三条才入队 —— 于是同一个清单被拆成多个
        //   队列单元、发成多次 POST。而 eTag 是 entity 级的、用一次即分叉，
        //   第二次起必然 conflictType="eTag" 被拒。
        //
        //   加一个短静默窗口，让同一批 UI flush 的入队全部落进队列后再合并，
        //   就能把"同一清单的 N 个子项变更"收成一次 POST。
        //   窗口只在本任务刚被唤醒时生效，不会给稳态写入加延迟。
        vTaskDelay(pdMS_TO_TICKS(kWriteCollectWindowMs));

        bool any_failed = false;
        // 本批次是否出现过【非 eTag 冲突】的失败。用于区分"仅需刷新 eTag 后
        // 重发"（正常时序）与"真失败"（网络/字段/权限问题）。
        bool any_non_conflict_failure = false;
        s_write_failed_id[0] = '\0';

        // ★ 延迟 eTag 作废：清单待办的多个子项共享同一个 eTag，
        //   必须等同 ID 的所有子项都写完再作废。否则第二个子项会拿到已失效的 eTag。
        //   做法：记录"上一个已写成功的 ID"，遇到不同 ID 或队列空时才作废。
        char last_written_id[24] = {};

        while (true) {
            const size_t head = s_write_head;
            if (head == s_write_tail) break;  // 队列已空
            s_write_result = XiaomiTodoWriteResult::kWriting;
            TodoWriteItem item = s_write_queue[s_write_tail];
            // ★ 取走即转移所有权：item 是按值拷的，指针仍指向同一块 PSRAM。
            //   槽位必须立刻置空，否则下次入队复用该槽时会漏掉一次 free
            //   （而这里 free 掉的话 item 里的指针就成了悬垂）。
            s_write_queue[s_write_tail].base_content = nullptr;
            s_write_queue[s_write_tail].base_content_len = 0;
            s_write_tail = (s_write_tail + 1) % kTodoWriteQueueMax;

            // ★★ 出队时把队列里【其余同 id 的子项单元】一并吸收。
            //
            //   为什么入队合并还不够（实测 2026-09-16，连勾 4 个子项只上去 1 个）：
            //   UI 侧 flush_pending_when_writable() 是【逐条】调 request 的，而
            //   其中可能已有上一轮就 submitted 的条目 —— 它会先单独形成一个
            //   队列单元并被消费；紧随其后的几条才合并成另一个单元。于是队列里
            //   出现【同 id 的两个单元】，第一次 POST 成功即作废 entity 级 eTag，
            //   第二个单元必然 conflictType="eTag" 被拒。
            //   所以在消费端再合并一次：同 id 的所有子项变更必须【一次性】发出。
            //   整条单元（whole）与子项单元不混 —— 语义不同，各自成批。
            {
                const bool item_whole = item.whole;
                size_t i = s_write_tail;
                // 注意：head 在吸收过程中可能被并发入队推进，这里按已发布的
                // s_write_head 重新取一次快照，避免把新入队的条目漏掉。
                size_t absorb_head = s_write_head;
                while (i != absorb_head) {
                    TodoWriteItem &other = s_write_queue[i];
                    const size_t next_i = (i + 1) % kTodoWriteQueueMax;
                    if (strcmp(other.id, item.id) == 0 &&
                        other.whole == item_whole) {
                        if (item_whole) {
                            item.whole_finish = other.whole_finish;
                        } else {
                            for (size_t k = 0; k < other.sub_count; k++) {
                                bool found = false;
                                for (size_t m = 0; m < item.sub_count; m++) {
                                    if (item.sub_indices[m] ==
                                        other.sub_indices[k]) {
                                        item.sub_finishes[m] =
                                            other.sub_finishes[k];
                                        found = true;
                                        break;
                                    }
                                }
                                if (found) continue;
                                if (item.sub_count >= kSubWriteMax) {
                                    ESP_LOGW(TAG,
                                             "todo write: 出队合并已满，"
                                             "id=%s 余下子项留在后续单元",
                                             item.id);
                                    continue;
                                }
                                item.sub_indices[item.sub_count] =
                                    other.sub_indices[k];
                                item.sub_finishes[item.sub_count] =
                                    other.sub_finishes[k];
                                item.sub_count++;
                            }
                        }
                        // 从环形队列摘除 other：把它后面的元素整体前移一格。
                        //   （队列很短，O(n) 搬移远比维护链表简单且更省内存。）
                        size_t j = i;
                        while (j != absorb_head) {
                            const size_t jn = (j + 1) % kTodoWriteQueueMax;
                            if (jn == absorb_head) break;
                            s_write_queue[j] = s_write_queue[jn];
                            j = jn;
                        }
                        // ★ 被搬走的前驱槽位里可能留下一个【同 id】的 base_content
                        //   指针副本 —— 那是 other 已转移给 item 的所有权，不能
                        //   二次释放（会 double-free）。逐个前移后，末尾槽位
                        //   （原 other 所在）已被覆盖，只需清空搬移后的空位。
                        absorb_head =
                            (absorb_head + kTodoWriteQueueMax - 1) %
                            kTodoWriteQueueMax;
                        s_write_head = absorb_head;
                        s_write_queue[absorb_head].base_content = nullptr;
                        s_write_queue[absorb_head].base_content_len = 0;
                        // 不推进 i —— 前移后 i 位置已是下一个待查元素。
                        ESP_LOGI(TAG,
                                 "todo write: 出队吸收同 id 单元 id=%s "
                                 "(子项数=%u)",
                                 item.id, (unsigned)item.sub_count);
                        continue;
                    }
                    i = next_i;
                }
            }

            // ★ 遇到新 ID 时，先把上一个 ID 的 eTag 作废。
            if (last_written_id[0] &&
                strcmp(last_written_id, item.id) != 0) {
                xiaomi_todo_xfer_invalidate_etag(last_written_id);
                ESP_LOGI(TAG, "todo batch: eTag 已作废 id=%s（换到新 ID）",
                         last_written_id);
                last_written_id[0] = '\0';
            }

            // ★ 指数退避重试（参考 Todoist/Nextcloud CalDAV 模式）：
            //   瞬态失败（网络超时、TLS 握手失败等）用 1s/2s/4s 退避重试 3 次。
            //   eTag 冲突（code=-2）不重试 —— 旧 eTag 重试多少次都没用，必须先同步。
            constexpr int kMaxAttempts = 3;
            constexpr uint32_t kBackoffMs[] = {1000, 2000, 4000};
            bool ok = false;
            for (int attempt = 0; attempt < kMaxAttempts; attempt++) {
                if (attempt > 0) {
                    ESP_LOGI(TAG, "todo write: id=%s 第 %d 次重试（退避 %u ms）",
                             item.id, attempt + 1,
                             (unsigned)kBackoffMs[attempt - 1]);
                    vTaskDelay(pdMS_TO_TICKS(kBackoffMs[attempt - 1]));
                }

                const bool got_lock =
                    acquire_network_http_transaction_lock(pdMS_TO_TICKS(30000));
                if (!got_lock) {
                    ESP_LOGW(TAG, "todo write: lock timeout, aborting batch");
                    any_failed = true;
                    break;
                }

                ok = write_one(item);
                release_network_http_transaction_lock();

                if (ok) break;
                // eTag 冲突（-2）不退避重试 —— 需要先同步补 eTag。
                if (s_write_conflict_seen) {
                    ESP_LOGW(TAG, "todo write: id=%s eTag 冲突，停止退避重试",
                             item.id);
                    break;
                }
            }

            if (ok) {
                snprintf(last_written_id, sizeof(last_written_id), "%s",
                         item.id);
            } else {
                any_failed = true;
                if (!s_write_conflict_seen) {
                    any_non_conflict_failure = true;
                }
                // ★ 区分"仅 eTag 冲突"与"真失败"：本轮冲突时 s_write_conflict_seen
                //   已被置位，且本条未成功。只要本轮没有【非冲突】的失败，
                //   结果就报 kFailedEtagRefresh —— UI 据此保留意图且【不消耗】
                //   重发上限（否则连勾多条的意图会被冲突耗尽后静默丢弃）。
                snprintf(s_write_failed_id, sizeof(s_write_failed_id), "%s",
                         item.id);
                ESP_LOGW(TAG, "todo write: id=%s %s FAILED%s", item.id,
                         item.whole ? "整条" : "子项批",
                         s_write_conflict_seen ? "（仅 eTag 冲突，待刷新后重发）"
                                               : "");
            }

            // ★ 本条已用尽素材快照（无论成败）：释放，避免每条意图泄漏一份
            //   content 副本。
            if (item.base_content) {
                heap_caps_free(item.base_content);
                item.base_content = nullptr;
            }
        }

        // ★ 队列空：把最后一个 ID 的 eTag 作废。
        if (last_written_id[0]) {
            xiaomi_todo_xfer_invalidate_etag(last_written_id);
            ESP_LOGI(TAG, "todo batch: eTag 已作废 id=%s（批次结束）",
                     last_written_id);
        }

        // ★ 结果分三态：全成功 / 仅 eTag 冲突（可恢复，UI 不消耗重发上限）/
        //   真失败。冲突是连勾多条的【正常时序】—— 同一清单的 eTag 用一次即
        //   分叉，前几次必然撞上，报成 kFailed 会让 UI 的 attempts 被耗光。
        XiaomiTodoWriteResult batch_result = XiaomiTodoWriteResult::kSuccess;
        if (any_failed) {
            batch_result = any_non_conflict_failure
                               ? XiaomiTodoWriteResult::kFailed
                               : XiaomiTodoWriteResult::kFailedEtagRefresh;
        }
        s_write_result = batch_result;
        // ★ 先置 running=false 再发结果：入队路径据此判断"是否可以唤醒"。
        s_writer_running = false;
        ESP_LOGI(TAG, "todo writer batch done: result=%d",
                 static_cast<int>(s_write_result));

        // ★ 冲突后自动补一轮同步（刷新 eTag）。
        //
        //   实测：旁路表 eTag 比云端旧一个版本时，服务端返回 code=0 但
        //   conflictType="eTag" 拒绝写入。此时拿旧 eTag 重试多少次都没用 ——
        //   必须先同步拿到新 eTag。同步后 UI 保留的 pending 意图会自动重发
        //   （kFailed 不再清除 pending，见 ui_todo_page.cpp）。
        if (any_failed && s_write_conflict_seen) {
            s_write_conflict_seen = false;
            ESP_LOGI(TAG, "todo batch: 检测到 eTag 冲突，触发重新同步补 eTag");
            xiaomi_note_sync_status_store(XiaomiNoteSyncStatus::kIdle);
            app_event_group_set_bits(kVisibleXiaomiNotesSyncBit);
        }
    }
}

}  // namespace

void xiaomi_note_request_todo_write(const char *id, size_t item_index,
                                    bool finish)
{
    if (!id || !id[0]) return;

    // ★ 按 id 收拢，而不是按 (id, item_index) 去重。
    //   理由：一个清单的所有子项共享同一条 entity 级 eTag，一次 POST 只能成功
    //   一次，所以同一清单的多个子项变更必须并进【同一条】队列单元，
    //   最终合成一次 POST。整条写回是排他的独立单元，与子项单元不混。
    const bool want_whole = (item_index == kTodoWriteWhole);
    bool merged = false;
    const size_t head = s_write_head;
    for (size_t i = s_write_tail; i != head; i = (i + 1) % kTodoWriteQueueMax) {
        TodoWriteItem &qi = s_write_queue[i];
        if (strcmp(qi.id, id) != 0) continue;
        if (want_whole) {
            // 同一 id 已有整条意图 → 覆盖目标态即可（互相排斥）。
            if (!qi.whole) continue;   // 已有子项单元，另开一条整条单元
            qi.whole_finish = finish;
        } else {
            if (qi.whole) continue;    // 整条单元不能塞子项
            // 同一子项重复勾选 → 覆盖；新子项 → 追加。
            bool found = false;
            for (size_t k = 0; k < qi.sub_count; k++) {
                if (qi.sub_indices[k] == item_index) {
                    qi.sub_finishes[k] = finish;
                    found = true;
                    break;
                }
            }
            if (!found) {
                if (qi.sub_count >= kSubWriteMax) {
                    ESP_LOGW(TAG,
                             "todo write: id=%s 子项合并已满(%u)，另开队列单元",
                             id, (unsigned)kSubWriteMax);
                    continue;
                }
                qi.sub_indices[qi.sub_count] = item_index;
                qi.sub_finishes[qi.sub_count] = finish;
                qi.sub_count++;
            }
            // ★ 素材快照保持不动：它固定的是"本批次开始前"的 content 原文，
            //   后追加的子项也应基于同一份原文派生，才能一次 POST 全部带上。
        }
        ESP_LOGI(TAG, "todo write: 合并到既有单元 id=%s (子项数=%u)",
                 id, (unsigned)qi.sub_count);
        merged = true;
        break;
    }

    if (!merged) {
        const size_t next = (s_write_head + 1) % kTodoWriteQueueMax;
        if (next == s_write_tail) {
            ESP_LOGW(TAG, "todo write: 队列已满，丢弃 id=%s", id);
            return;
        }
        TodoWriteItem &qi = s_write_queue[s_write_head];
        snprintf(qi.id, sizeof(qi.id), "%s", id);
        qi.whole = want_whole;
        qi.whole_finish = want_whole ? finish : false;
        qi.sub_count = 0;
        qi.base_content = nullptr;
        qi.base_content_len = 0;
        // ★ 在【入队时刻】固定素材：此刻旁路表还没被本批次任何写回改动过，
        //   所以同一清单的所有子项意图都从同一份原始 content 派生，一次
        //   POST 全部带上，互不覆盖。
        //   见 write_one 里"连勾只上去一个"的长注释。
        if (!want_whole) {
            size_t snap_len = 0;
            qi.base_content = xiaomi_todo_xfer_content_snapshot(id, &snap_len);
            qi.base_content_len = snap_len;
            if (!qi.base_content) {
                ESP_LOGW(TAG,
                         "todo write: 子项素材快照失败，跳过入队 id=%s idx=%u",
                         id, (unsigned)item_index);
                return;   // 不留半成品条目在队列里
            }
            qi.sub_indices[0] = item_index;
            qi.sub_finishes[0] = finish;
            qi.sub_count = 1;
        }
        s_write_head = next;
    }

    if (s_write_result == XiaomiTodoWriteResult::kIdle ||
        s_write_result == XiaomiTodoWriteResult::kSuccess ||
        s_write_result == XiaomiTodoWriteResult::kFailed ||
        s_write_result == XiaomiTodoWriteResult::kFailedEtagRefresh) {
        s_write_result = XiaomiTodoWriteResult::kPending;
    }

    s_writer_running = true;

    // ★ 常驻任务，只在首次入队时创建一次。
    //
    // 为什么必须常驻（2026-09-15 实测修正）：
    //   原实现每次入队新建、队列空即 vTaskDelete 退出，导致每次勾选都要
    //   新申请 12KB【连续】内部 RAM。系统运行越久碎片越多，随后
    //   反复出现 `内部栈创建失败(12288)，放弃本次写回` —— 写回被静默丢弃。
    //   实测开机 30 秒后 internal_largest 已降到 14336，余量仅 2KB。
    //   常驻后这 12KB 只在内存最充裕的时刻分配一次，之后永不受碎片影响。
    //
    // 栈必须走内部 RAM：调用链会读 NVS (xiaomi_note_update_todo →
    // load_credentials)，PSRAM 栈碰 flash 会触发
    // esp_task_stack_is_sane_cache_disabled() 断言崩溃 (cache_utils.c:127)。
    // 故【不能】用 PSRAM 栈降级。
    if (!s_writer_wake) {
        s_writer_wake = xSemaphoreCreateBinaryStatic(&s_writer_wake_buf);
    }
    if (!s_writer_wake) {
        ESP_LOGE(TAG, "todo write: 信号量创建失败，放弃本次写回");
        s_writer_running = false;
        s_write_result = XiaomiTodoWriteResult::kFailed;
        return;
    }

    if (!s_todo_writer_task_alive) {
        xiaomi_note_todo_writer_prestart();
        if (!s_todo_writer_task_alive) {
            // ★ 内部 RAM 碎片化时创建会失败，但写请求已入队（上面 733-744）。
            //   不设 kFailed —— 否则 UI 会认为写回已结束并清除 pending。
            //   不清队列 —— 下次入队会再次尝试，一旦成功，积压的写请求
            //   会被一次性消费。s_write_result 保持 kPending，UI 继续等待。
            ESP_LOGW(TAG, "todo write: 内部栈创建失败(%u)，写请求已排队，等下次重试",
                     (unsigned)kTodoWriteStack);
            return;
        }
    }

    // ★ 无条件唤醒（不依赖上一轮是否跑完）。二进制信号量重复 give 无害，
    //   而"仅在 !running 时 give"会把「任务刚处理完本批、尚未清 running」
    //   窗口内入队的条目永久丢失 —— 那正是最常见的丢写回场景。
    xSemaphoreGive(s_writer_wake);
    s_writer_running = true;
}

void xiaomi_note_todo_writer_prestart()
{
    if (s_todo_writer_task_alive) return;

    if (!s_writer_wake) {
        s_writer_wake = xSemaphoreCreateBinaryStatic(&s_writer_wake_buf);
    }
    if (!s_writer_wake) {
        ESP_LOGW(TAG, "writer 预热：信号量创建失败");
        return;
    }

    const BaseType_t ret = xTaskCreatePinnedToCore(
        todo_writer_task, "todo_writer", kTodoWriteStack, nullptr,
        5, nullptr, 0);
    if (ret != pdPASS) {
        ESP_LOGW(TAG, "writer 预热失败：内部栈 %u 创建失败（largest=%u）",
                 (unsigned)kTodoWriteStack,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        return;
    }
    s_todo_writer_task_alive = true;
    ESP_LOGI(TAG, "writer 任务已开机常驻（栈 %u），避开运行期碎片",
             (unsigned)kTodoWriteStack);
}

XiaomiTodoWriteResult xiaomi_note_todo_write_result()
{
    return s_write_result;
}

const char *xiaomi_note_todo_write_failed_id()
{
    return s_write_failed_id;
}

void xiaomi_note_todo_write_result_clear()
{
    if (s_writer_running) return;
    s_write_result = XiaomiTodoWriteResult::kIdle;
    s_write_failed_id[0] = '\0';
}

size_t xiaomi_note_todo_write_queue_depth()
{
    return write_queue_depth();
}

bool xiaomi_note_todo_writer_running()
{
    return s_writer_running;
}
