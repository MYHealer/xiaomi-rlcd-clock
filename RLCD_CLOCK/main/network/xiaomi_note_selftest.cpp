// 小米笔记/待办 开机自测后门实现。详见 .h 中的三条设计约束。
#include "app_event_group.h"
#include "xiaomi_note_selftest.h"

#include "xiaomi_note_state.h"
#include "xiaomi_todo_xfer.h"
#include "ui_todo_page.h"      // u 命令：读 UI stats 标签文本
#include "active_work_page_state_internal.h"   // m/o 命令：注入遥控器选中请求
#include "ui_task_notify.h"                    // m/o 命令：唤醒 UI 任务消费请求
#include "work_page_ids.h"
#include "xiaozhi_voice.h"     // k 命令：调试模拟唤醒词命中
#include "xiaoling_protocol.h" // y 命令：注入 TTS 测试帧验证下行播放链路
#include "device_settings_persistence.h" // A 命令：切换节能自动返回
#include "xiaozhi_auto_return_state.h"

#include "cJSON.h"
#include <driver/uart.h>
#include <esp_console.h>
#include <lwip/sockets.h>      // WiFi UDP 调试通道
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <stdio.h>
#include <string.h>

namespace {
constexpr char kTag[] = "note_selftest";

constexpr uint32_t kSyncWaitTimeoutMs = 180000;  // 等同步完成的上限
// 实测：真实网络同步约 15~25s 填完旁路表；但网络调度/省电门控可能推迟，
// 留 180s 余量以免把"还没同步"误判为"同步失败"。
constexpr uint32_t kStackBytes = 16384;  // 16KB：写回验证会走 cJSON/TLS 链路

// ★★ 自动写回开关（2026-09-15 改为默认关闭）。
//
// 为什么关：开机自测的写回用例会把被测条目的 eTag【写废】（eTag 用一次
// 即分叉，作废后同 id 再写必回"无写回素材"）。于是开机 30 秒内，
// 旁路表里 6 条待办的 eTag 全被自测消耗掉 —— 之后再从 UI 真实勾选，
// 全部失败。**自测污染了它自己要验证的环境。**
//
// 现在改为【串口命令驱动】：要测哪条、测几次，由命令决定，开机不再动数据。
// 需要回归跑全量自测时，把此开关置 true 即可。
constexpr bool kAutoWriteback = false;  // 正式版关闭（会写废 eTag，污染后续真实勾选）

// ★ 子项全场景 autopilot —— 【已停用】。
//
// 停用原因：串口后门改用 esp_console 之后，PC 端能可靠下发命令了，
// 不需要设备开机自己跑（自己跑会开机即改用户数据、写废 eTag）。
// 场景驱动改为 PC 端脚本 test_checklist_sync.py 通过串口命令发起。
constexpr bool kSubItemAutopilot = false;
constexpr char kAutopilotTodoId[] = "14196715500208224";  // 10 子项测试清单

// 把 UTF-8 文本按显示宽度安全截断（不切断多字节序列），写入 out。
void safe_copy(char *out, size_t out_size, const char *src)
{
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!src) return;
    size_t n = strlen(src);
    if (n >= out_size) {
        n = out_size - 1;
        while (n > 0 && (static_cast<unsigned char>(src[n]) & 0xC0) == 0x80) n--;
    }
    memcpy(out, src, n);
    out[n] = '\0';
}

// 打印一条清单待办的子项解析结果。
// snippet 的自研编码（extract_todos 写入）：
//   snippet[0]        = 子项数 N
//   snippet[1..N]     = 每个子项的 UTF-8 字节长度
//   snippet[1+N..2N]  = 完成位图（每子项 1 字节 0/1）
//   snippet[1+2N..]   = 各子项文本，每段以 '\0' 结尾
void dump_checklist(const XiaomiNoteEntry &e)
{
    const unsigned char *sn = reinterpret_cast<const unsigned char *>(e.snippet);
    int n = sn[0];
    if (n <= 0 || n > static_cast<int>(kXiaomiTodoMaxSubItems)) {
        ESP_LOGW(kTag, "  [清单] 子项数异常 N=%d（上限 %d）", n,
                 static_cast<int>(kXiaomiTodoMaxSubItems));
        return;
    }

    ESP_LOGI(kTag, "  [清单] N=%d 子项:", n);
    size_t pos = 1 + 2 * static_cast<size_t>(n);
    for (int k = 0; k < n; k++) {
        const uint8_t len = sn[1 + k];
        const bool done = (sn[1 + n + k] != 0);
        if (pos >= sizeof(e.snippet)) {
            ESP_LOGW(kTag, "    #%d 文本区越界 (pos=%u)", k + 1,
                     static_cast<unsigned>(pos));
            break;
        }
        const char *text = reinterpret_cast<const char *>(&sn[pos]);
        char buf[64];
        safe_copy(buf, sizeof(buf), text);
        ESP_LOGI(kTag, "    #%d %s len=%u \"%s\"", k + 1, done ? "[x]" : "[ ]",
                 static_cast<unsigned>(len), buf);
        pos += static_cast<size_t>(len) + 1;  // +1 跳过段尾 '\0'
    }
}

// ── 子项全场景 autopilot ────────────────────────────────────────
//
// 对 10 子项清单依次推过 7 个场景，每步都走真实的
// "改旁路表 content → 文本手术 → POST → 等同步刷新 eTag" 链路。
// PC 端只需轮询云端即可逐场景比对，全程不依赖串口。
namespace {

// 主动触发一轮同步并等它完成（eTag 刷新）。
//
// ★ 关键（2026-09-15 实测）：小米笔记同步【只在待办页可见时】才被调度
//   （network_services.cpp 的 requests.visible_xiaomi_notes 分支）。
//   autopilot 跑的时候设备不在待办页，光 sleep 是等不到同步的 ——
//   必须自己置 kVisibleXiaomiNotesSyncBit 把同步请求发出去。
//   否则 eTag 永远补不回来，后续每个子项写回都会"无写回素材"静默失败。
void wait_sync_round()
{
    // 先清掉历史 kSuccess，避免把上一轮的成功当成这一轮的完成。
    xiaomi_note_sync_status_store(XiaomiNoteSyncStatus::kIdle);
    app_event_group_set_bits(kVisibleXiaomiNotesSyncBit);

    // 等状态离开 idle/syncing
    for (int i = 0; i < 90; i++) {
        const XiaomiNoteSyncStatus st = xiaomi_note_sync_status_load();
        if (st == XiaomiNoteSyncStatus::kSuccess ||
            st == XiaomiNoteSyncStatus::kFailed) {
            // 再给一点时间让旁路表补完
            vTaskDelay(pdMS_TO_TICKS(2000));
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    ESP_LOGW(kTag, "[autopilot] 同步等待超时，继续下一步");
}

// 等写回任务跑完，返回结果。
XiaomiTodoWriteResult wait_write_done()
{
    for (int i = 0; i < 60; i++) {
        const XiaomiTodoWriteResult r = xiaomi_note_todo_write_result();
        if (r == XiaomiTodoWriteResult::kSuccess ||
            r == XiaomiTodoWriteResult::kFailed) {
            return r;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    return XiaomiTodoWriteResult::kFailed;
}

// 从快照读指定 id 的子项完成位图，返回子项数（0=没找到）。
size_t read_subitem_bits(const char *id, bool *out, size_t max_n)
{
    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    if (!snap.entries) return 0;
    for (size_t i = 0; i < snap.count; i++) {
        const XiaomiNoteEntry &e = snap.entries[i];
        if (e.status != 0 || strcmp(e.id, id) != 0) continue;
        const unsigned char *sn =
            reinterpret_cast<const unsigned char *>(e.snippet);
        const size_t n = static_cast<size_t>(sn[0]);
        if (n == 0 || n > max_n) return 0;
        for (size_t k = 0; k < n; k++) {
            out[k] = (sn[1 + n + k] != 0);
        }
        return n;
    }
    return 0;
}

// 打印当前子项状态，形如 "[AP] 场景名 N=10 bits=NNNNNNNNNN isFinish=X"
void log_state(const char *scene, const bool *bits, size_t n, int is_finish)
{
    char buf[40];
    size_t p = 0;
    for (size_t k = 0; k < n && p + 1 < sizeof(buf); k++) {
        buf[p++] = bits[k] ? 'Y' : 'N';
    }
    buf[p] = '\0';
    ESP_LOGI(kTag, "[AP] %s N=%u bits=%s isFinish=%d", scene,
             static_cast<unsigned>(n), buf, is_finish);
}

// 依次勾选/取消 indices 里的子项，每步后刷新 eTag。
// 注意：每个子项写回都要 POST 一次，eTag 用一次即分叉，
// 所以【每写完一个子项必须等一轮同步】才能继续下一个。
void toggle_sequence(const char *id, const int *indices, size_t count,
                     bool *bits, size_t n, const char *scene)
{
    for (size_t s = 0; s < count; s++) {
        const int k = indices[s];
        if (k < 0 || static_cast<size_t>(k) >= n) continue;

        if (!xiaomi_todo_xfer_can_write(id)) {
            ESP_LOGW(kTag, "[AP] %s 子项#%d 跳过：eTag 失效，等同步", scene, k);
            wait_sync_round();
            if (!xiaomi_todo_xfer_can_write(id)) {
                ESP_LOGW(kTag, "[AP] %s 子项#%d 放弃", scene, k);
                continue;
            }
        }

        xiaomi_note_request_todo_write(id, static_cast<size_t>(k), !bits[k]);
        const XiaomiTodoWriteResult r = wait_write_done();
        if (r == XiaomiTodoWriteResult::kSuccess) {
            bits[k] = !bits[k];
        } else {
            ESP_LOGW(kTag, "[AP] %s 子项#%d 写回失败", scene, k);
        }
        // ★ 关键：eTag 用一次即分叉，必须等同步补回才能写下一个。
        wait_sync_round();
        read_subitem_bits(id, bits, n);
    }
}

void run_subitem_autopilot()
{
    ESP_LOGI(kTag, "======== 子项 autopilot 开始 id=%s ========",
             kAutopilotTodoId);

    bool bits[kXiaomiTodoMaxSubItems] = {};
    size_t n = read_subitem_bits(kAutopilotTodoId, bits, kXiaomiTodoMaxSubItems);
    if (n == 0) {
        ESP_LOGW(kTag, "[AP] 快照里找不到该清单，等一轮同步再试");
        wait_sync_round();
        n = read_subitem_bits(kAutopilotTodoId, bits, kXiaomiTodoMaxSubItems);
    }
    if (n == 0) {
        ESP_LOGW(kTag, "[AP] 仍找不到，放弃 autopilot");
        return;
    }
    ESP_LOGI(kTag, "[AP] 清单子项数 = %u（上限 %u）", (unsigned)n,
             (unsigned)kXiaomiTodoMaxSubItems);
    log_state("初始", bits, n, 0);

    // 场景1：勾选前 5 个（半勾）
    { const int ix[] = {0, 1, 2, 3, 4};
      toggle_sequence(kAutopilotTodoId, ix, 5, bits, n, "半勾"); }
    log_state("半勾后", bits, n, 0);

    // 场景2：勾选剩余（全勾）
    if (n > 5) {
        int ix[8];
        size_t c = 0;
        for (size_t k = 5; k < n && c < 8; k++) ix[c++] = (int)k;
        toggle_sequence(kAutopilotTodoId, ix, c, bits, n, "全勾");
    }
    log_state("全勾后", bits, n, 1);

    // 场景3：取消 首/中/尾
    { const int ix[] = {0, (int)(n / 2), (int)(n - 1)};
      toggle_sequence(kAutopilotTodoId, ix, 3, bits, n, "取消三处"); }
    log_state("取消三处后", bits, n, 0);

    // 场景4：恢复首项
    { const int ix[] = {0};
      toggle_sequence(kAutopilotTodoId, ix, 1, bits, n, "恢复首"); }
    log_state("恢复首后", bits, n, 0);

    // 场景5：取消 #1..#n-1（只留首项）
    if (n > 1) {
        int ix[12];
        size_t c = 0;
        for (size_t k = 1; k + 1 < n && c < 12; k++) ix[c++] = (int)k;
        toggle_sequence(kAutopilotTodoId, ix, c, bits, n, "只留首");
    }
    log_state("只留首后", bits, n, 0);

    // 场景6：全部取消
    { const int ix[] = {0};
      toggle_sequence(kAutopilotTodoId, ix, 1, bits, n, "全取消"); }
    log_state("全取消后", bits, n, 0);

    // 场景7：逐条全勾
    { int ix[12];
      size_t c = 0;
      for (size_t k = 0; k < n && c < 12; k++) ix[c++] = (int)k;
      toggle_sequence(kAutopilotTodoId, ix, c, bits, n, "逐条全勾"); }
    log_state("逐条全勾后", bits, n, 1);

    ESP_LOGI(kTag, "======== 子项 autopilot 结束 ========");
}

}  // namespace

void run_selftest()
{
    ESP_LOGI(kTag, "======== 开机自测开始 ========");

    // 等同步完成。
    // ★ 不能只靠 sync_status 轮询：实测同步在 24.7s 才写完快照，
    //   而状态位可能提前/滞后置位。真正的完成判据是【快照可读且非空】。
    //
    // ★★ 但"快照非空"会在 ~11s 就满足 —— 那是 TF 卡【启动缓存】恢复的
    //    113 条，此时【旁路表仍为空】（缓存不含 eTag/entity，故意不落盘）。
    //    要验证写回必须等【真实网络同步】填完旁路表，故增加该判据。
    //
    // ★ double buffer 之后 version 恒为偶数（只由 end_write 递增），
    //   旧判据 (s.version & 1u) == 0 恒真、已无意义 —— 改为比较
    //   count + version 连续两次不变，同样能避开"写一半"的窗口。
    const TickType_t step = pdMS_TO_TICKS(500);
    uint32_t waited = 0;
    size_t last_count = 0;
    uint32_t last_version = 0;
    bool stable_seen = false;
    while (waited < kSyncWaitTimeoutMs) {
        const XiaomiNoteSnapshot s = xiaomi_note_snapshot_read();
        const bool snapshot_ready = s.entries && s.count > 0;
        const bool xfer_ready = xiaomi_todo_xfer_count() > 0;
        const bool unchanged = (s.count == last_count) &&
                               (s.version == last_version);
        if (snapshot_ready && xfer_ready && unchanged) {
            // 连续两次读到同一版本且非空才算落定。
            if (stable_seen) break;
            stable_seen = true;
        } else {
            stable_seen = false;
        }
        last_count = s.count;
        last_version = s.version;
        vTaskDelay(step);
        waited += 500;
    }

    const XiaomiNoteSyncStatus final_st = xiaomi_note_sync_status_load();
    ESP_LOGI(kTag, "同步终态: %d (0=idle 1=syncing 2=success 3=failed 4=nocred) "
                   "等待 %ums",
             static_cast<int>(final_st), static_cast<unsigned>(waited));

    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    if (!snap.entries || snap.count == 0) {
        ESP_LOGE(kTag, "快照为空 (count=%u version=%u)"
                       " —— 同步失败或尚未完成，无法验证解析",
                 static_cast<unsigned>(snap.count),
                 static_cast<unsigned>(snap.version));
        ESP_LOGI(kTag, "======== 开机自测结束（无数据）========");
        return;
    }

    size_t notes = 0, todos = 0, checklists = 0, simple_todos = 0;
    size_t done_todos = 0, subitems_total = 0;
    for (size_t i = 0; i < snap.count; i++) {
        const XiaomiNoteEntry &e = snap.entries[i];
        if (e.status != 0) continue;  // 已删除，UI 不显示
        switch (e.type) {
            case kNoteTypeNote: notes++; break;
            case kNoteTypeTodo: todos++; simple_todos++; break;
            case kNoteTypeTodoChecklist: {
                todos++;
                checklists++;
                const unsigned char *sn =
                    reinterpret_cast<const unsigned char *>(e.snippet);
                const int n = sn[0];
                if (n > 0 && n <= static_cast<int>(kXiaomiTodoMaxSubItems)) {
                    subitems_total += static_cast<size_t>(n);
                }
                break;
            }
            default: break;
        }
        if (e.is_finish != 0) done_todos++;
    }

    ESP_LOGI(kTag, "快照统计: 总 %u 条 | 笔记 %u | 待办 %u（清单 %u + 单条 %u）| "
                   "已完成待办 %u | 清单子项合计 %u",
             static_cast<unsigned>(snap.count), static_cast<unsigned>(notes),
             static_cast<unsigned>(todos), static_cast<unsigned>(checklists),
             static_cast<unsigned>(simple_todos),
             static_cast<unsigned>(done_todos),
             static_cast<unsigned>(subitems_total));

    // 逐条打印待办（含清单子项），这是"待办解析"的核心验证。
    int shown = 0;
    for (size_t i = 0; i < snap.count && shown < 20; i++) {
        const XiaomiNoteEntry &e = snap.entries[i];
        if (e.status != 0) continue;
        if (e.type != kNoteTypeTodo && e.type != kNoteTypeTodoChecklist) continue;

        char subject[80];
        char snip[80];
        safe_copy(subject, sizeof(subject), e.subject[0] ? e.subject : "(无标题)");
        safe_copy(snip, sizeof(snip), e.snippet);

        ESP_LOGI(kTag, "待办 #%d id=%s type=%u finish=%u subject=\"%s\"",
                 shown + 1, e.id, static_cast<unsigned>(e.type),
                 static_cast<unsigned>(e.is_finish), subject);
        if (e.type == kNoteTypeTodoChecklist) {
            dump_checklist(e);
        } else {
            ESP_LOGI(kTag, "  [单条] 摘要=\"%s\"", snip);
        }
        shown++;
    }

    // 打印笔记 id 抽样（验证笔记同步；长笔记内容按需另开详情拉取）
    int note_shown = 0;
    for (size_t i = 0; i < snap.count && note_shown < 5; i++) {
        const XiaomiNoteEntry &e = snap.entries[i];
        if (e.status != 0 || e.type != kNoteTypeNote) continue;
        char subject[80];
        safe_copy(subject, sizeof(subject), e.subject[0] ? e.subject : "(无标题)");
        ESP_LOGI(kTag, "笔记 #%d id=%s subject=\"%s\" modify=%u",
                 note_shown + 1, e.id, subject,
                 static_cast<unsigned>(e.modify_date));
        note_shown++;
    }

    // ── 写回素材（旁路表）验证：阶段B 的核心判据 ──
    // 只读旁路表 + 纯文本手术，不发任何网络请求。
    // 必须验证的是：文本手术后的 JSON 仍能被 cJSON 解析（否则阶段C 会发出坏包）。
    ESP_LOGI(kTag, "-------- 写回素材检查 (todo_xfer) --------");
    ESP_LOGI(kTag, "旁路表条目数: %u", (unsigned)xiaomi_todo_xfer_count());

    int xfer_shown = 0;
    for (size_t i = 0; i < snap.count && xfer_shown < 6; i++) {
        const XiaomiNoteEntry &e = snap.entries[i];
        if (e.status != 0) continue;
        if (e.type != kNoteTypeTodo && e.type != kNoteTypeTodoChecklist) continue;
        xfer_shown++;

        const char *etag = xiaomi_todo_xfer_etag(e.id);
        const bool writable = xiaomi_todo_xfer_can_write(e.id);
        ESP_LOGI(kTag, "素材 #%d id=%s type=%u 可写=%s etag=%s", xfer_shown, e.id,
                 static_cast<unsigned>(e.type), writable ? "是" : "否",
                 etag ? etag : "(无)");

        // 手术验证：entity 的 isFinish 取反，看能否解析回合法 JSON。
        char *buf = static_cast<char *>(
            heap_caps_malloc(8192, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!buf) {
            ESP_LOGW(kTag, "  手术缓冲分配失败");
            break;
        }

        const bool target = (e.is_finish == 0);
        const size_t n =
            xiaomi_todo_xfer_build_entity(e.id, target, buf, 8192);
        if (n == 0) {
            ESP_LOGW(kTag, "  [entity] 手术失败（素材缺失或字段未找到）");
        } else {
            cJSON *chk = cJSON_Parse(buf);
            const cJSON *f = chk ? cJSON_GetObjectItem(chk, "isFinish") : nullptr;
            ESP_LOGI(kTag, "  [entity] len=%u 解析=%s isFinish=%s (期望 %d)",
                     (unsigned)n, chk ? "OK" : "失败!",
                     (f && cJSON_IsNumber(f)) ? "见数值" : "缺字段",
                     target ? 1 : 0);
            if (chk && f && cJSON_IsNumber(f)) {
                ESP_LOGI(kTag, "  [entity] isFinish 实际值 = %d",
                         f->valueint);
            }
            if (chk) cJSON_Delete(chk);
        }

        // 清单：验证子项文本手术（isFinish 是布尔 true/false）。
        if (e.type == kNoteTypeTodoChecklist) {
            const unsigned char *sn =
                reinterpret_cast<const unsigned char *>(e.snippet);
            const int sub_n = sn[0];
            if (sub_n > 0 && sub_n <= static_cast<int>(kXiaomiTodoMaxSubItems)) {
                for (int k = 0; k < sub_n; k++) {
                    const size_t cn =
                        xiaomi_todo_xfer_build_content(e.id, k, true, buf, 8192);
                    if (cn == 0) {
                        ESP_LOGW(kTag, "  [content #%d] 手术失败", k + 1);
                        continue;
                    }
                    cJSON *chk = cJSON_Parse(buf);
                    ESP_LOGI(kTag, "  [content #%d] len=%u 解析=%s", k + 1,
                             (unsigned)cn, chk ? "OK" : "失败!");
                    if (chk) cJSON_Delete(chk);
                }
            }
        }
        heap_caps_free(buf);
    }
    ESP_LOGI(kTag, "-------- 写回素材检查结束 --------");

    // ── 端到端写回验证（阶段C）──
    // 挑一条单条待办做"勾选 → 等待 → 反向改回"，全程走真实云端 POST。
    // ★ 必须在素材检查之后：写回会作废 eTag，先检查素材才有意义。
    // ★ 受 kAutoWriteback 控制：默认关闭（会写废 eTag，污染后续真实勾选）。
    if (kAutoWriteback && xiaomi_note_todo_write_queue_depth() == 0) {
        for (size_t i = 0; i < snap.count; i++) {
            const XiaomiNoteEntry &e = snap.entries[i];
            if (e.status != 0 || e.type != kNoteTypeTodo) continue;
            if (!xiaomi_todo_xfer_can_write(e.id)) continue;

            const bool target = (e.is_finish == 0);
            ESP_LOGI(kTag, "-------- 写回验证: id=%s finish %u -> %d --------",
                     e.id, (unsigned)e.is_finish, target ? 1 : 0);
            xiaomi_note_request_todo_write(e.id, kTodoWriteWhole, target);

            // 等写任务跑完（单条，TLS 一次往返约 2~4s，留 20s 余量）
            for (int w = 0; w < 40; w++) {
                const XiaomiTodoWriteResult r = xiaomi_note_todo_write_result();
                if (r == XiaomiTodoWriteResult::kSuccess ||
                    r == XiaomiTodoWriteResult::kFailed) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(500));
            }
            const XiaomiTodoWriteResult r = xiaomi_note_todo_write_result();
            ESP_LOGI(kTag, "写回结果: %s (失败id=%s)",
                     r == XiaomiTodoWriteResult::kSuccess ? "成功" : "失败",
                     xiaomi_note_todo_write_failed_id());

            // 立即复位该待办（用新 eTag 需要重新同步，故此处只做一次反向请求
            // 验证连续写的可行性；真实 eTag 刷新由下轮同步完成）。
            if (r == XiaomiTodoWriteResult::kSuccess) {
                ESP_LOGI(kTag, "反向请求（验证 eTag 作废逻辑）：预期失败=正常");
                xiaomi_note_request_todo_write(e.id, kTodoWriteWhole,
                                               !target);
                for (int w = 0; w < 40; w++) {
                    const XiaomiTodoWriteResult r2 =
                        xiaomi_note_todo_write_result();
                    if (r2 == XiaomiTodoWriteResult::kSuccess ||
                        r2 == XiaomiTodoWriteResult::kFailed) {
                        break;
                    }
                    vTaskDelay(pdMS_TO_TICKS(500));
                }
                ESP_LOGI(kTag, "反向结果: %d（4=失败 说明 eTag 已正确作废）",
                         static_cast<int>(xiaomi_note_todo_write_result()));
            }
            break;
        }
    }

    // ── 清单子项写回验证（阶段D 的另一半能力）──
    // 一级界面对清单是"进详情"，子项勾选走 build_content 的文本手术路径，
    // 与整条写回的 build_entity 是两套代码，必须单独验证。
    // ★ 子项写回要求该条目【eTag 未失效】——单条用例已把它的 eTag 作废，
    //   所以这里必须挑【另一条】清单待办。
    // ★ 等阶段C 的写请求排空（含 task 创建失败后入队的积压条目）。
    for (int w = 0; w < 80 && xiaomi_note_todo_write_queue_depth() > 0; w++) {
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    if (kAutoWriteback && xiaomi_note_todo_write_queue_depth() == 0) {
        for (size_t i = 0; i < snap.count; i++) {
            const XiaomiNoteEntry &e = snap.entries[i];
            if (e.status != 0 || e.type != kNoteTypeTodoChecklist) continue;
            if (!xiaomi_todo_xfer_can_write(e.id)) continue;

            // 取第 0 个子项的当前完成态，翻转它
            const unsigned char *sn =
                reinterpret_cast<const unsigned char *>(e.snippet);
            const int n = sn[0];
            if (n <= 0) continue;
            const bool cur_done = (sn[1 + n] != 0);

            ESP_LOGI(kTag, "-------- 清单写回验证: id=%s 子项#1 %d -> %d --------",
                     e.id, cur_done ? 1 : 0, cur_done ? 0 : 1);
            xiaomi_note_request_todo_write(e.id, 0, !cur_done);

            for (int w = 0; w < 40; w++) {
                const XiaomiTodoWriteResult r = xiaomi_note_todo_write_result();
                if (r == XiaomiTodoWriteResult::kSuccess ||
                    r == XiaomiTodoWriteResult::kFailed) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(500));
            }
            const XiaomiTodoWriteResult r = xiaomi_note_todo_write_result();
            ESP_LOGI(kTag, "清单写回结果: %s (失败id=%s)",
                     r == XiaomiTodoWriteResult::kSuccess ? "成功" : "失败",
                     xiaomi_note_todo_write_failed_id());
            break;
        }
    }

    // ── 子项全场景 autopilot（阶段F）──
    // 依次把 10 子项清单推过 7 个场景：半勾 → 全勾 → 取消首尾中 → 恢复首
    // → 只留首 → 全取消 → 逐条全勾。每场景结束后等一轮同步，让 eTag 刷新，
    // 并把设备侧实际状态打印出来，供 PC 端轮询云端比对。
    if (kSubItemAutopilot) {
        run_subitem_autopilot();
    }

    // ── 长跑稳定性（阶段E）──
    // 模拟 UI 的"勾选 → 返回提交"批量入队：把同一批意图反复入队，
    // 覆盖 build_entity / build_content / record 组装 / 各层缓冲释放，
    // 并刻意包含【eTag 已失效】的条目（第一轮写回后即失效），
    // 使失败路径的内存释放也被压到。
    //
    // ★ 判据：PSRAM free 降幅 < 5%，内部 SRAM 不持续下降，无 panic。
    // ★ 受 kAutoWriteback 控制：默认关闭（每轮都写废 eTag）。
    if (kAutoWriteback) {
        const size_t psram_before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        const size_t internal_before =
            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);

        // 收集可写条目（最多 8 条，凑够队列深度即可，不必打满 24）
        char ids[8][24];
        size_t id_count = 0;
        for (size_t i = 0; i < snap.count && id_count < 8; i++) {
            const XiaomiNoteEntry &e = snap.entries[i];
            if (e.status != 0) continue;
            if (e.type != kNoteTypeTodo && e.type != kNoteTypeTodoChecklist) {
                continue;
            }
            snprintf(ids[id_count], sizeof(ids[0]), "%s", e.id);
            id_count++;
        }

        constexpr int kRounds = 20;
        int queued_ok = 0;
        for (int round = 0; round < kRounds && id_count > 0; round++) {
            for (size_t i = 0; i < id_count; i++) {
                if (xiaomi_note_todo_write_queue_depth() >= 20) break;
                const bool want = ((round + static_cast<int>(i)) & 1) != 0;
                xiaomi_note_request_todo_write(ids[i], kTodoWriteWhole, want);
                queued_ok++;
            }
            // 等队列排空（含失败快速返回）
            for (int w = 0; w < 60 && xiaomi_note_todo_write_queue_depth() > 0;
                 w++) {
                vTaskDelay(pdMS_TO_TICKS(250));
            }
        }

        const size_t psram_after = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        const size_t internal_after =
            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        const long psram_drop = static_cast<long>(psram_before) -
                                static_cast<long>(psram_after);
        const int psram_pct = psram_before
                                  ? static_cast<int>(psram_drop * 100 /
                                                     static_cast<long>(psram_before))
                                  : 0;
        ESP_LOGI(kTag,
                 "长跑: %d 轮/%d 次入队 | PSRAM %u -> %u (降 %ld, %d%%) | "
                 "内部 largest %u -> %u",
                 kRounds, queued_ok, static_cast<unsigned>(psram_before),
                 static_cast<unsigned>(psram_after), psram_drop, psram_pct,
                 static_cast<unsigned>(internal_before),
                 static_cast<unsigned>(internal_after));
        if (psram_pct >= 5) {
            ESP_LOGW(kTag, "长跑: PSRAM 降幅 %d%% 超过 5%% 阈值，疑似泄漏",
                     psram_pct);
        }
    }

    // 内存水位：确认 24KB 栈的任务没有把内部 SRAM 抽干。
    ESP_LOGI(kTag, "内存: 内部SRAM free=%u largest=%u | PSRAM free=%u largest=%u",
             static_cast<unsigned>(
                 heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(
                 heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(
                 heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
             static_cast<unsigned>(
                 heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));

    ESP_LOGI(kTag, "======== 开机自测结束 ========");
}

// ══════════════════════════════════════════════════════════════════
// 串口命令后门（2026-09-15 新增）
// ══════════════════════════════════════════════════════════════════
//
// 为什么用命令而不是开机自动跑：写回会【作废 eTag】（用一次即分叉），
// 开机自动跑等于把待测数据提前消耗掉，之后再从 UI 勾选必然失败。
// 改为命令驱动后，可以先跑真实 UI 勾选，再按需触发后门用例。
//
// 命令表（单字符 + 回车）：
//   t        列出待办的旁路表状态（id / eTag / 可写 / isFinish）
//   w<n>     对第 n 条（1 起）待办走真实写回，取反 isFinish
//   c<n> <k> 对第 n 条清单的第 k 个子项（0 起）走真实写回，取反
//   s        打印当前写回结果 / 队列深度 / 内存水位
//   h        帮助
constexpr uart_port_t kCmdUart = UART_NUM_0;

void print_help()
{
    ESP_LOGI(kTag, "命令: t=列表 w<n>=写回第n条 c<n> <k>=写清单子项 s=状态 h=帮助");
}

// 前向声明：写命令在 eTag 暂缺时需要触发同步等待
void cmd_sync_refresh();

void cmd_list_todos()
{
    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    if (!snap.entries || snap.count == 0) {
        ESP_LOGW(kTag, "[list] 快照为空");
        return;
    }
    int shown = 0;
    for (size_t i = 0; i < snap.count; i++) {
        const XiaomiNoteEntry &e = snap.entries[i];
        if (e.status != 0) continue;
        if (e.type != kNoteTypeTodo && e.type != kNoteTypeTodoChecklist) {
            continue;
        }
        shown++;
        char title[48];
        safe_copy(title, sizeof(title), e.subject);
        ESP_LOGI(kTag, "[list] #%d id=%s type=%d finish=%d 可写=%s \"%s\"", shown,
                 e.id, static_cast<int>(e.type),
                 static_cast<int>(e.is_finish),
                 xiaomi_todo_xfer_can_write(e.id) ? "是" : "否", title);
    }
    ESP_LOGI(kTag, "[list] 共 %d 条待办", shown);
}

// 取第 n 条（1 起）待办的 entry 指针，找不到返回 nullptr。
const XiaomiNoteEntry *nth_todo(int n)
{
    static XiaomiNoteEntry s_pick;   // 快照是拷贝语义，静态存一份供返回
    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    if (!snap.entries || n < 1) return nullptr;
    int seen = 0;
    for (size_t i = 0; i < snap.count; i++) {
        const XiaomiNoteEntry &e = snap.entries[i];
        if (e.status != 0) continue;
        if (e.type != kNoteTypeTodo && e.type != kNoteTypeTodoChecklist) {
            continue;
        }
        if (++seen == n) {
            s_pick = e;
            return &s_pick;
        }
    }
    return nullptr;
}

void cmd_write_todo(int n)
{
    const XiaomiNoteEntry *e = nth_todo(n);
    if (!e) {
        ESP_LOGW(kTag, "[w] 没有第 %d 条待办", n);
        return;
    }
    if (!xiaomi_todo_xfer_can_write(e->id)) {
        ESP_LOGW(kTag, "[w] id=%s eTag 暂缺，触发同步等待补回", e->id);
        cmd_sync_refresh();
        if (!xiaomi_todo_xfer_can_write(e->id)) {
            ESP_LOGW(kTag, "[w] id=%s 同步后仍无可写素材，放弃", e->id);
            return;
        }
    }
    const bool target = (e->is_finish == 0);
    ESP_LOGI(kTag, "[w] id=%s isFinish %d -> %d", e->id,
             static_cast<int>(e->is_finish), target ? 1 : 0);
    xiaomi_note_request_todo_write(e->id, kTodoWriteWhole, target);

    for (int w = 0; w < 60; w++) {
        const XiaomiTodoWriteResult r = xiaomi_note_todo_write_result();
        if (r == XiaomiTodoWriteResult::kSuccess ||
            r == XiaomiTodoWriteResult::kFailed) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    const XiaomiTodoWriteResult r = xiaomi_note_todo_write_result();
    ESP_LOGI(kTag, "[w] 结果: %s (failed_id=%s)",
             r == XiaomiTodoWriteResult::kSuccess ? "成功" : "失败",
             xiaomi_note_todo_write_failed_id());
}

void cmd_write_checklist(int n, int k)
{
    const XiaomiNoteEntry *e = nth_todo(n);
    if (!e) {
        ESP_LOGW(kTag, "[c] 没有第 %d 条待办", n);
        return;
    }
    if (e->type != kNoteTypeTodoChecklist) {
        ESP_LOGW(kTag, "[c] id=%s 不是清单(type=%d)", e->id,
                 static_cast<int>(e->type));
        return;
    }
    if (!xiaomi_todo_xfer_can_write(e->id)) {
        ESP_LOGW(kTag, "[c] id=%s eTag 暂缺，触发同步等待补回", e->id);
        cmd_sync_refresh();
        if (!xiaomi_todo_xfer_can_write(e->id)) {
            ESP_LOGW(kTag, "[c] id=%s 同步后仍无可写素材，放弃", e->id);
            return;
        }
    }
    const unsigned char *sn = reinterpret_cast<const unsigned char *>(e->snippet);
    const int cnt = sn[0];
    if (k < 0 || k >= cnt) {
        ESP_LOGW(kTag, "[c] 子项下标 %d 越界（共 %d 个）", k, cnt);
        return;
    }
    const bool cur = (sn[1 + cnt + k] != 0);
    ESP_LOGI(kTag, "[c] id=%s 子项#%d %d -> %d", e->id, k, cur ? 1 : 0,
             cur ? 0 : 1);
    xiaomi_note_request_todo_write(e->id, static_cast<size_t>(k), !cur);

    for (int w = 0; w < 60; w++) {
        const XiaomiTodoWriteResult r = xiaomi_note_todo_write_result();
        if (r == XiaomiTodoWriteResult::kSuccess ||
            r == XiaomiTodoWriteResult::kFailed) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    const XiaomiTodoWriteResult r = xiaomi_note_todo_write_result();
    ESP_LOGI(kTag, "[c] 结果: %s (failed_id=%s)",
             r == XiaomiTodoWriteResult::kSuccess ? "成功" : "失败",
             xiaomi_note_todo_write_failed_id());
}

// ══════════════════════════════════════════════════════════════════
// d <n>：按快照下标直接触发"拉取笔记正文"（复现二级界面路径）
// ══════════════════════════════════════════════════════════════════
//
// 为什么需要（2026-09-16）：原先 content_fetch_task 内读 NVS，一旦该任务
// 降级到 PSRAM 栈就必崩（cache_utils.c:127）。但那条路径【只能靠手指按 OK
// 进二级界面】触发，UDP 后门无法驱动 → 无法自测。本命令直接调
// xiaomi_note_request_content()，走完全相同的调用链（含栈降级判定），
// 使"点开二级界面重启"这一场景可被自动化复现与验证。
void cmd_fetch_content(int index)
{
    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    if (!snap.entries || snap.count == 0) {
        ESP_LOGW(kTag, "[d] 快照为空，无法拉取");
        return;
    }
    if (index < 0 || static_cast<size_t>(index) >= snap.count) {
        ESP_LOGW(kTag, "[d] 下标 %d 越界（快照 %u 条）",
                 index, (unsigned)snap.count);
        return;
    }
    const XiaomiNoteEntry &entry = snap.entries[index];
    ESP_LOGI(kTag, "[d] 触发正文拉取 idx=%d id=%s subject=\"%.40s\"",
             index, entry.id, entry.subject);
    xiaomi_note_request_content(entry.id);
}

void cmd_status()
{
    ESP_LOGI(kTag,
             "[s] write_result=%d queue_depth=%u xfer_slots=%u | "
             "内部 free=%u largest=%u | PSRAM free=%u",
             static_cast<int>(xiaomi_note_todo_write_result()),
             static_cast<unsigned>(xiaomi_note_todo_write_queue_depth()),
             static_cast<unsigned>(xiaomi_todo_xfer_count()),
             static_cast<unsigned>(
                 heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(
                 heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(
                 heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
}

// 读取待办页内部状态并打日志（诊断用）。
void log_todo_state(const char *phase)
{
    int sel = -1, cards = -1, scroll = -1;
    bool detail = false;
    xiaomi_todo_debug_state(&sel, &cards, &scroll, &detail);
    ESP_LOGI(kTag, "[%s] sel=%d cards=%d scroll=%d detail=%d",
             phase, sel, cards, scroll, detail ? 1 : 0);
}

// 版本记账快照 —— 判断"列表该重建却没重建"是守卫挡的还是数据不对。
void cmd_version()
{
    uint32_t last_v = 0, snap_v = 0;
    int pending = 0;
    xiaomi_todo_debug_version(&last_v, &snap_v, &pending);
    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    // 数一遍快照里待办/笔记的分布，与 rebuild 的埋点对照
    int n_todo = 0, n_check = 0, n_note = 0, n_other = 0;
    int st_nonzero = 0;
    for (size_t i = 0; i < snap.count; i++) {
        const XiaomiNoteEntry &e = snap.entries[i];
        if (e.status != 0) st_nonzero++;
        switch (e.type) {
        case kNoteTypeNote: n_note++; break;
        case kNoteTypeTodo: n_todo++; break;
        case kNoteTypeTodoChecklist: n_check++; break;
        default: n_other++; break;
        }
    }
    ESP_LOGI(kTag,
             "[v] last_rebuilt_v=%u snap_v=%u pending=%d | "
             "count=%u note=%d todo=%d check=%d other=%d status!=0=%d",
             static_cast<unsigned>(last_v), static_cast<unsigned>(snap_v),
             pending, static_cast<unsigned>(snap.count),
             n_note, n_todo, n_check, n_other, st_nonzero);
}

// ★ 模拟遥控器上下键。
//
// 关键：必须【注入 work_page_selection_request】而不是直接调
// move_todo_selection —— 真实遥控器走的就是 store → UI 任务 consume
// 这条路。直接调函数会把"请求被覆盖/丢失"这一整层跳过去，测不到真问题。
// dir: 1=下, 2=上（与 airkan_remote.cpp:334 的编码一致）。
void cmd_move(int dir)
{
    if (active_work_page_load() != kWorkPageTodo) {
        ESP_LOGW(kTag, "[m] 当前不在待办页（page=%d），先切页再测",
                 active_work_page_load());
    }
    log_todo_state("m-before");
    work_page_selection_request_store(dir == 2 ? 2 : 1);
    notify_ui_task();
    // 给 UI 任务时间消费 + 重绘（反射屏单帧约百毫秒级）。
    vTaskDelay(pdMS_TO_TICKS(600));
    log_todo_state("m-after");
}

// ★ 模拟 OK 键（-1 = confirm）。同样走 selection_request 通道。
void cmd_ok()
{
    log_todo_state("o-before");
    work_page_selection_request_store(-1);
    notify_ui_task();
    vTaskDelay(pdMS_TO_TICKS(600));
    log_todo_state("o-after");
}

// ★ 直接切到指定工作页（n = work page id，见 work_page_ids.h）。
// 为什么需要：选中/勾选类后门只在待办页（10）有意义，
// 而串口命令无法触发设备按键 —— 必须能从远端把页面切过去。
void cmd_page(int page)
{
    if (!is_valid_work_page_id(page)) {
        ESP_LOGW(kTag, "[p] 非法页号 %d（0~%d）", page, kWorkPageCount - 1);
        return;
    }
    active_work_page_store(page);
    notify_ui_task();
    vTaskDelay(pdMS_TO_TICKS(1200));   // 等页面构建 + 全刷
    ESP_LOGI(kTag, "[p] page -> %d", page);
    log_todo_state("p-after");
}

// ★ 写回之后补一轮同步（eTag 刷新）。
//
// 为什么必须有：小米笔记同步【只在待办页可见时】才被调度（见
// network_services.cpp 的 requests.visible_xiaomi_notes 分支）。串口命令
// 触发写回时设备多半不在待办页，eTag 永远补不回来 → 下一次勾选写回
// 必然"无写回素材"静默失败。故命令侧自己置同步位把 eTag 拉回来。
void cmd_sync_refresh()
{
    xiaomi_note_sync_status_store(XiaomiNoteSyncStatus::kIdle);
    app_event_group_set_bits(kVisibleXiaomiNotesSyncBit);
    for (int i = 0; i < 60; i++) {
        const XiaomiNoteSyncStatus st = xiaomi_note_sync_status_load();
        if (st == XiaomiNoteSyncStatus::kSuccess ||
            st == XiaomiNoteSyncStatus::kFailed) {
            vTaskDelay(pdMS_TO_TICKS(1500));   // 等旁路表补完
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    ESP_LOGW(kTag, "[sync] 同步等待超时");
}

// ── esp_console 命令回调（签名固定 int(int, char**)）──────────────
int cc_list(int argc, char **argv)
{
    (void)argc; (void)argv;
    cmd_list_todos();
    return 0;
}

int cc_write(int argc, char **argv)
{
    int n = 1;
    if (argc >= 2) n = atoi(argv[1]);
    cmd_write_todo(n > 0 ? n : 1);
    cmd_sync_refresh();   // 写完补 eTag，否则后续勾选全废
    return 0;
}

int cc_checklist(int argc, char **argv)
{
    int n = 1, k = 0;
    if (argc >= 2) n = atoi(argv[1]);
    if (argc >= 3) k = atoi(argv[2]);
    cmd_write_checklist(n > 0 ? n : 1, k >= 0 ? k : 0);
    cmd_sync_refresh();   // 同上
    return 0;
}

int cc_status(int argc, char **argv)
{
    (void)argc; (void)argv;
    cmd_status();
    return 0;
}

// REPL 任务：跑 esp_console 自带的 linenoise 循环。
// 由 ESP-IDF 自己驱动 UART，不再与控制台抢硬件。
void cmd_task(void *param)
{
    (void)param;
    ESP_LOGI(kTag, "\u4e32\u53e3\u547d\u4ee4\u540e\u95e8\u5c31\u7eea\uff1at / w <n> / c <n> <k> / s");

    char line[64];
    for (;;) {
        // \u2605 \u7528 stdin \u8bfb\uff0c\u4e0d\u78b0 UART \u9a71\u52a8\u3002
        //   \u5386\u53f2\u4e24\u4e2a\u5751\uff1a
        //   1) uart_read_bytes(UART_NUM_0) \u76f4\u63a5\u62a2\u9a71\u52a8
        //      \u2192 \u6bcf\u79d2 200 \u884c `uart driver error`\u3001\u8f93\u5165\u6536\u4e0d\u5230\u3002
        //   2) esp_console REPL \u91cc\u590d uart_driver_install
        //      \u2192 \u4e0e IDF console \u51b2\u7a81\uff0c\u4e3b\u673a write \u8d85\u65f6\u3002
        //   stdin \u7531 IDF console \u7edf\u4e00\u9a71\u52a8\uff0c\u662f\u552f\u4e00\u4e0d\u62a2\u786c\u4ef6\u7684\u901a\u9053\u3002
        if (!fgets(line, sizeof(line), stdin)) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\r' || line[n - 1] == '\n')) line[--n] = '\0';
        if (n == 0) continue;

        // 解析："t" / "s" / "w n" / "c n k" / "d n"
        char cmd[8] = {};
        int a = 1, b = 0;
        sscanf(line, "%7s %d %d", cmd, &a, &b);
        switch (cmd[0]) {
        case 't': cmd_list_todos(); break;
        case 'w': cmd_write_todo(a > 0 ? a : 1); break;
        case 'c': cmd_write_checklist(a > 0 ? a : 1, b >= 0 ? b : 0); break;
        case 'd': cmd_fetch_content(a >= 0 ? a : 0); break;
        case 'm': cmd_move(a == 2 ? 2 : 1); break;
        case 'o': cmd_ok(); break;
        case 'p': cmd_page(a); break;
        case 's': cmd_status(); break;
        case 'v': cmd_version(); break;
        default:
            ESP_LOGW(kTag, "\u672a\u77e5\u547d\u4ee4 '%s'\uff08\u53ef\u7528: t / w <n> / c <n> <k> / d <n> / m <1|2> / o / p <n> / s / v\uff09", cmd);
            break;
        }
    }
}

// ══════════════════════════════════════════════════════════════════
// WiFi UDP 调试通道（2026-09-16 新增）
// ══════════════════════════════════════════════════════════════════
//
// 为什么不用串口：ESP32-S3 原生 USB Serial/JTAG（VID:PID=303A:1001）在
// 主机侧【写】时好时坏 —— 设备一忙（同步/mDNS/miplay）就停止接受 IN 数据，
// 表现为 SerialTimeoutException: Write timeout。三种固件改法
// （自建 uart_read_bytes / esp_console REPL / stdin）都只在刚硬复位后能写一次。
// 串口【读】是稳定的，写不可靠 —— 故控制通道改走 UDP。
constexpr int kCmdUdpPort = 3333;

int s_udp_sock = -1;
struct sockaddr_in s_udp_peer = {};
bool s_udp_peer_valid = false;
char s_udp_cmd[64] = {};
bool s_udp_in_hook = false;   // 防止日志钩子递归
int (*s_orig_vprintf)(const char *, va_list) = nullptr;

// 日志钩子：串口照常打印，同时 UDP 转发一份给已握手的 PC。
int udp_log_hook(const char *fmt, va_list ap)
{
    if (!s_udp_peer_valid || s_udp_sock < 0 || s_udp_in_hook) {
        return s_orig_vprintf ? s_orig_vprintf(fmt, ap) : 0;
    }
    s_udp_in_hook = true;
    char line[256];
    // ★ va_list 只能消费一次 —— 必须先 va_copy 给 vsnprintf，
    //   再把原始 ap 交给串口 vprintf，否则串口输出会变成垃圾。
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(line, sizeof(line), fmt, ap2);
    va_end(ap2);
    if (s_orig_vprintf) s_orig_vprintf(fmt, ap);
    if (n > 0 && s_udp_sock >= 0) {
        if (n >= static_cast<int>(sizeof(line))) n = sizeof(line) - 1;
        sendto(s_udp_sock, line, n, 0,
               reinterpret_cast<struct sockaddr *>(&s_udp_peer),
               sizeof(s_udp_peer));
    }
    s_udp_in_hook = false;
    return n;
}

void udp_exec_task(void *param)
{
    (void)param;
    char cmd[8] = {};
    int a = 1, b = 0;
    sscanf(s_udp_cmd, "%7s %d %d", cmd, &a, &b);
    ESP_LOGI(kTag, "[udp] cmd=%s a=%d b=%d", cmd, a, b);
    switch (cmd[0]) {
    case 't': cmd_list_todos(); break;
    case 'c':
        cmd_write_checklist(a > 0 ? a : 1, b >= 0 ? b : 0);
        // ★ 写完补一轮同步刷新 eTag —— 与 esp_console 路径 (cc_checklist) 对齐。
        //   漏掉这步会导致：首次写成功消耗 eTag → 旁路表不补 → 后续写全部
        //   "无写回素材"失败（实测 xfer_slots 掉到 0 且永不恢复）。
        cmd_sync_refresh();
        break;
    case 'w':
        cmd_write_todo(a > 0 ? a : 1);
        cmd_sync_refresh();   // 同上：写完必须补 eTag
        break;
    case 'd': cmd_fetch_content(a >= 0 ? a : 0); break;
    case 'm': cmd_move(a == 2 ? 2 : 1); break;
    case 'o': cmd_ok(); break;
    case 'p': cmd_page(a); break;
    case 'r': cmd_sync_refresh(); break;  // 触发同步并等待完成
    case 's': cmd_status(); break;
    case 'x': xiaomi_note_selftest_request(); break;  // 按需跑开机自测（16KB）
    case 'k': xiaozhi_voice_debug_trigger_wake(); break;  // 调试：模拟唤醒词命中
    case 'y':  // 调试：注入 TTS result 帧，端到端验证 MP3 下载→解码→播放
        xiaoling_tts_inject_test_url("https://samplelib.com/mp3/sample-3s.mp3");
        break;
    case 'A':  // 调试：切换节能自动返回（卡死复现时关闭，让设备停在 AI 页）
    {
        const bool next = !xiaozhi_auto_return_enabled_load();
        (void)set_xiaozhi_auto_return_setting(next);
        ESP_LOGI(kTag, "[A] xiaozhi auto-return -> %d", next ? 1 : 0);
        break;
    }
    case 'v': cmd_version(); break;
    case 'u': {
        // 读出 UI stats 标签实际文本 + 实时统计（验证"7/116"类显示 bug）
        char buf[96] = {};
        xiaomi_todo_stats_text(buf, sizeof(buf));
        ESP_LOGI(kTag, "[u] stats_label=\"%s\"", buf);
        break;
    }
    case 'g': {
        // ★ 待办页列表入口计数探针（只读）：定位"首次进待办不显示列表"。
        //   b=build(early=早退) l=show_todo_list(ver/sync=被守卫挡) rb=已重建
        //   ns=新快照回调 up=update(noScr=因s_screen空早退)
        //   scr=s_screen非空 cards=卡片数 st=s_last_status
        int bc = 0, be = 0, lc = 0, lv = 0, ls = 0, rb = 0;
        int ns = 0, uc = 0, un = 0, scr = 0, cc = 0, st = -1;
        xiaomi_todo_list_diag(&bc, &be, &lc, &lv, &ls, &rb,
                              &ns, &uc, &un, &scr, &cc, &st);
        ESP_LOGI(kTag,
                 "[g] build=%d(early=%d) list=%d(ver=%d sync=%d) rebuilt=%d "
                 "ns=%d upd=%d(noScr=%d) scr=%d cards=%d st=%d",
                 bc, be, lc, lv, ls, rb, ns, uc, un, scr, cc, st);
        break;
    }
    default:
        ESP_LOGW(kTag, "[udp] unknown cmd '%s'", cmd);
        break;
    }
    ESP_LOGI(kTag, "[udp] done");
    vTaskDelete(NULL);
}

void udp_cmd_task(void *param)
{
    (void)param;
    s_udp_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s_udp_sock < 0) {
        ESP_LOGE(kTag, "udp socket fail");
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kCmdUdpPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s_udp_sock, reinterpret_cast<struct sockaddr *>(&addr),
             sizeof(addr)) < 0) {
        ESP_LOGE(kTag, "udp bind fail");
        close(s_udp_sock);
        s_udp_sock = -1;
        vTaskDelete(NULL);
        return;
    }
    // 装日志钩子：之后所有 ESP_LOG 同时发一份给 PC
    s_orig_vprintf = esp_log_set_vprintf(udp_log_hook);

    ESP_LOGI(kTag, "UDP 命令通道就绪 port=%d（先发空包握手，再发 t / c <n> <k> / s）",
             kCmdUdpPort);

    char buf[64];
    for (;;) {
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        int n = recvfrom(s_udp_sock, buf, sizeof(buf) - 1, 0,
                         reinterpret_cast<struct sockaddr *>(&src), &slen);
        if (n <= 0) continue;
        buf[n] = '\0';
        while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n' ||
                         buf[n - 1] == ' ')) {
            buf[--n] = '\0';
        }
        s_udp_peer = src;
        s_udp_peer_valid = true;
        if (n == 0) {   // 空包 = 纯握手
            ESP_LOGI(kTag, "[udp] peer registered");
            continue;
        }
        snprintf(s_udp_cmd, sizeof(s_udp_cmd), "%s", buf);
        // ★ 执行体独立任务：内部 RAM 栈（链路会读 NVS，PSRAM 栈碰 flash 崩）
        xTaskCreatePinnedToCore(udp_exec_task, "udp_exec", 12288, nullptr,
                                5, nullptr, 0);
    }
}

void selftest_task(void *param)
{
    (void)param;
    run_selftest();
    // 内部 RAM 栈 → 普通 vTaskDelete 即可（无 WithCaps 需求）。
    vTaskDelete(NULL);
}

bool s_started = false;
}  // namespace

// ★ 开机【不】常驻自测任务(16KB)：它与 writer(12KB) 互斥 —— 两者需求相加
//   超出此刻可用的内部连续块，谁后创建谁失败（实测失败方报 largest=7680）。
//   writer 是待办写回关键路径，自测是纯只读诊断（等同步 → 打印快照统计），
//   故自测改为【按需】：由 UDP 命令 'x' 触发，跑完自行 vTaskDelete 归还栈。
//   这样开机省下 16KB 连续块，需要诊断时再要 —— 那时已无竞争。
bool xiaomi_note_selftest_request()
{
    // 绑 Core 0（网络核）与同步任务同核，便于观察时序；
    // 栈走内部 RAM —— 本任务会经 xiaomi_note_load_* 读 NVS。
    const BaseType_t ret = xTaskCreatePinnedToCore(
        selftest_task, "note_selftest", kStackBytes, nullptr,
        3 /*低于同步任务的 4，让同步优先*/, nullptr, 0);
    if (ret != pdPASS) {
        ESP_LOGE(kTag, "自测任务创建失败 ret=%d（需 %u 连续内部 RAM）",
                 static_cast<int>(ret), (unsigned)kStackBytes);
        return false;
    }
    ESP_LOGI(kTag, "自测任务已启动（等同步完成后打印快照）");
    return true;
}

void xiaomi_note_selftest_start()
{
    if (s_started) return;
    s_started = true;

    // ★ 开机预热 writer 任务：此时内部 RAM 最充裕，能拿到 12288 连续块。
    //   运行期碎片化后（largest 掉到 11776）就再也创建不了，写回全废。
    //   ⚠ 必须排在自测任务【前面】：实测两者需求相加(16KB+12KB)超出此刻
    //     可用的内部连续块，谁先谁成功、谁后就失败（后者报 largest=7680）。
    //     writer 是待办写回的关键路径，优先级高于纯诊断的自测任务。
    xiaomi_note_todo_writer_prestart();

    // ★ 串口命令任务用 esp_console 实现，默认【开启】。
    //
    // 历史坑（2026-09-15）：原实现用 uart_read_bytes 直接读 UART_NUM_0，
    // 与 ESP-IDF 控制台驱动抢同一路硬件 → 每秒刷屏 200 行
    // `uart_read_bytes(1670): uart driver error`，日志被冲掉、命令收不到，
    // 还会触发 task_wdt。改用 esp_console 后由 IDF 自己驱动 UART，
    // 不抢硬件、无噪音，命令可靠。
    // ★ 2026-09-17 关闭：本任务已被 udp_cmd_task(4096) + udp_exec_task(12288，
    //   按需创建) 完全取代，且开启时固定占 12KB 内部 RAM 连续块。
    //   实测开机时序：todo_writer(12288) 先成功 → 本任务(12288)紧接着失败
    //   ret=-1（剩余 largest 不足以再切一个 12KB），纯属白占。
    //   需要串口命令时把这里改回 true 即可，但会挤掉 note_selftest。
    constexpr bool kEnableCmdUart = false;
    if (kEnableCmdUart) {
        // ★ 栈要给足：命令回调会走 cJSON 解析 + TLS 写回 + 同步等待，
        //   4096 必爆。且必须内部 RAM（链路会读 NVS，PSRAM 栈碰 flash 崩）。
        const BaseType_t cret = xTaskCreatePinnedToCore(
            cmd_task, "note_cmd", 12288, nullptr, 2, nullptr, 0);
        if (cret != pdPASS) {
            ESP_LOGE(kTag, "命令任务创建失败 ret=%d", static_cast<int>(cret));
        }
    }

    // ★ WiFi UDP 调试通道：串口写不可靠时的主控制通道。
    const BaseType_t uret = xTaskCreatePinnedToCore(
        udp_cmd_task, "udp_cmd", 4096, nullptr, 2, nullptr, 0);
    if (uret != pdPASS) {
        ESP_LOGE(kTag, "UDP 命令任务创建失败 ret=%d", static_cast<int>(uret));
    }
}
