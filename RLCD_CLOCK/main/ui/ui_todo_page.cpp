// 待办事项页面 — 从 noteapi 同步待办列表，墨水屏显示。
#include "ui_todo_page.h"
#include "ui_work_pages.h"
#include "ui_work_status.h"
#include "ui_widgets.h"
#include "ui_battery.h"
#include "ui_fonts.h"
#include "ui_page_state.h"
#include "ui_work_page_layout.h"
#include "work_page_ids.h"
#include "xiaomi_note_state.h"
#include "xiaomi_note_client.h"
#include "xiaomi_todo_xfer.h"
#include "app_event_group.h"
#include "ui_task_notify.h"

#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <lvgl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

namespace {
constexpr char kTag[] = "ui_todo";

// 布局常量（400x300 反射式 LCD）
constexpr int kTitleX = 16;
constexpr int kTitleY = 62;
constexpr int kScrollX = 12;
constexpr int kScrollY = 82;
constexpr int kScrollW = 376;
constexpr int kScrollH = 210;
constexpr int kCardPadX = 8;
constexpr int kCardPadY = 8;
constexpr int kCardBorderW = 1;
constexpr int kCardRadius = 4;
constexpr int kIndexW = 22;
// zh_font_16 实测行高 17px；文本框高度按行高算，文字才不会偏上/偏下。
constexpr int kTextLineH = 17;
constexpr int kSubjectH = kTextLineH;
constexpr int kSnippetH = kTextLineH;
// 标题行右侧信息区各列宽度。zh_font_16 下 "MM-DD HH:MM" 实测约 76px，
// 原先按 56px 做右对齐偏移，导致日期/提醒时刻/时钟图标三者互相压字。
constexpr int kDateW = 120;        // 日期 "MM-DD HH:MM"（zh_font_16 下约 104px，留余量防换行）
constexpr int kRemindTimeW = 52;   // 提醒时刻 "HH:MM"（zh_font_16 实测约 48px，40px 会折成两行）
constexpr int kClockIconSize = 12;
constexpr int kRightGap = 4;
constexpr int kCardGap = 4;
// 卡片略窄于滚动容器，两侧各留 4px 呼吸；x 取对称偏移保证水平居中。
constexpr int kCardW = kScrollW - 8;
constexpr int kCardX = (kScrollW - kCardW) / 2;
constexpr int kCardH = kCardPadY + kSubjectH + 3 + kSnippetH + kCardPadY;
constexpr int kSimpleCardH = kCardPadY + kSubjectH + kCardPadY;  // 单条待办：单行
constexpr int kCheckW = 18;        // 复选框占位宽
constexpr int kCheckBoxSize = 12;  // 复选框方框边长
constexpr int kSubItemH = kTextLineH;  // 清单子项行高，与字体行高一致

// 待办显示标题：实体通常没有 subject（标题存在 plainText/content 里），
// 单条待办直接用摘要当标题，与手机端一致 —— 不显示空洞的"(无标题)"。
void todo_display_title(const XiaomiNoteEntry *entry, char *out, size_t out_size)
{
    if (!entry || !out || out_size == 0) return;
    out[0] = '\0';

    if (entry->subject[0]) {
        strncpy(out, entry->subject, out_size - 1);
    } else if (entry->type != kNoteTypeTodoChecklist && entry->snippet[0]) {
        // 单条待办：摘要即标题（换行转空格）
        size_t di = 0;
        for (const char *p = entry->snippet; *p && di < out_size - 1; p++) {
            out[di++] = (*p == '\n' || *p == '\r') ? ' ' : *p;
        }
        out[di] = '\0';
        return;
    } else {
        strncpy(out, "(无标题)", out_size - 1);
    }
    out[out_size - 1] = '\0';
}

// 卡片高度：单条待办单行显示（摘要即标题），清单按子项数动态计算。
int todo_card_height(const XiaomiNoteEntry *entry)
{
    if (!entry) return kCardH;
    if (entry->type != kNoteTypeTodoChecklist) {
        return kSimpleCardH;
    }
    const unsigned char *sn =
        reinterpret_cast<const unsigned char *>(entry->snippet);
    int n = sn[0];
    if (n <= 0) return kCardH;
    if (n > static_cast<int>(kXiaomiTodoMaxSubItems)) n = kXiaomiTodoMaxSubItems;
    return kCardPadY + kSubjectH + 3 + (n * kSubItemH) + kCardPadY;
}

lv_obj_t *s_screen = nullptr;
lv_obj_t *s_title_label = nullptr;
lv_obj_t *s_stats_label = nullptr;
lv_obj_t *s_empty_label = nullptr;
lv_obj_t *s_scroll = nullptr;

// 选中项状态
// ★ 语义：屏幕上的【格位】，不是某条数据的锚点。
//   重建时一律保留本下标、绝不按 id 找回（理由见 rebuild_todo_list 内的
//   "光标策略"注释块）。唯一的写入口是 move_todo_selection / 页面销毁复位。
int s_selected_index = 0;

// ★ 按 kXiaomiNoteMaxEntries(=500) 开的表一律放 PSRAM，不占内部 SRAM。
//   s_visible_indices 只被 UI 任务读写（UI 任务不写 flash，PSRAM 不会被 cache 关闭），
//   与 network_services.cpp 里笔记快照的分配方式保持一致。
constexpr size_t kMaxCards = kXiaomiNoteMaxEntries;
int *s_visible_indices = nullptr;      // [kMaxCards]，PSRAM
bool s_detail_open = false;
// ★ 子项勾选后置位：主列表需要在关闭详情时重排一次（已完成项沉底）。
//   不在勾选当下重建 —— 连续勾多个子项会反复全量重建（反射屏每次 ~1s），
//   而详情浮层正盖着主列表，用户此时看不到列表，延迟到关闭时重建即可。
bool s_detail_dirty_needs_rebuild = false;
lv_obj_t *s_detail_overlay = nullptr;
lv_obj_t *s_detail_subject = nullptr;
lv_obj_t *s_detail_snippet = nullptr;
lv_obj_t *s_detail_date = nullptr;
lv_obj_t *s_detail_hint = nullptr;
XiaomiNoteEntry s_detail_entry = {};

// 二级界面：清单子项光标。详情打开时上下键移动此光标，
// OK 键切换选中子项的完成态（与一级界面同构）。
constexpr int kDetailRows = static_cast<int>(kXiaomiTodoMaxSubItems);

// 复选框绘制（定义在同一匿名 namespace 的稍后位置，此处前置声明，
// 因为 build_detail_rows() 需要先于其定义调用它）。
void draw_checkbox(lv_obj_t *parent, int x, int y, bool done,
                   lv_obj_t **out_box, lv_obj_t **out_tick_a,
                   lv_obj_t **out_tick_b);

// 卡片样式刷新（同样定义在稍后位置）。
void apply_card_style_at(int i);
void apply_card_styles();
void apply_card_styles_for(int prev_index, int cur_index);

// 整页重建（定义在稍后位置）。close_todo_detail() 需要在关闭详情时
// 重排主列表（详情里改过子项完成态），故此处前置声明。
void rebuild_todo_list();

struct TodoSubRow {
    lv_obj_t *bar;         // 行背景条（选中时反白），必须最先创建
    lv_obj_t *check;       // 复选框方框（勾线为其兄弟对象，不在此记录）
    lv_obj_t *tick_a;      // 勾的短笔画
    lv_obj_t *tick_b;      // 勾的长笔画
    lv_obj_t *label;       // 子项文本
    char text[kXiaomiTodoSubItemMaxLen * 3 + 8];  // 原始文本副本（UTF-8 最多 3 字节/字）
    bool done;
    bool ok;               // 该行是否有效（未超出子项数）
};
TodoSubRow s_detail_rows[kDetailRows] = {};
lv_obj_t *s_detail_scroll = nullptr;   // 子项滚动容器
int s_detail_sel = 0;                  // 详情内光标
int s_detail_row_count = 0;            // 实际子项数
int s_detail_last_scroll = 0;          // 详情滚动偏移，供增量定位
bool s_detail_is_checklist = false;    // 单条待办无子项，OK 直接关闭

// 卡片句柄表：只存 card 指针与高度，放 PSRAM。
// ★ 不逐个子对象缓存指针 —— 那会让每张卡多出十几个字段，
//   ×500 后即使放 PSRAM 也是无谓浪费。选中态反色改为遍历卡片
//   子对象按类型判定（见 apply_card_styles）。
// ★ 放 PSRAM 而非 .bss：这两个表都按 500 上限开，留在内部 SRAM
//   会挤占 WiFi/LVGL/TLS 的空间（曾把 DIRAM 顶到 90% 导致开机卡死）。
struct TodoCardWidgets {
    lv_obj_t *card;
    int height;   // 实际卡高（清单卡按子项数变化，重排时必须用真实值）
    // 一级界面单条待办 OK 时要就地切换完成态（不等整页重建），
    // 因此需要勾线/标题句柄。只多 4 个指针 ×500 = 16KB PSRAM，可接受。
    lv_obj_t *tick_a;
    lv_obj_t *tick_b;
    lv_obj_t *subject;
    bool done;
};
TodoCardWidgets *s_cards = nullptr;    // [kMaxCards]，PSRAM
size_t s_card_count = 0;
int s_last_scroll = 0;   // 当前滚动偏移，供 ensure_visible 增量计算
XiaomiNoteSyncStatus s_last_status = XiaomiNoteSyncStatus::kIdle;
bool s_suppress_next_sync_failure = false;  // 写回成功后屏蔽同步失败标签
TickType_t s_write_success_tick = 0;        // 写回成功时刻，屏蔽 stats 覆盖"已同步"
TickType_t s_last_periodic_sync_tick = 0;   // 周期同步：上次触发时刻
constexpr TickType_t kPeriodicSyncIntervalTicks = pdMS_TO_TICKS(60000);  // 60 秒
TickType_t s_last_sync_done_tick = 0;       // 最近一次同步完成时刻
TickType_t s_last_stats_refresh_tick = 0;   // stats 标签最近刷新时刻

// ★★ 跨任务「列表刷新请求」标志（2026-09-17 修 TLSF 池并发损坏）。
//
// 病根：xiaomi_todo_page_on_new_snapshot() 由网络任务的
//   xiaomi_note_snapshot_end_write() 直接调用，于是 show_todo_list()
//   → rebuild_todo_list() → lv_obj_del() 在【无 Lvgl_lock 保护】下把对象
//   归还进 LVGL 的 TLSF 池，与 LVGL 任务正在遍历的同一条 free-list 竞争写
//   → 块头 prev_free/next_free 被写坏 → 下次遍历取出垃圾指针 → StoreProhibited。
//   （全项目唯一违例：其余跨任务 UI 更新都是"写共享状态 + notify_ui_task"。）
//
// 修法：网络任务只置本标志 + 唤醒 ui_task；真正的 show_todo_list() 在
//   ui_task 的 update_todo_page() 里执行 —— 那条路径持有 Lvgl_lock。
//
// ⚠ 标志必须由 ui_task 侧【取后清零】（consume），不能只读不清：
//   否则每轮 update_todo_page 都会重建列表（反射屏 ~1s）。
//
// ⚠ s_todo_refresh_from_snapshot 随请求一起传递：新快照发布是"数据已最新"的
//   权威信号，不该被 kSyncing 守卫拦下（网络任务可能先于 UI 任务更新
//   s_last_status，两者时序不确定）。语义与旧 show_todo_list(from_snapshot)
//   参数一致，只是从"函数参数"改成了"滞后状态"。
volatile bool s_todo_refresh_requested = false;
volatile bool s_todo_refresh_from_snapshot = false;

// 定义在下方（914 行附近）；前向声明供早期函数调用。
void update_stats_label(const char *text);

// 待办计数（只含待办，不含笔记）—— 统计算法唯一实现见 calc_todo_stats()。
struct TodoStats {
    size_t total = 0;  // 待办条数（type=Todo / TodoChecklist 且未删除）
    size_t done = 0;   // 其中已完成条数
};
TodoStats calc_todo_stats();
void refresh_stats_label(int age_s);
uint32_t s_last_snapshot_version = 0;
// 上次已反映到标签上的写回状态（只在变化时刷，见 update_todo_page）
XiaomiTodoWriteResult s_last_write_result = XiaomiTodoWriteResult::kIdle;

// ★ 只读探针计数器（2026-09-16）：定位"首次进待办不显示列表"。
//   纯计数，不改变任何行为。每个计数对应一类失败模式：
//     build_calls    —— build_todo_page 被调用次数（含早退）
//     build_earlyout —— 早退次数（页根已存在 → 骨架未建）
//     list_calls     —— show_todo_list 被调用次数
//     list_ret_ver   —— 被版本守卫挡下次数
//     list_ret_sync  —— 被 kSyncing 守卫挡下次数
//     list_rebuilt   —— 真正走到 rebuild_todo_list 次数
//     ns_calls       —— on_new_snapshot 被调用次数
//     upd_calls      —— update_todo_page 进入次数（s_screen 非空之后）
//     upd_ret_noscreen —— update_todo_page 因 s_screen 为空提前返回次数
struct TodoDiagCounters {
    uint32_t build_calls;
    uint32_t build_earlyout;
    uint32_t list_calls;
    uint32_t list_ret_ver;
    uint32_t list_ret_sync;
    uint32_t list_rebuilt;
    uint32_t ns_calls;
    uint32_t upd_calls;
    uint32_t upd_ret_noscreen;
};
EXT_RAM_BSS_ATTR TodoDiagCounters s_diag = {};

// ── 待提交的勾选意图（阶段D）────────────────────────────────────────
//
// ★ 为什么按 id 记而不是按索引标脏位：
//   列表排序会随同步结果变化，索引在"勾选 → 返回"之间可能已经指向别的条目。
//   按 id 记录后，提交时再查旁路表，天然不受重排影响。
//
// ★ 为什么只留一条待写状态给 UI 反馈：
//   写任务是串行队列，UI 只需知道"还有没有没提交完的意图"和"最后一次结果"。
//
// ★ 为什么不是"勾一下发一次"：
//   每成功写一次该条 eTag 就作废，而旁路表要等下一轮完整同步（~20s）才补回来。
//   在这 20s 里再勾同一条必然失败。连点 N 下逐个发 = N 次失败尝试。
//   所以 pending 表按 (id, item_index) 去重【只留最后一次意图】，
//   并等到写任务空闲 + 素材可用时再一次性提交 —— 点得快就合并成一次 POST。
constexpr size_t kPendingWriteMax = 32;
// 同一条意图在【未被快照确认】前允许重发的最大次数。
// 快照确认改为按值核对后，未确认项会保留下来；没有上限就会在服务端持续
// 拒绝（eTag 作废/素材缺失）时无限重发，把写任务占满。
constexpr uint8_t kPendingMaxAttempts = 3;
struct PendingWrite {
    char id[24];
    size_t item_index;   // kTodoWriteWhole 或子项下标
    bool finish;
    bool submitted;      // 已提交到写队列，等快照确认后清除
    uint8_t attempts;    // 已提交次数（未确认前的重发计数）
};
PendingWrite s_pending[kPendingWriteMax] = {};
size_t s_pending_count = 0;
TickType_t s_last_toggle_tick = 0;   // 防抖：最后一次 pending_put 的时刻
constexpr TickType_t kFlushDebounceTicks = pdMS_TO_TICKS(5000);  // 5 秒静默才提交

// 记录/覆盖一条待写意图。同一 (id, item_index) 重复勾选时以后者为准。
void pending_put(const char *id, size_t item_index, bool finish)
{
    if (!id || !id[0]) return;
    s_last_toggle_tick = xTaskGetTickCount();  // 防抖：每次操作重置计时
    for (size_t i = 0; i < s_pending_count; i++) {
        if (strcmp(s_pending[i].id, id) == 0 &&
            s_pending[i].item_index == item_index) {
            s_pending[i].finish = finish;   // 覆盖：勾了又取消
            s_pending[i].submitted = false; // 新意图，需重新提交
            s_pending[i].attempts = 0;      // 新意图重置重发计数
            return;
        }
    }
    if (s_pending_count >= kPendingWriteMax) {
        ESP_LOGW(kTag, "pending write table full, id=%s dropped", id);
        return;
    }
    PendingWrite &p = s_pending[s_pending_count++];
    snprintf(p.id, sizeof(p.id), "%s", id);
    p.item_index = item_index;
    p.finish = finish;
    p.submitted = false;
    p.attempts = 0;
}

// 提交所有待写意图 → 交给网络侧串行写任务。
// 页面销毁/用户显式放弃时调用，无视防抖。
void commit_pending_writes()
{
    if (s_pending_count == 0) return;
    s_last_toggle_tick = 0;  // 重置防抖，避免下次进页残留
    for (size_t i = 0; i < s_pending_count; i++) {
        xiaomi_note_request_todo_write(s_pending[i].id, s_pending[i].item_index,
                                       s_pending[i].finish);
    }
    ESP_LOGI(kTag, "commit %u pending todo writes",
             static_cast<unsigned>(s_pending_count));
    s_pending_count = 0;
}

// ★ 用户"返回"即确认保存：把当前 pending 意图立刻提交，不等 5 秒防抖。
//
// 与 commit_pending_writes() 的区别（两者都必须保留）：
//   · 本函数【不清空】pending 表 —— 表里的意图继续兼作两个用途：
//     ① 本地 overlay（快照还没回来时列表/详情要按本地意图显示）；
//     ② 未被服务端确认前的重发依据。
//     清空会让 overlay 立刻失效，紧接着的同步用服务端旧值重建 → 用户看到
//     刚勾的东西"弹回去"（这正是旧注释里担心的现象）。
//   · commit_pending_writes() 用于页面销毁/放弃，那时 overlay 已无意义，
//     索性清表。两条路径语义不同，不能合并。
//
// 为什么"返回"要主动提交而不是干等防抖：
//   用户的预期是"改完返回 = 保存"。防抖 5 秒是给"连续快速点选"用的合并窗口，
//   不应让用户在返回后还等 5 秒才看到"已同步"。
void flush_pending_on_leave()
{
    if (s_pending_count == 0) return;
    // 清掉防抖计时：本次是显式的"确认"，不是用户还在操作。
    s_last_toggle_tick = 0;
    size_t sent = 0;
    for (size_t i = 0; i < s_pending_count; i++) {
        // 素材缺失（eTag 还没同步回来）就留表里，等同步补回后自动重发。
        if (!xiaomi_todo_xfer_can_write(s_pending[i].id)) continue;
        // ★ 已提交未确认的也重发：返回这一刻 eTag 通常是最新的
        //   （上一批 POST 刚成功刷新过），是把它落地的最后时机。
        //   若不重发，该意图只能等下次同步+防抖窗口，用户会看到"返回了但没保存"。
        xiaomi_note_request_todo_write(s_pending[i].id, s_pending[i].item_index,
                                       s_pending[i].finish);
        s_pending[i].submitted = true;
        if (s_pending[i].attempts < 255) s_pending[i].attempts++;
        sent++;
    }
    ESP_LOGI(kTag, "flush on leave: %u/%u pending 已提交",
             (unsigned)sent, (unsigned)s_pending_count);
}

// 写任务【不在飞】且队列已清空 —— 此时才是"可以安全改 eTag 状态"的窗口。
//   kPending/kWriting 说明写任务正在用当前 eTag，提交新意图会让它拿旧 tag 重发。
bool write_idle_now()
{
    const XiaomiTodoWriteResult r = xiaomi_note_todo_write_result();
    return r != XiaomiTodoWriteResult::kPending &&
           r != XiaomiTodoWriteResult::kWriting;
}

// 提交能提交的 pending 意图，标记 submitted（不清除，等快照确认）。
void flush_pending_when_writable()
{
    if (s_pending_count == 0) return;
    if (!write_idle_now()) return;

    // 防抖：用户还在操作就不提交，等 5 秒静默后一次性发出
    if (s_last_toggle_tick != 0 &&
        (xTaskGetTickCount() - s_last_toggle_tick) < kFlushDebounceTicks) {
        return;
    }

    size_t kept = 0;
    for (size_t i = 0; i < s_pending_count; i++) {
        PendingWrite p = s_pending[i];
        // ★ 已提交 ≠ 已生效。快照确认是【按值核对】的（见 clear_submitted_pending），
        //   所以这里对"提交过但还没被确认"的意图允许重发 —— 否则该条会永久卡在
        //   submitted 状态等一个永不到来的确认。上限 kPendingMaxAttempts 防止
        //   服务端持续拒绝时无限重发。
        bool need_send = !p.submitted;
        if (p.submitted) {
            if (p.attempts >= kPendingMaxAttempts) {
                ESP_LOGW(kTag, "pending id=%s 重发 %u 次仍未确认，放弃",
                         p.id, (unsigned)p.attempts);
                continue;   // 丢弃，不再保留
            }
            need_send = true;
        }
        if (need_send && xiaomi_todo_xfer_can_write(p.id)) {
            xiaomi_note_request_todo_write(p.id, p.item_index, p.finish);
            p.submitted = true;
            // ★ attempts 只统计"素材可用、真的发出去了"的提交次数。
            //   eTag 冲突那一轮由 kFailedEtagRefresh 分支回退计数，
            //   使"连勾多条必然撞冲突"不会耗尽上限。
            p.attempts++;
            ESP_LOGI(kTag, "flush pending id=%s idx=%u finish=%d try=%u",
                     p.id, (unsigned)p.item_index, p.finish ? 1 : 0,
                     (unsigned)p.attempts);
        }
        s_pending[kept++] = p;
    }
    s_pending_count = kept;
}

// 清除【已被快照确认】的 pending 条目。
//
// ★ 判据必须是"快照里这条的 is_finish 已等于我想要的",而不是"我已提交过"。
//   写回是异步的（实测单条 ~11s），同步轮次与写回完成没有顺序保证：
//   若本轮同步在写回落地前完成，按 submitted 清会让 overlay 依据消失，
//   sort_todo_entries 用服务端旧值排序 → 卡片跳回原位（用户看到"闪一下又回去"）。
//   未确认的意图必须留着，它同时兼作排序依据与重发依据。
void clear_submitted_pending()
{
    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    size_t kept = 0;
    for (size_t i = 0; i < s_pending_count; i++) {
        PendingWrite p = s_pending[i];
        if (!p.submitted) {
            s_pending[kept++] = p;      // 尚未提交，保留
            continue;
        }
        // 已提交 → 核对快照是否已反映该意图；只有确认了才清除。
        bool confirmed = false;
        if (snap.entries) {
            for (size_t ei = 0; ei < snap.count; ei++) {
                if (strcmp(snap.entries[ei].id, p.id) != 0) continue;
                if (p.item_index == kTodoWriteWhole) {
                    // 父级意图：快照的 is_finish 等于我想要的值即确认。
                    //   若快照还没回来反映子项，服务端可能仍按旧子项聚合，
                    //   这里按值不等就保留，下轮重发即可。
                    confirmed = ((snap.entries[ei].is_finish != 0) == p.finish);
                } else {
                    // 子项意图：必须按【子项自己的位】核对，不能用父级聚合值。
                    //   实测教训：早前判据是"父级 is_finish == 我的 finish"，
                    //   而服务端要等最后一个子项也到位才把父级置真，于是
                    //   早到的子项意图永远对不上父级、被当成未采纳一直留着，
                    //   重发三次后被丢 —— 用户看到"取消 4 个，云端只取消 1 个"。
                    const unsigned char *ei_sn =
                        reinterpret_cast<const unsigned char *>(
                            snap.entries[ei].snippet);
                    const int n = ei_sn[0];
                    if (p.item_index < static_cast<size_t>(n)) {
                        const bool snap_sub = (ei_sn[1 + n + p.item_index] != 0);
                        confirmed = (snap_sub == p.finish);
                    } else {
                        // 子项数对不上（服务端截断/结构异常）：退化为父级口径，
                        //   总比永久保留一个无法确认的意图强。
                        confirmed =
                            ((snap.entries[ei].is_finish != 0) == p.finish);
                    }
                }
                break;
            }
        }
        if (!confirmed) s_pending[kept++] = p;
    }
    s_pending_count = kept;
}

// 两个大表从 PSRAM 惰性分配（首次进入待办页时）。
// 失败也不致命：各取用点都有 nullptr 保护，页面退化为空列表。
void ensure_psram_tables()
{
    if (!s_cards) {
        s_cards = static_cast<TodoCardWidgets *>(heap_caps_calloc(
            kMaxCards, sizeof(TodoCardWidgets), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!s_cards) {
            ESP_LOGE(kTag, "s_cards PSRAM alloc failed (%u bytes)",
                     static_cast<unsigned>(kMaxCards * sizeof(TodoCardWidgets)));
        }
    }
    if (!s_visible_indices) {
        s_visible_indices = static_cast<int *>(heap_caps_malloc(
            kMaxCards * sizeof(int), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (s_visible_indices) {
            for (size_t i = 0; i < kMaxCards; i++) s_visible_indices[i] = -1;
        } else {
            ESP_LOGE(kTag, "s_visible_indices PSRAM alloc failed");
        }
    }
}

void destroy_cards()
{
    if (!s_cards) return;
    for (size_t i = 0; i < s_card_count; i++) {
        if (s_cards[i].card) {
            lv_obj_del(s_cards[i].card);
        }
    }
    memset(s_cards, 0, sizeof(TodoCardWidgets) * kMaxCards);
    s_card_count = 0;
}

void format_date(char *buf, size_t buf_size, uint32_t epoch_sec)
{
    if (epoch_sec == 0) {
        buf[0] = '\0';
        return;
    }
    struct tm t = {};
    time_t tt = static_cast<time_t>(epoch_sec);
    localtime_r(&tt, &t);
    snprintf(buf, buf_size, "%02d-%02d %02d:%02d",
             t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min);
}

void replace_image_markers(char *out, size_t out_size, const char *in)
{
    size_t di = 0;
    int img_count = 0;
    const char marker[] = "[图片]";
    for (const char *p = in; *p && di < out_size - 1; ) {
        if (*p == '\n' || *p == '\r') {
            out[di++] = ' ';
            p++;
        } else if (strncmp(p, marker, sizeof(marker) - 1) == 0) {
            img_count++;
            int n = snprintf(out + di, out_size - di, "[图片%d]", img_count);
            if (n > 0 && di + n < out_size) di += n;
            p += sizeof(marker) - 1;
        } else {
            out[di++] = *p++;
        }
    }
    out[di] = '\0';
}

// 选中态整卡反色。
// ★ 关键：LVGL 里子对象创建时若显式 set 过样式，父对象改背景**不会**覆盖它们。
//   所以必须遍历卡片的所有子对象逐个重设，否则序号、复选框、勾线、
//   子项文字仍保持原色，在黑底上直接看不见。
//
// 不预先缓存子对象句柄（那会让 s_cards 膨胀、吃光内部 SRAM），
// 改为按对象类型现场判定：
//   - 方框  : lv_obj 且非标签（our checkbox）  → 改 border_color
//   - 勾线  : lv_line                          → 改 line_color
//   - 文本  : lv_label                         → 改 text_color
//   文本的灰度区分靠 text_decor(删除线) 与字号/位置推断：
//   删除线存在 → 已完成 → 用较淡的白。
// ★ 单卡样式刷新。prev_sel = 这张卡【当前】是否已处于选中态。
//
// 返回后调用方负责把 s_card_sel[i] 更新为新的选中态。
// 若选中态没变且不是强制刷新，直接返回 —— 避免无谓的 invalidate。
void apply_card_style_at(int i)
{
    if (!s_cards || i < 0 || i >= static_cast<int>(s_card_count)) return;
    TodoCardWidgets &w = s_cards[i];
    if (!w.card) return;

    const bool sel = (i == s_selected_index);

    const lv_color_t c_border = sel ? lv_color_white() : lv_color_black();
    const lv_color_t c_tick   = sel ? lv_color_white() : lv_color_make(0x66, 0x66, 0x66);

    lv_obj_set_style_bg_color(w.card, sel ? lv_color_black() : lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_border_color(w.card,
        sel ? lv_color_black() : lv_color_make(0xBB, 0xBB, 0xBB), LV_PART_MAIN);

    const uint32_t child_cnt = lv_obj_get_child_cnt(w.card);
    for (uint32_t c = 0; c < child_cnt; c++) {
        lv_obj_t *child = lv_obj_get_child(w.card, c);
        if (!child) continue;

        if (lv_obj_check_type(child, &lv_line_class)) {
            // 勾的两个笔画：选中时转白，否则灰
            lv_obj_set_style_line_color(child, c_tick, LV_PART_MAIN);
        } else if (lv_obj_check_type(child, &lv_label_class)) {
            // 文本：按角色给色。删除线 = 已完成项。
            const bool done =
                lv_obj_get_style_text_decor(child, 0) == LV_TEXT_DECOR_STRIKETHROUGH;
            lv_obj_set_style_text_color(child,
                sel ? (done ? lv_color_make(0xCC, 0xCC, 0xCC) : lv_color_white())
                    : (done ? lv_color_make(0x99, 0x99, 0x99) : lv_color_black()),
                0);
        } else {
            // 复选框方框（lv_obj，无背景、有 1px 边框）：边框跟随反色
            lv_obj_set_style_border_color(child, c_border, LV_PART_MAIN);
        }
    }
}

void apply_card_styles()
{
    if (!s_cards) return;
    for (size_t i = 0; i < s_card_count; i++) {
        apply_card_style_at(static_cast<int>(i));
    }
}

// ★ 差分刷新：只重设"失焦的旧卡"和"获焦的新卡"。
//
// 为什么需要：apply_card_styles() 会遍历每张卡的每个子对象。
// 清单卡有 10 个子项 × 3 对象 = 30+，11 张卡合计约 165 次
// lv_obj_set_style_*；每次调用都 lv_obj_invalidate，反射屏全屏重绘
// 极慢 → 按上下键肉眼可见卡顿。移动光标时其实只有 2 张卡变了。
void apply_card_styles_for(int prev_index, int cur_index)
{
    if (!s_cards) return;
    apply_card_style_at(prev_index);
    if (cur_index != prev_index) {
        apply_card_style_at(cur_index);
    }
}

void reposition_cards(int scroll_offset)
{
    if (!s_cards) return;
    int y = 0;
    for (size_t i = 0; i < s_card_count; i++) {
        if (!s_cards[i].card) continue;
        lv_obj_set_pos(s_cards[i].card, kCardX, y - scroll_offset);
        y += s_cards[i].height + kCardGap;   // 按实际高度累加，避免重叠
    }
}

// 第 index 张卡片的顶端 Y（相对内容原点）
int card_offset_of(int index)
{
    if (!s_cards) return 0;
    int y = 0;
    for (int i = 0; i < index && i < static_cast<int>(s_card_count); i++) {
        y += s_cards[i].height + kCardGap;
    }
    return y;
}

int total_content_height()
{
    if (!s_cards) return 0;
    int y = 0;
    for (size_t i = 0; i < s_card_count; i++) {
        y += s_cards[i].height + kCardGap;
    }
    return y;
}

void ensure_visible(int index)
{
    if (!s_scroll || !s_cards || s_card_count == 0) return;
    if (index < 0 || index >= static_cast<int>(s_card_count)) return;

    const int view_h = kScrollH;
    const int total_h = total_content_height();
    const int max_scroll = (total_h > view_h) ? (total_h - view_h) : 0;

    // 滚动到让该卡片尽量可见；卡片高于视口时对齐其顶端。
    int scroll_target = s_last_scroll;
    const int top = card_offset_of(index);
    const int bottom = top + s_cards[index].height;
    if (top < scroll_target) {
        scroll_target = top;
    } else if (bottom > scroll_target + view_h) {
        scroll_target = (s_cards[index].height >= view_h)
                            ? top
                            : (bottom - view_h);
    }
    if (scroll_target < 0) scroll_target = 0;
    if (scroll_target > max_scroll) scroll_target = max_scroll;

    s_last_scroll = scroll_target;
    reposition_cards(scroll_target);
}

void build_todo_detail_overlay()
{
    if (s_detail_overlay) return;

    s_detail_overlay = lv_obj_create(s_screen);
    lv_obj_set_pos(s_detail_overlay, 0, 0);
    lv_obj_set_size(s_detail_overlay, 400, 300);
    // ★ 用白底黑字，与一级界面一致。
    //   原先做成黑底白字，但反射式 LCD 上黑底会整体压暗，
    //   16px 中文在灰阶 0xCC 左右可读性很差（用户反馈"看不清"）。
    //   白底 + 黑字对比度最高，且和一级卡片视觉语言统一。
    lv_obj_set_style_bg_color(s_detail_overlay, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_detail_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_detail_overlay, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(s_detail_overlay, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_detail_overlay, 16, LV_PART_MAIN);
    lv_obj_clear_flag(s_detail_overlay, LV_OBJ_FLAG_SCROLLABLE);

    s_detail_subject = lv_label_create(s_detail_overlay);
    lv_obj_set_pos(s_detail_subject, 16, 16);
    lv_obj_set_width(s_detail_subject, 300);
    lv_label_set_long_mode(s_detail_subject, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_detail_subject, &zh_font_16, 0);
    lv_obj_set_style_text_color(s_detail_subject, lv_color_black(), 0);

    s_detail_date = lv_label_create(s_detail_overlay);
    lv_obj_set_style_text_font(s_detail_date, &zh_font_16, 0);
    lv_obj_set_style_text_color(s_detail_date, lv_color_make(0x66, 0x66, 0x66), 0);
    lv_obj_align(s_detail_date, LV_ALIGN_TOP_RIGHT, -16, 17);

    // 标题下的分隔线，明确划分标题区与子项区
    lv_obj_t *sep = lv_obj_create(s_detail_overlay);
    lv_obj_set_pos(sep, 16, 40);
    lv_obj_set_size(sep, 368, 1);
    lv_obj_set_style_bg_color(sep, lv_color_make(0xBB, 0xBB, 0xBB), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(sep, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(sep, 0, LV_PART_MAIN);
    lv_obj_clear_flag(sep, LV_OBJ_FLAG_SCROLLABLE);

    s_detail_snippet = lv_label_create(s_detail_overlay);
    lv_obj_set_pos(s_detail_snippet, 16, 50);
    lv_obj_set_width(s_detail_snippet, 368);
    lv_label_set_long_mode(s_detail_snippet, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(s_detail_snippet, &zh_font_16, 0);
    lv_obj_set_style_text_color(s_detail_snippet, lv_color_make(0x55, 0x55, 0x55), 0);

    // 子项滚动容器：清单待办的子项逐行放入。
    // 内容区从 y=54 起，底部让出 26px 给提示行。
    s_detail_scroll = lv_obj_create(s_detail_overlay);
    lv_obj_set_pos(s_detail_scroll, 16, 54);
    lv_obj_set_size(s_detail_scroll, 368, 212);
    lv_obj_set_style_pad_all(s_detail_scroll, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_detail_scroll, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_detail_scroll, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_scroll_dir(s_detail_scroll, LV_DIR_NONE);   // 由代码控制偏移，不用手势
    lv_obj_add_flag(s_detail_scroll, LV_OBJ_FLAG_HIDDEN);

    s_detail_hint = lv_label_create(s_detail_overlay);
    lv_obj_set_style_text_font(s_detail_hint, &zh_font_16, 0);
    lv_obj_set_style_text_color(s_detail_hint, lv_color_make(0x66, 0x66, 0x66), 0);
    lv_obj_align(s_detail_hint, LV_ALIGN_BOTTOM_MID, 0, -8);

    lv_obj_add_flag(s_detail_overlay, LV_OBJ_FLAG_HIDDEN);
}

// 子项各行：每行 = 背景条 + 复选框 + 文本，坐标由行号算出。
// 行高 22px：18px 在白底上太挤，文字会贴着复选框。
constexpr int kDetailRowH = kSubItemH + 4;  // 22px
constexpr int kDetailRowPadX = 8;           // 行内左侧留白
constexpr int kDetailCheckX = kDetailRowPadX;
constexpr int kDetailLabelX = kDetailRowPadX + kCheckW;
// 详情滚动可视区最大高度 —— 必须与 s_detail_scroll 的初始高度一致，
// 且滚动/clamp 共用，避免"能看见却点不到"或"溢出压住提示行"。
constexpr int kDetailScrollMaxH = 212;

// 建立二级界面的子项行（对象一次性创建，后续只改内容与样式）。
void build_detail_rows()
{
    if (!s_detail_scroll || s_detail_rows[0].check) return;  // 已建过
    for (int i = 0; i < kDetailRows; i++) {
        const int y = i * kDetailRowH;
        TodoSubRow &row = s_detail_rows[i];

        // ★ 背景条必须最先创建 —— LVGL 后建的对象叠在上面，
        //   晚建会被复选框和文字挡住。
        row.bar = lv_obj_create(s_detail_scroll);
        lv_obj_set_pos(row.bar, 0, y);
        lv_obj_set_size(row.bar, 368, kDetailRowH - 2);
        lv_obj_set_style_bg_color(row.bar, lv_color_black(), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(row.bar, LV_OPA_TRANSP, LV_PART_MAIN);  // 默认透明
        lv_obj_set_style_border_width(row.bar, 0, LV_PART_MAIN);
        lv_obj_set_style_radius(row.bar, 2, LV_PART_MAIN);
        lv_obj_clear_flag(row.bar, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row.bar, LV_OBJ_FLAG_HIDDEN);

        draw_checkbox(s_detail_scroll, kDetailCheckX, y + 3, false,
                      &row.check, &row.tick_a, &row.tick_b);

        row.label = lv_label_create(s_detail_scroll);
        lv_obj_set_pos(row.label, kDetailLabelX, y + 3);
        lv_obj_set_width(row.label, 368 - kDetailLabelX - 8);
        lv_label_set_long_mode(row.label, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(row.label, &zh_font_16, 0);
        lv_obj_set_style_text_color(row.label, lv_color_black(), 0);
        row.ok = false;
        lv_obj_add_flag(row.check, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(row.tick_a, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(row.tick_b, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(row.label, LV_OBJ_FLAG_HIDDEN);
    }
}

// 单行按完成态 + 光标态刷新。
// 选中 = 整行反白（黑底白字白勾），与一级界面同一套视觉语言；
// 未选中 = 白底，未完成黑字、已完成灰字加删除线。
void refresh_detail_row(int i)
{
    if (i < 0 || i >= kDetailRows) return;
    TodoSubRow &row = s_detail_rows[i];
    if (!row.ok) return;

    const bool sel = (i == s_detail_sel);

    // 背景条：仅选中行显示黑底
    if (sel) {
        lv_obj_set_style_bg_opa(row.bar, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_clear_flag(row.bar, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(row.bar, LV_OBJ_FLAG_HIDDEN);
    }

    // 复选框边框：选中白框，未完成黑框，已完成灰框
    lv_obj_set_style_border_color(row.check,
        sel ? lv_color_white()
            : (row.done ? lv_color_make(0x99, 0x99, 0x99) : lv_color_black()),
        LV_PART_MAIN);
    lv_obj_set_style_border_width(row.check, sel ? 2 : 1, LV_PART_MAIN);
    // 勾线颜色跟随选框
    const lv_color_t tick_c = sel ? lv_color_white() : lv_color_make(0x66, 0x66, 0x66);
    lv_obj_set_style_line_color(row.tick_a, tick_c, LV_PART_MAIN);
    lv_obj_set_style_line_color(row.tick_b, tick_c, LV_PART_MAIN);

    if (row.done) {
        lv_obj_clear_flag(row.tick_a, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(row.tick_b, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_text_decor(row.label, LV_TEXT_DECOR_STRIKETHROUGH, 0);
    } else {
        lv_obj_add_flag(row.tick_a, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(row.tick_b, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_text_decor(row.label, LV_TEXT_DECOR_NONE, 0);
    }

    // 选中：黑底上白字；未选中：白底上黑字（已完成转灰）
    lv_obj_set_style_text_color(row.label,
        sel ? lv_color_white()
            : (row.done ? lv_color_make(0x99, 0x99, 0x99) : lv_color_black()), 0);
}

// ★ 详情滚动区收窄 + 溢出行隐藏（2026-09-16 修：子项上限 6→12 后的重叠）。
//
// 背景：kXiaomiTodoMaxSubItems 从 6 提到 12 后，build_detail_rows() 会一次性
// 建 12 行，第 10 行的 y = 9 * 22 = 198，加上容器自身的 y=54 → 屏幕 y=252，
// 而底部提示行在 y≈276。容器高 212px 本该挡住，但【LVGL 8.4 容器不裁剪
// 子对象溢出】—— 超出的行照样画在容器外面，正好压住提示行。
//
// 修法两步：
//   1) 容器高度按实际子项数收窄，不留空白（子项少时视觉更紧凑）。
//   2) 显式隐藏超出可视区的行 —— 不裁剪就得自己藏，这是消除重叠的关键。
void clamp_detail_scroll_height()
{
    if (!s_detail_scroll) return;
    const int rows = s_detail_row_count;
    if (rows <= 0) return;

    constexpr int kMaxViewH = kDetailScrollMaxH;      // 212
    int need = rows * kDetailRowH;                    // 实际内容高
    if (need > kMaxViewH) need = kMaxViewH;
    lv_obj_set_size(s_detail_scroll, 368, need);

    // 当前滚动偏移下的可视区 [top, bottom)
    const int top = s_detail_last_scroll;
    const int bottom = top + need;

    for (int i = 0; i < kDetailRows; i++) {
        TodoSubRow &row = s_detail_rows[i];
        if (!row.ok) continue;
        // 该行是否【完全】落在可视区外 —— 落在框外就整行隐藏
        const int ry = i * kDetailRowH;
        const bool visible = (ry + kDetailRowH > top) && (ry < bottom);
        if (visible) {
            lv_obj_clear_flag(row.check, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(row.label, LV_OBJ_FLAG_HIDDEN);
            if (row.done) {
                lv_obj_clear_flag(row.tick_a, LV_OBJ_FLAG_HIDDEN);
                lv_obj_clear_flag(row.tick_b, LV_OBJ_FLAG_HIDDEN);
            }
        } else {
            lv_obj_add_flag(row.check, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(row.tick_a, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(row.tick_b, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(row.label, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void apply_detail_selection()
{
    for (int i = 0; i < kDetailRows; i++) {
        refresh_detail_row(i);
    }
}

// 行高定位（相对内容原点）
int detail_row_offset(int index)
{
    return index * kDetailRowH;
}

void ensure_detail_row_visible(int index)
{
    if (!s_detail_scroll || s_detail_row_count == 0) return;
    if (index < 0 || index >= s_detail_row_count) return;

    constexpr int kViewH = kDetailScrollMaxH;   // 与 s_detail_scroll 高度一致
    const int total_h = s_detail_row_count * kDetailRowH;
    const int max_scroll = (total_h > kViewH) ? (total_h - kViewH) : 0;

    int target = s_detail_last_scroll;
    const int top = detail_row_offset(index);
    const int bottom = top + kDetailRowH;
    if (top < target) {
        target = top;
    } else if (bottom > target + kViewH) {
        target = bottom - kViewH;
    }
    if (target < 0) target = 0;
    if (target > max_scroll) target = max_scroll;

    s_detail_last_scroll = target;
    // 容器不可手势滚动，直接按行偏移整体上移
    for (int i = 0; i < s_detail_row_count; i++) {
        TodoSubRow &row = s_detail_rows[i];
        if (!row.ok) continue;
        const int y = i * kDetailRowH - target;
        lv_obj_set_pos(row.bar, 0, y);
        lv_obj_set_pos(row.check, kDetailCheckX, y + 3);
        lv_obj_set_pos(row.tick_a, kDetailCheckX + 2, y + 6);
        lv_obj_set_pos(row.tick_b, kDetailCheckX + 2, y + 6);
        lv_obj_set_pos(row.label, kDetailLabelX, y + 3);
    }
    // ★ 滚动后必须重新 clamp：偏移变了，哪些行溢出可视区也随之改变。
    //   漏了这一步，滚到后半段时溢出行又会压住底部提示行。
    clamp_detail_scroll_height();
}

void open_todo_detail()
{
    if (s_card_count == 0 || !s_visible_indices) return;
    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    int snap_idx = s_visible_indices[s_selected_index];
    if (snap_idx < 0 || static_cast<size_t>(snap_idx) >= snap.count || !snap.entries) return;
    s_detail_entry = snap.entries[snap_idx];
    s_detail_open = true;
    build_todo_detail_overlay();
    if (s_detail_subject) {
        char title_buf[128];
        todo_display_title(&s_detail_entry, title_buf, sizeof(title_buf));
        lv_label_set_text(s_detail_subject, title_buf);
    }

    s_detail_sel = 0;
    s_detail_last_scroll = 0;
    s_detail_is_checklist = (s_detail_entry.type == kNoteTypeTodoChecklist);

    if (s_detail_is_checklist) {
        // ★ 先让上一本的子项行全部失效：s_detail_rows[] 是复用数组、对象只建一次，
        //   而 row.ok 只在【创建时】置 false（build_detail_rows 第 772 行）。
        //   若上一本 8 项、这本 3 项，rows[3..7].ok 仍为 true →
        //   refresh_detail_row() 的 `if (!row.ok) return;` 拦不住 →
        //   幽灵行带着上一本的文本被画出来。清 ok 即彻底失效（check 指针不动，
        //   故 build_detail_rows 首行的"已建过"判断不受影响）。
        for (int i = 0; i < kDetailRows; i++) s_detail_rows[i].ok = false;
        // 清单：正文区逐行渲染子项（复选框 + 文本），不再拼 "[x] 文本" 字符串。
        // ★ snippet 布局: [0]=数量, [1..N]=长度表, [1+N..2N]=完成位图,
        //   其后 = 各子项文本段（每段以 '\0' 结尾）。
        build_detail_rows();
        lv_obj_clear_flag(s_detail_scroll, LV_OBJ_FLAG_HIDDEN);
        if (s_detail_snippet) lv_obj_add_flag(s_detail_snippet, LV_OBJ_FLAG_HIDDEN);

        const unsigned char *sn =
            reinterpret_cast<const unsigned char *>(s_detail_entry.snippet);
        int n = sn[0];
        if (n > kDetailRows) n = kDetailRows;
        if (n < 0) n = 0;

        int row = 0;
        size_t pos = 1 + 2 * static_cast<size_t>(n);
        for (int k = 0; k < n; k++) {
            if (sn[1 + k] == 0) break;              // 长度表出现 0：数据不完整
            const char *text = reinterpret_cast<const char *>(&sn[pos]);
            if (!text[0]) break;

            TodoSubRow &r = s_detail_rows[row];
            // 文本副本按 UTF-8 边界截断到缓冲区容量
            size_t tl = strlen(text);
            if (tl > sizeof(r.text) - 1) {
                tl = sizeof(r.text) - 1;
                while (tl > 0 && (static_cast<unsigned char>(text[tl]) & 0xC0) == 0x80) tl--;
            }
            memcpy(r.text, text, tl);
            r.text[tl] = '\0';
            r.done = (sn[1 + n + k] != 0);
            r.ok = true;
            lv_label_set_text(r.label, r.text);
            lv_obj_clear_flag(r.check, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(r.label, LV_OBJ_FLAG_HIDDEN);

            // 按行号摆位（滚动偏移在 ensure_detail_row_visible 里统一处理）
            const int ry = row * kDetailRowH;
            lv_obj_set_pos(r.bar, 0, ry);
            lv_obj_set_pos(r.check, kDetailCheckX, ry + 3);
            lv_obj_set_pos(r.tick_a, kDetailCheckX + 2, ry + 6);
            lv_obj_set_pos(r.tick_b, kDetailCheckX + 2, ry + 6);
            lv_obj_set_pos(r.label, kDetailLabelX, ry + 3);

            pos += static_cast<size_t>(sn[1 + k]) + 1;
            row++;
        }
        s_detail_row_count = row;

        // ★ 叠加 pending 表：本地勾选后关闭再重开详情，快照还没更新，
        //   必须从 pending 表里找回本地意图，否则用户看到的是旧状态。
        //   同时修改 snippet 位图，保证再次重开仍然正确。
        {
            const int n = reinterpret_cast<const unsigned char *>(
                              s_detail_entry.snippet)[0];
            unsigned char *sn =
                reinterpret_cast<unsigned char *>(s_detail_entry.snippet);
            for (int r = 0; r < s_detail_row_count; r++) {
                for (size_t pi = 0; pi < s_pending_count; pi++) {
                    if (strcmp(s_pending[pi].id, s_detail_entry.id) != 0) continue;
                    if (s_pending[pi].item_index != static_cast<size_t>(r)) continue;
                    if (s_detail_rows[r].done != s_pending[pi].finish) {
                        s_detail_rows[r].done = s_pending[pi].finish;
                        // 同步修改 snippet 位图
                        if (n > 0 && r < n) {
                            sn[1 + n + r] = s_pending[pi].finish ? 1 : 0;
                        }
                    }
                    break;
                }
                refresh_detail_row(r);
            }
        }

        if (row == 0) {
            // 解析不出子项（数据异常）：退回显示原始摘要，避免空白浮层
            lv_obj_add_flag(s_detail_scroll, LV_OBJ_FLAG_HIDDEN);
            if (s_detail_snippet) {
                lv_obj_clear_flag(s_detail_snippet, LV_OBJ_FLAG_HIDDEN);
                lv_label_set_text(s_detail_snippet, s_detail_entry.snippet);
            }
            s_detail_is_checklist = false;
        } else {
            apply_detail_selection();
            clamp_detail_scroll_height();
            // ★ 关键：把行对象坐标按当前偏移(0)【实际摆回去】。
            //   漏了这步，第二次打开笔记时会停在上一本的滚动位置 ——
            //   build_detail_rows() 首行 `if (s_detail_rows[0].check) return;`
            //   在对象已建时直接返回，其内部的 lv_obj_set_pos 摆位【不再执行】，
            //   而行坐标已被上次 ensure_detail_row_visible() 上移过。
            //   s_detail_last_scroll 只是个变量，归零它并不会移动任何对象。
            //   此时 s_detail_sel 已为 0 → ensure_detail_row_visible 的 target 必为 0。
            ensure_detail_row_visible(s_detail_sel);
        }
    } else {
        // 单条待办：标题即内容，正文不再重复；无子项可勾选。
        if (s_detail_scroll) lv_obj_add_flag(s_detail_scroll, LV_OBJ_FLAG_HIDDEN);
        if (s_detail_snippet) {
            lv_obj_clear_flag(s_detail_snippet, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(s_detail_snippet, " ");
        }
    }

    // 提示行随能力变化：可勾选时说明操作方式，否则只提示关闭
    // 分隔用全角空格（U+3000）—— 中点 U+00B7 不在 zh_font_16 字形表内，会渲染成方框
    if (s_detail_hint) {
        lv_label_set_text(s_detail_hint, s_detail_row_count > 0
                              ? "上下键选择　OK勾选　返回键关闭"
                              : "按返回键关闭");
    }

    if (s_detail_date) {
        char date_buf[32];
        format_date(date_buf, sizeof(date_buf), s_detail_entry.modify_date);
        lv_label_set_text(s_detail_date, date_buf);
    }
    if (s_detail_overlay) {
        lv_obj_clear_flag(s_detail_overlay, LV_OBJ_FLAG_HIDDEN);
    }
}

// 详情内上下键：移动子项光标（不改变勾选状态）。
void move_todo_detail_selection(int direction)
{
    if (s_detail_row_count == 0) return;
    int next = s_detail_sel + direction;
    if (next < 0) next = 0;
    if (next >= s_detail_row_count) next = s_detail_row_count - 1;
    if (next == s_detail_sel) return;
    s_detail_sel = next;
    apply_detail_selection();
    ensure_detail_row_visible(s_detail_sel);
}

// 详情内 OK：切换选中子项的完成态。
// 本地立即反色（row.done），随后【立即】提交写回 —— 与一级界面同构。
void toggle_todo_detail_selection()
{
    if (s_detail_row_count == 0) return;
    if (s_detail_sel < 0 || s_detail_sel >= s_detail_row_count) return;
    TodoSubRow &row = s_detail_rows[s_detail_sel];
    if (!row.ok) return;
    if (!s_detail_entry.id[0]) return;
    // ★ 不设任何守卫 —— 用户勾选必须立即生效。
    //   素材缺失时先记意图，等同步补回后再提交。
    if (!xiaomi_todo_xfer_can_write(s_detail_entry.id)) {
        ESP_LOGI(kTag, "checklist %s 素材暂不可用，先记意图", s_detail_entry.id);
    }
    row.done = !row.done;

    // ★ 直接修改 snippet 的 done 位图 —— 关了再开详情时读到的是修改后的值。
    //   snippet 布局: [0]=count, [1..n]=长度表, [1+n..2n]=done 位图。
    {
        unsigned char *sn =
            reinterpret_cast<unsigned char *>(s_detail_entry.snippet);
        const int n = sn[0];
        if (n > 0 && s_detail_sel < n) {
            sn[1 + n + s_detail_sel] = row.done ? 1 : 0;
        }
    }

    refresh_detail_row(s_detail_sel);   // 本地立即反映（子项不重排，无需重建）
    pending_put(s_detail_entry.id, static_cast<size_t>(s_detail_sel), row.done);
    ESP_LOGI(kTag, "toggle checklist id=%s idx=%d -> %d (pending)",
             s_detail_entry.id, s_detail_sel, row.done ? 1 : 0);

    // ★ 父级聚合意图（服务端不做聚合，必须由写入方声明）。
    //   实测：10 个子项全部勾上后服务端 is_finish 仍为 0，父级不会自动跟上。
    //   但【不能】在首个勾选时就断言"全部完成" —— 只有最后一个子项恰好是
    //   用户最先勾的，才会出现"本地 10 项全勾，而 9 条子项意图还在本地
    //   pending 表里没提交"的错位。此时若立刻发父级 true，服务端会在子项
    //   仍为 false 时把父级置 true，随后被同步回来的子项状态覆盖成 false。
    //   故要求子项意图【过半已提交】才允许断言父级。未达标就继续记 false，
    //   只要还有任一子项未完成，false 就是当前正确值。
    //   规则：任何子项未完成 → 整条未完成。
    bool any_sub_unfinished = false;
    for (int r = 0; r < s_detail_row_count; r++) {
        if (s_detail_rows[r].ok && !s_detail_rows[r].done) {
            any_sub_unfinished = true;
            break;
        }
    }
    const bool card_done = !any_sub_unfinished;
    size_t sub_total = 0;
    size_t sub_committed = 0;
    for (size_t pi = 0; pi < s_pending_count; pi++) {
        if (s_pending[pi].item_index == kTodoWriteWhole) continue;
        if (strcmp(s_pending[pi].id, s_detail_entry.id) != 0) continue;
        sub_total++;
        if (s_pending[pi].submitted) sub_committed++;
    }
    bool parent_assert = card_done;
    if (card_done && sub_total > 0 && sub_committed * 2 < sub_total) {
        parent_assert = false;   // 子项意图还在本地，暂不断言完成
    }
    pending_put(s_detail_entry.id, kTodoWriteWhole, parent_assert);

    // ★ 主列表卡片的 done 状态与排序：只置脏标记，关闭详情时统一重建。
    //   规则同样是"任何子项未完成 → 整条未完成"，与 rebuild_todo_list 的
    //   pending overlay 判据一致，故重建结果与这里期望的完全吻合。
    //
    // ⚠ 历史做法是这里原地改 w.done + 刷样式。问题：卡片"变灰带勾线"
    //   但【位置不动】，已完成的清单永远不沉底 —— 因为沉底是
    //   sort_todo_entries 的职责，而它只被 rebuild_todo_list 调用。
    //   原地 patch 只改样式、不重排，用户看到的就是"勾了但不沉底"。
    s_detail_dirty_needs_rebuild = true;
}

void close_todo_detail()
{
    s_detail_open = false;
    if (s_detail_overlay) {
        lv_obj_add_flag(s_detail_overlay, LV_OBJ_FLAG_HIDDEN);
    }
    // ★ 详情里改过子项 → 主列表需要重排（已完成清单沉底）+ 重画卡片样式。
    //   放在关闭时而非勾选当下：详情浮层盖着主列表，勾选时重建的 1s
    //   用户看不见；且连续勾几个子项只重建一次，不反复卡。
    if (s_detail_dirty_needs_rebuild) {
        s_detail_dirty_needs_rebuild = false;
        rebuild_todo_list();
    }
}

// 复选框：未完成=空心方框；已完成=方框内打勾（画线模拟）。
// ★ 不能用 "☐/☑" 字符 —— zh_font_16 只含 96 个 ASCII/Latin-1 字形，
//   不含 U+2610/2611 等几何符号，用字符会渲染成空白或豆腐块。
//   改用 LVGL 原生对象绘制，不依赖字体。
// 勾的笔画几何 —— 一级卡片与二级详情共用，保证两处"√"形状完全一致。
static const lv_point_t kTickShort[] = {{0, 0}, {3, 4}};
static const lv_point_t kTickLong[] = {{3, 4}, {9, -4}};

// 在 (x, y) 画一个复选框，并返回三个对象句柄供后续切换完成态。
// tick_a / tick_b 为勾的两条笔画，done=false 时隐藏而非删除
// —— 这样切换完成态只需显隐，不必重建 LVGL 对象。
void draw_checkbox(lv_obj_t *parent, int x, int y, bool done,
                   lv_obj_t **out_box, lv_obj_t **out_tick_a,
                   lv_obj_t **out_tick_b)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_set_pos(box, x, y + 2);
    lv_obj_set_size(box, kCheckBoxSize, kCheckBoxSize);
    lv_obj_set_style_pad_all(box, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(box, 1, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(box, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(box,
        done ? lv_color_make(0x99, 0x99, 0x99) : lv_color_black(), LV_PART_MAIN);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *line_a = lv_line_create(parent);
    lv_line_set_points(line_a, kTickShort, 2);
    lv_obj_set_pos(line_a, x + 2, y + 5);
    lv_obj_set_style_line_width(line_a, 2, LV_PART_MAIN);
    lv_obj_set_style_line_color(line_a, lv_color_make(0x66, 0x66, 0x66), LV_PART_MAIN);

    lv_obj_t *line_b = lv_line_create(parent);
    lv_line_set_points(line_b, kTickLong, 2);
    lv_obj_set_pos(line_b, x + 2, y + 5);
    lv_obj_set_style_line_width(line_b, 2, LV_PART_MAIN);
    lv_obj_set_style_line_color(line_b, lv_color_make(0x66, 0x66, 0x66), LV_PART_MAIN);

    // 未完成时两条笔画不显示，只剩空心方框
    if (!done) {
        lv_obj_add_flag(line_a, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(line_b, LV_OBJ_FLAG_HIDDEN);
    }
    if (out_box) *out_box = box;
    if (out_tick_a) *out_tick_a = line_a;
    if (out_tick_b) *out_tick_b = line_b;
}


// 时钟图标：外圈圆 + 时针/分针（LVGL 线条绘制，不依赖字体字形）
void draw_clock_icon(lv_obj_t *parent, int x, int y, int size)
{
    // 外圈
    lv_obj_t *circle = lv_obj_create(parent);
    lv_obj_set_pos(circle, x, y);
    lv_obj_set_size(circle, size, size);
    lv_obj_set_style_pad_all(circle, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(circle, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(circle, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(circle, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(circle, lv_color_make(0x66, 0x66, 0x66), LV_PART_MAIN);
    lv_obj_clear_flag(circle, LV_OBJ_FLAG_SCROLLABLE);

    const int cx = x + size / 2;
    const int cy = y + size / 2;
    const int hand_len = size / 2 - 2;

    // 时针（指向 10 点方向）
    static lv_point_t hour_pts[2];
    hour_pts[0] = {(lv_coord_t)cx, (lv_coord_t)cy};
    hour_pts[1] = {(lv_coord_t)(cx - hand_len / 2), (lv_coord_t)(cy - hand_len / 2)};
    lv_obj_t *hour_hand = lv_line_create(parent);
    lv_line_set_points(hour_hand, hour_pts, 2);
    lv_obj_set_style_line_width(hour_hand, 1, LV_PART_MAIN);
    lv_obj_set_style_line_color(hour_hand, lv_color_make(0x66, 0x66, 0x66), LV_PART_MAIN);

    // 分针（指向 2 点方向）
    static lv_point_t min_pts[2];
    min_pts[0] = {(lv_coord_t)cx, (lv_coord_t)cy};
    min_pts[1] = {(lv_coord_t)(cx + hand_len * 2 / 3), (lv_coord_t)(cy - hand_len * 2 / 3)};
    lv_obj_t *min_hand = lv_line_create(parent);
    lv_line_set_points(min_hand, min_pts, 2);
    lv_obj_set_style_line_width(min_hand, 1, LV_PART_MAIN);
    lv_obj_set_style_line_color(min_hand, lv_color_make(0x66, 0x66, 0x66), LV_PART_MAIN);
}

// 一级卡片用的简写：只关心方框句柄（反色靠遍历子对象完成）。
void create_checkbox(lv_obj_t *parent, bool done, int x, int y)
{
    draw_checkbox(parent, x, y, done, nullptr, nullptr, nullptr);
}

void create_todo_card(lv_obj_t *parent, const XiaomiNoteEntry *entry,
                      int y_offset, int index, int card_h)
{
    TodoCardWidgets w = {};

    int card_w = kCardW;

    w.card = lv_obj_create(parent);
    lv_obj_set_pos(w.card, kCardX, y_offset);
    lv_obj_set_size(w.card, card_w, card_h);
    lv_obj_set_style_pad_all(w.card, kCardPadX, LV_PART_MAIN);
    lv_obj_set_style_border_width(w.card, kCardBorderW, LV_PART_MAIN);
    lv_obj_set_style_border_color(w.card, lv_color_make(0xBB, 0xBB, 0xBB), LV_PART_MAIN);
    lv_obj_set_style_radius(w.card, kCardRadius, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(w.card, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(w.card, lv_color_white(), LV_PART_MAIN);
    lv_obj_clear_flag(w.card, LV_OBJ_FLAG_SCROLLABLE);

    // 内容区坐标已排除 pad，inner_y 从 0 起算；配合上方 pad 形成对称留白。
    int inner_y = 0;
    int inner_w = card_w - kCardPadX * 2;

    // 序号
    lv_obj_t *idx_label = lv_label_create(w.card);
    lv_obj_set_pos(idx_label, 0, inner_y);
    char idx_buf[6];
    snprintf(idx_buf, sizeof(idx_buf), "%d.", index + 1);
    lv_label_set_text(idx_label, idx_buf);
    lv_obj_set_style_text_font(idx_label, &zh_font_16, 0);
    lv_obj_set_style_text_color(idx_label, lv_color_make(0x99, 0x99, 0x99), 0);

    // 标题行复选框：未完成=空心方框 / 已完成=方框内打勾（LVGL 绘制，不依赖字体）
    // 勾线句柄存进卡片表，供一级界面 OK 时就地切换完成态。
    // ★ 叠加 pending 意图：快照可能还是旧值（写回未同步回来），用 pending 表覆盖。
    //   一级待办：直接覆盖 is_finish。
    //   清单子项：任何子项取消勾选 → 整条视为未完成。
    bool done = (entry->is_finish != 0);
    for (size_t pi = 0; pi < s_pending_count; pi++) {
        if (strcmp(s_pending[pi].id, entry->id) != 0) continue;
        if (s_pending[pi].item_index == kTodoWriteWhole) {
            done = s_pending[pi].finish;
            break;
        }
        // 子项：任何子项 finish=false → 整条未完成
        if (!s_pending[pi].finish) {
            done = false;
            break;
        }
    }
    lv_obj_t *box = nullptr;
    draw_checkbox(w.card, kIndexW, inner_y, done, &box, &w.tick_a, &w.tick_b);
    w.done = done;

    // 右侧信息区（日期 / 提醒时刻 / 时钟图标）在标题行从右往左排布。
    // 先算好占用宽度，标题才能给它让位——否则长标题会压到图标上。
    const uint32_t remind_sec =
        (uint32_t)entry->reserved[0] |
        ((uint32_t)entry->reserved[1] << 8) |
        ((uint32_t)entry->reserved[2] << 16) |
        ((uint32_t)entry->reserved[3] << 24);
    struct tm tm_remind = {};
    // ★ time_t 在 IDF v5 是 64 位，必须先提升再取址；直接把 uint32_t*
    //   强转成 time_t* 会越界读 4 字节。
    const time_t remind_time = static_cast<time_t>(remind_sec);
    const bool has_remind = remind_sec > 0 && entry->reserved[4] > 0 &&
                            localtime_r(&remind_time, &tm_remind) != nullptr;
    int right_used = kDateW;
    if (has_remind) {
        right_used += kRemindTimeW + kClockIconSize + 2 * kRightGap;
    }

    char title_buf[128];
    todo_display_title(entry, title_buf, sizeof(title_buf));
    lv_obj_t *subject = lv_label_create(w.card);
    w.subject = subject;   // 供一级 OK 时就地改色/加删除线
    lv_obj_set_pos(subject, kIndexW + kCheckW, inner_y);
    lv_obj_set_width(subject, inner_w - kIndexW - kCheckW - right_used - 4);
    lv_label_set_long_mode(subject, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(subject, &zh_font_16, 0);
    lv_obj_set_style_text_color(subject,
        done ? lv_color_make(0x99, 0x99, 0x99) : lv_color_black(), 0);
    lv_label_set_text(subject, title_buf);
    if (done) {
        // 已完成：加删除线（与手机端一致）；apply_card_styles 靠删除线判定"已完成"
        lv_obj_set_style_text_decor(subject, LV_TEXT_DECOR_STRIKETHROUGH, 0);
    }

    // 右边界统一从卡片内容区右沿往左推算，三者各占固定列宽，互不重叠。
    // （原先日期按 56px 估宽但实际约 77px，向左压到提醒时刻；图标又和
    //   时刻只差 2px，边框一画就贴在一起。）
    const int right_edge = card_w - kCardPadX;
    lv_obj_t *date_label = lv_label_create(w.card);
    lv_obj_set_style_text_font(date_label, &zh_font_16, 0);
    lv_obj_set_style_text_color(date_label, lv_color_make(0x66, 0x66, 0x66), 0);
    char date_buf[32];
    format_date(date_buf, sizeof(date_buf), entry->modify_date);
    lv_label_set_text(date_label, date_buf);
    lv_obj_set_width(date_label, kDateW);
    lv_obj_set_height(date_label, kTextLineH);  // 强制单行高度，防止换行
    lv_label_set_long_mode(date_label, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(date_label, right_edge - kDateW, inner_y);

    if (has_remind) {
        char time_buf[8];
        snprintf(time_buf, sizeof(time_buf), "%02d:%02d",
                 tm_remind.tm_hour, tm_remind.tm_min);
        const int time_right = right_edge - kDateW - kRightGap;
        lv_obj_t *time_label = lv_label_create(w.card);
        lv_label_set_text(time_label, time_buf);
        lv_obj_set_style_text_font(time_label, &zh_font_16, 0);
        lv_obj_set_style_text_color(time_label,
            lv_color_make(0xE6, 0x7E, 0x22), 0);
        lv_obj_set_width(time_label, kRemindTimeW);
        lv_obj_set_height(time_label, kTextLineH);
        lv_label_set_long_mode(time_label, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(time_label, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_pos(time_label, time_right - kRemindTimeW, inner_y);
        // 时钟图标在时刻左侧，垂直居中于标题行。
        draw_clock_icon(w.card,
                        time_right - kRemindTimeW - kRightGap - kClockIconSize,
                        inner_y + (kSubjectH - kClockIconSize) / 2,
                        kClockIconSize);
    }

    inner_y += kSubjectH + 3;

    if (entry->type == kNoteTypeTodoChecklist) {
        // 清单待办：逐条渲染子项，每项一个复选框（☐/☑），完成的加删除线。
        // snippet 布局: [0]=数量, [1..N]=长度表, [1+N..2N]=完成位图, 其后=文本段(各带'\0')
        const unsigned char *sn =
            reinterpret_cast<const unsigned char *>(entry->snippet);
        int n = sn[0];
        if (n > static_cast<int>(kXiaomiTodoMaxSubItems)) n = kXiaomiTodoMaxSubItems;
        if (n <= 0) n = 0;

        size_t text_pos = 1 + 2 * static_cast<size_t>(n);
        for (int k = 0; k < n; k++) {
            if (sn[1 + k] == 0) break;  // 长度表出现 0 说明数据不完整
            const char *text = reinterpret_cast<const char *>(&sn[text_pos]);
            if (!text[0]) break;

            // ★ 叠加 pending 意图：detail view 的 snippet 位图已修改，
            //   但快照里的副本还是旧值。从 pending 表找回本地意图。
            bool sub_done = (sn[1 + n + k] != 0);
            for (size_t pi = 0; pi < s_pending_count; pi++) {
                if (strcmp(s_pending[pi].id, entry->id) != 0) continue;
                if (s_pending[pi].item_index != static_cast<size_t>(k)) continue;
                sub_done = s_pending[pi].finish;
                break;
            }

            // 子项复选框（同样用 LVGL 绘制）
            create_checkbox(w.card, sub_done, kIndexW + kCheckW, inner_y);

            // 子项文字
            lv_obj_t *sub_label = lv_label_create(w.card);
            lv_obj_set_pos(sub_label, kIndexW + kCheckW * 2, inner_y);
            lv_obj_set_width(sub_label, inner_w - kIndexW - kCheckW * 2);
            lv_label_set_long_mode(sub_label, LV_LABEL_LONG_DOT);
            lv_obj_set_style_text_font(sub_label, &zh_font_16, 0);
            lv_obj_set_style_text_color(sub_label,
                sub_done ? lv_color_make(0x99, 0x99, 0x99)
                         : lv_color_make(0x55, 0x55, 0x55), 0);
            lv_label_set_text(sub_label, text);
            if (sub_done) {
                lv_obj_set_style_text_decor(sub_label, LV_TEXT_DECOR_STRIKETHROUGH, 0);
            }

            inner_y += kSubItemH;
            text_pos += static_cast<size_t>(sn[1 + k]) + 1;
        }
    }
    // 单条待办：摘要已当标题显示，不再重复画第二行（卡片为单行高 kSimpleCardH）。

    w.height = card_h;   // 记录实际卡高，重排时按真实值累加

    if (s_cards && s_card_count < kMaxCards) {
        s_cards[s_card_count++] = w;
    } else {
        // ★ 建卡被守卫拒绝时的静默失败会导致"列表只有 N 张"却毫无线索。
        ESP_LOGW(kTag, "[todo] card dropped: s_cards=%p count=%u max=%u",
                 static_cast<const void *>(s_cards),
                 static_cast<unsigned>(s_card_count),
                 static_cast<unsigned>(kMaxCards));
    }
}

void update_stats_label(const char *text)
{
    if (!s_stats_label) return;
    // ★ 写回成功后 3 秒内不覆盖"已同步"（让 rebuild/patch 的 stats 更新跳过）
    if (s_write_success_tick != 0 &&
        (xTaskGetTickCount() - s_write_success_tick) < pdMS_TO_TICKS(3000)) {
        return;
    }
    if (text && text[0]) {
        lv_label_set_text(s_stats_label, text);
        lv_obj_clear_flag(s_stats_label, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_stats_label, LV_OBJ_FLAG_HIDDEN);
    }
}

// ★ 统计算法唯一实现 —— 禁止在各调用点重写。
//
// 曾经的 bug：三处"30秒刷新 stats"的调用各自复制了一份统计，
// 漏掉 type 过滤、且分母误用 snap.count（= 笔记+待办总数），
// 于是 UI 显示 "7/116 完成"（待办只有 11 条）。
// 现在四处（rebuild + 2 处定时刷新）全部走这里。
TodoStats calc_todo_stats()
{
    TodoStats st = {};
    XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    if (!snap.entries || snap.count == 0) {
        return st;
    }
    for (size_t i = 0; i < snap.count; i++) {
        const XiaomiNoteEntry &e = snap.entries[i];
        if (e.status != 0) continue;  // 已删除不显示
        if (e.type != kNoteTypeTodo && e.type != kNoteTypeTodoChecklist) {
            continue;  // 只统计待办（含清单）；笔记不计入
        }
        st.total++;
        if (e.is_finish != 0) st.done++;
    }
    return st;
}

// 按统计结果写 stats 标签。age_s 参数保留但不再显示秒数后缀。
void refresh_stats_label(int age_s)
{
    (void)age_s;  // 不再显示同步秒数
    if (!s_stats_label) return;
    const TodoStats st = calc_todo_stats();
    if (st.total == 0) {
        lv_label_set_text(s_stats_label, "暂无待办");
        return;
    }
    char stats[32];
    if (st.done > 0) {
        snprintf(stats, sizeof(stats), "%u/%u 完成",
                 (unsigned)st.done, (unsigned)st.total);
    } else {
        snprintf(stats, sizeof(stats), "共%u条", (unsigned)st.total);
    }
    lv_label_set_text(s_stats_label, stats);
    s_last_stats_refresh_tick = xTaskGetTickCount();
}

// 自测后门：读出当前 stats 标签文本 + 实时统计，供自动化验证。
bool stats_text_impl(char *buf, unsigned len)
{
    if (!buf || len == 0) return false;
    const TodoStats st = calc_todo_stats();
    if (!s_stats_label) {
        snprintf(buf, len, "(no label) total=%u done=%u",
                 (unsigned)st.total, (unsigned)st.done);
        return false;
    }
    const char *txt = lv_label_get_text(s_stats_label);
    snprintf(buf, len, "%s total=%u done=%u", txt ? txt : "?",
             (unsigned)st.total, (unsigned)st.done);
    return true;
}

void show_empty_state(const char *message)
{
    destroy_cards();
    if (s_scroll) {
        lv_obj_add_flag(s_scroll, LV_OBJ_FLAG_HIDDEN);
    }
    if (!s_empty_label) {
        s_empty_label = lv_label_create(s_screen);
        lv_obj_set_style_text_font(s_empty_label, &zh_font_16, 0);
        lv_obj_set_style_text_color(s_empty_label, lv_color_black(), 0);
        lv_obj_align(s_empty_label, LV_ALIGN_CENTER, 0, 20);
    }
    lv_label_set_text(s_empty_label, message);
    lv_obj_clear_flag(s_empty_label, LV_OBJ_FLAG_HIDDEN);
}

// 待办排序：未完成的置顶（组内按修改时间倒序），已完成的沉到底部。
// 与手机端小米笔记一致 —— 已完成事项不占据视野。
void sort_todo_entries(XiaomiNoteEntry *entries, size_t count)
{
    for (size_t i = 1; i < count; i++) {
        XiaomiNoteEntry key = entries[i];
        size_t j = i;
        while (j > 0) {
            const XiaomiNoteEntry &prev = entries[j - 1];
            const bool prev_done = (prev.is_finish != 0);
            const bool key_done = (key.is_finish != 0);
            bool swap;
            if (prev_done != key_done) {
                swap = prev_done;  // 已完成的往后挪
            } else {
                swap = (prev.modify_date < key.modify_date);  // 同组内新的在前
            }
            if (!swap) break;
            entries[j] = prev;
            j--;
        }
        entries[j] = key;
    }
}

// 重建整页卡片。★ 不含版本守卫 —— 调用方决定要不要重建。
//
// ★ 两项记账纪律：
//   1) 【不写】s_last_snapshot_version。那个变量记的是"快照版本"，
//      本地重画（勾选后）并没有产生新快照；写进去会让下一轮真同步
//      回来时被判成"版本没变"而跳过重建。
//   2) 重建会重排可见下标（sort_todo_entries 把已完成项沉底），
//      所以选中项必须【按 id 重新定位】——沿用旧下标会让光标漂到别人身上。
void rebuild_todo_list()
{
    // ★ 内容重建前补一次整屏 invalidate。
    //
    // 注意：这不是残留问题的根治手段 —— 根治在 show_page 的
    //   RLCD_ColorClear + RLCD_Display（帧缓冲残留才是真因，见那里的注释）。
    //   这里只保证内容从 HIDDEN 启用、卡片数量大幅变化时，LVGL 会重画整屏。
    lv_obj_invalidate(lv_scr_act());

    if (s_empty_label) {
        lv_obj_add_flag(s_empty_label, LV_OBJ_FLAG_HIDDEN);
    }
    if (!s_scroll) {
        return;
    }
    if (!s_cards || !s_visible_indices) {
        // PSRAM 分配失败：给个明确提示，不要静默空白
        show_empty_state("内存不足");
        return;
    }
    lv_obj_clear_flag(s_scroll, LV_OBJ_FLAG_HIDDEN);

#if CONFIG_UI_PAGE_PERF_PROBE
    const int64_t t_build0 = esp_timer_get_time();
#endif
    XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();

    destroy_cards();

    if (!snap.entries || snap.count == 0) {
        show_empty_state("暂无待办");
        update_stats_label("");
        return;
    }

    // ★ 排序前叠加 pending 意图到快照 —— 让 sort_todo_entries 按用户意图排序。
    //   排序后恢复原值，避免污染快照（create_todo_card 自己也有 overlay）。
    struct Patch { size_t idx; uint8_t orig; };
    Patch patches[kPendingWriteMax];
    size_t patch_count = 0;
    for (size_t ei = 0; ei < snap.count && patch_count < kPendingWriteMax; ei++) {
        bool has_whole = false;
        bool whole_val = false;
        bool has_unfinished_sub = false;
        for (size_t pi = 0; pi < s_pending_count; pi++) {
            if (strcmp(s_pending[pi].id, snap.entries[ei].id) != 0) continue;
            if (s_pending[pi].item_index == kTodoWriteWhole) {
                has_whole = true;
                whole_val = s_pending[pi].finish;
                break;
            }
            if (!s_pending[pi].finish) has_unfinished_sub = true;
        }
        uint8_t new_val;
        if (has_whole) {
            new_val = whole_val ? 1 : 0;
        } else if (has_unfinished_sub) {
            new_val = 0;  // 任何子项未完成 → 整条未完成
        } else {
            continue;  // 该条无 pending
        }
        if (snap.entries[ei].is_finish == new_val) continue;
        XiaomiNoteEntry &e = const_cast<XiaomiNoteEntry &>(snap.entries[ei]);
        patches[patch_count++] = {ei, e.is_finish};
        e.is_finish = new_val;
    }

    sort_todo_entries(const_cast<XiaomiNoteEntry *>(snap.entries), snap.count);

    // 恢复原值
    for (size_t pi = 0; pi < patch_count; pi++) {
        const_cast<XiaomiNoteEntry &>(snap.entries[patches[pi].idx]).is_finish =
            patches[pi].orig;
    }
#if CONFIG_UI_PAGE_PERF_PROBE
    const int64_t t_sort = esp_timer_get_time();
#endif

    int y_offset = 0;
    size_t visible_count = 0;
    size_t done_count = 0;
    s_last_scroll = 0;
    // 注意用元素数而非 sizeof(指针)，否则只清 8 字节
    for (size_t i = 0; i < kMaxCards; i++) s_visible_indices[i] = -1;
    for (size_t i = 0; i < snap.count && visible_count < kMaxCards; i++) {
        const XiaomiNoteEntry &entry = snap.entries[i];
        if (entry.status != 0) continue;
        if (entry.type != kNoteTypeTodo && entry.type != kNoteTypeTodoChecklist) {
            continue;  // 只显示待办（含清单）
        }
        if (entry.is_finish != 0) done_count++;
        const int card_h = todo_card_height(&entry);
        s_visible_indices[visible_count] = static_cast<int>(i);
        create_todo_card(s_scroll, &entry, y_offset,
                         static_cast<int>(visible_count), card_h);
        y_offset += card_h + kCardGap;
        visible_count++;
    }
#if CONFIG_UI_PAGE_PERF_PROBE
    const int64_t t_cards = esp_timer_get_time();
#endif

    // ★★ 光标策略：重建【一律保留原下标】，绝不按 id 找回（2026-09-17 定稿）。
    //
    // 为什么删掉"按 id 找回"：
    //   原实现的意图是"同步把顺序改了 → 按 id 追踪到同一条，光标不指错人"。
    //   但它的实现是坏的，而且坏法正好反着来：
    //     · 待找回的 id 取自重建【前】的 s_selected_index → s_visible_indices[]，
    //       那是"上一轮的 下标→快照下标"映射；
    //     · 而 s_visible_indices[] 在排序前已被清 -1、随后又被【本轮新排序】
    //       整表填满（见上面的建卡循环）；
    //     · 于是"按 id 找回"的循环拿"旧映射得到的 id"去比对"本轮新表"，
    //       语义完全是错位的 —— 落在哪个下标取决于排序后哪条恰好占位。
    //   实测症状：不碰任何按键，光标每几十秒自己动一次（每 60s 一次周期同步
    //   触发重建，list=572 次调用里 22 次真重建，撞上就漂）：
    //     t=792956 sel=1  →  t=807936 sel=0     （15s 内无任何输入）
    //   勾选路径的"跳到已完成区第一格"也是同一处：被勾的条目沉底后，
    //   它的新下标恰好是"已完成区第一格"。
    //
    // 为什么选"保留原下标"而不是"修好按 id 找回"：
    //   用户体验上，光标是【屏幕上的一个位置】，不是【某条数据的锚点】。
    //   翻清单时用户关心的是"我停在第几格"，顺序在他背后被同步重排时，
    //   光标留在原格比追着某条数据跳走更不惊扰。
    //   且"按 id 找回"要求重建前后有稳定的身份映射，而双缓冲快照在
    //   end_write 时整块换指针（见 show_todo_list 里 card/data mismatch 的
    //   注释），同一下标可能就是另一个条目 —— 身份映射本身不可靠，不值得修。
    //
    // 代价（已知且接受）：同步真把顺序改了时，光标可能指向另一个条目。
    //   兜底逻辑会把它夹进有效范围，不会越界。
    //
    // 兜底：夹到有效范围（列表变短了，或重建后卡片数减少）
    if (s_selected_index >= static_cast<int>(visible_count)) {
        s_selected_index = visible_count > 0 ? static_cast<int>(visible_count) - 1 : 0;
    }
    if (s_selected_index < 0) s_selected_index = 0;
    apply_card_styles();
#if CONFIG_UI_PAGE_PERF_PROBE
    // ★ 归因埋点，默认关闭（原因见 ui_xiaomi_notes.cpp 同款注释：
    //   UDP 日志钩子的 sendto() 会变成 UI 线程网络 I/O，拖慢所有界面）。
    ESP_LOGI(kTag, "[perf] todo build: n=%u done=%u cards+parse=%lldus total=%lldus",
             static_cast<unsigned>(visible_count), static_cast<unsigned>(done_count),
             (long long)(t_cards - t_sort), (long long)(esp_timer_get_time() - t_build0));
#endif

    char stats[32];
    if (done_count > 0) {
        snprintf(stats, sizeof(stats), "%d/%d 完成",
                 static_cast<int>(done_count), static_cast<int>(visible_count));
    } else {
        snprintf(stats, sizeof(stats), "共%d条", static_cast<int>(visible_count));
    }
    // 注意：这里与 calc_todo_stats() 等价（同一套 type 过滤 + 待办计数）。
    // 保留本地变量是为了能用 visible_count —— 它已经排除了超出 kMaxCards 的部分。
    update_stats_label(stats);

    if (visible_count == 0) {
        show_empty_state("暂无待办");
    }
}

// 快照驱动入口：只在【快照版本变化】时重建。
// ★ 这个守卫是必要的（否则主循环每帧都会重建整页）；
//   但"本地改了完成态、快照还没回来"的情形不适用它 ——
//   那种情况由勾选路径直接调 rebuild_todo_list()。
// 同步回来后原地更新卡片的 is_finish + 样式，不重建（反射屏重建 ~1s 阻塞）。
void patch_todo_list_from_snapshot(const XiaomiNoteSnapshot &snap)
{
    if (!snap.entries || s_card_count == 0) return;

    bool any_changed = false;
    for (size_t i = 0; i < s_card_count; i++) {
        TodoCardWidgets &w = s_cards[i];
        const int si = s_visible_indices[i];
        if (si < 0 || static_cast<size_t>(si) >= snap.count) continue;
        const XiaomiNoteEntry &entry = snap.entries[si];
        if (entry.status != 0) continue;

        // 叠加 pending 意图（一级 + 清单子项聚合）
        bool done = (entry.is_finish != 0);
        for (size_t pi = 0; pi < s_pending_count; pi++) {
            if (strcmp(s_pending[pi].id, entry.id) != 0) continue;
            if (s_pending[pi].item_index == kTodoWriteWhole) {
                done = s_pending[pi].finish;
                break;
            }
            if (!s_pending[pi].finish) { done = false; break; }
        }

        if (w.done == done) continue;  // 无变化
        w.done = done;
        any_changed = true;

        // 勾线
        if (w.tick_a) {
            if (done) lv_obj_clear_flag(w.tick_a, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(w.tick_a, LV_OBJ_FLAG_HIDDEN);
        }
        if (w.tick_b) {
            if (done) lv_obj_clear_flag(w.tick_b, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(w.tick_b, LV_OBJ_FLAG_HIDDEN);
        }
        // 标题删除线 + 颜色
        if (w.subject) {
            lv_obj_set_style_text_color(w.subject,
                done ? lv_color_make(0x99, 0x99, 0x99) : lv_color_black(), 0);
            if (done) {
                lv_obj_set_style_text_decor(w.subject, LV_TEXT_DECOR_STRIKETHROUGH, 0);
            } else {
                lv_obj_set_style_text_decor(w.subject, LV_TEXT_DECOR_NONE, 0);
            }
        }
        // 复选框底色
        if (w.card) {
            lv_obj_set_style_bg_color(w.card,
                done ? lv_color_make(0xE8, 0xE8, 0xE8) : lv_color_white(), 0);
        }
    }
}

void show_todo_list(bool from_snapshot)
{
    ++s_diag.list_calls;
    XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    // ★ 有 pending 意图时必须刷新：本地勾选改变了 done 状态，
    //   但快照版本没变，守卫会把这次刷新吃掉。
    if (snap.version == s_last_snapshot_version && s_card_count > 0 &&
        s_pending_count == 0) {
        ++s_diag.list_ret_ver;
        return;
    }

    // ★ 同步进行中不重建/不 patch —— 反射屏每次 style 变化全屏刷新 ~1s，
    //   多页同步会让 UI 卡住好几秒。等同步完成（状态回到 kIdle/kSuccess/kFailed）
    //   后再一次性更新。
    //
    // ⚠ 必须带 s_card_count > 0 条件（2026-09-16 实测，配合
    //   xiaomi_todo_page_on_new_snapshot 一起修"首次进待办显示暂无事项"）。
    //
    //   语义：已有列表时，同步中不重建（保住"不卡 1s"的初衷）；
    //         列表还没建起来时，同步中也要建 —— 否则首次进页永远建不出来。
    //   首次进页的时序：build_todo_page() 触发同步 → 此刻 status == kSyncing
    //   → 若无此条件，show_todo_list() 在同步期间一律早退；而列表重建的
    //   唯一入口就是这个函数，错过就再无人触发（详见
    //   xiaomi_todo_page_on_new_snapshot 的注释）。
    //
    //   ⚠ 已否证：曾以为"同步完成时 update_todo_page 会重建"——
    //     实测不会，它的 kSuccess 分支只更新状态标签，不调 show_todo_list()。
    //     真正可靠的重建时机是"新快照发布"回调。
    //
    // ★★ from_snapshot=true 时跳过此守卫（2026-09-17 修复拉取同步不更新）。
    //   on_new_snapshot 回调由网络任务的 snapshot_end_write() 直接调用，
    //   此刻 s_last_status 仍为 kSyncing（UI 任务的 update_todo_page 还没来得及
    //   处理状态变更），守卫会错误拦截。而 snapshot_end_write 触发意味着数据
    //   已经是最新的，不需要等状态机。
    if (!from_snapshot && s_last_status == XiaomiNoteSyncStatus::kSyncing && s_card_count > 0) {
        ++s_diag.list_ret_sync;
        return;
    }

    s_last_snapshot_version = snap.version;

    // ★ 快照已更新 → 已提交的意图被服务端确认，清除 submitted 标记
    clear_submitted_pending();

    // ★★ 卡片集合一致性校验（2026-09-16 新增，修"待办只显示 1~2 条"）。
    //
    // 病根：patch_todo_list_from_snapshot 的上界是【旧的 s_card_count】，
    //   它只能改已有卡片的样式，无法新增卡位。于是：
    //     ① 进页时若快照还没同步完（type 字段未回填），只建出极少几张卡；
    //     ② 同步完成后 show_todo_list 走 patch 分支 —— 卡片数仍是旧的；
    //     ③ 剩下 N 条待办永远不出现，且上下键因 s_card_count<=1 直接 return
    //        （表现为"无法上下切换"，其实按键是好的、列表是空的）。
    //
    // 更隐蔽的错配：s_visible_indices[i] 记的是【上一轮快照的下标】。
    //   双缓冲在 end_write 时整块换指针，同一下标可能已是另一个条目，
    //   patch 会把 A 条的完成态写到 B 条的卡片上。
    //
    // 修法：卡片数与"应有的可见待办数"不一致时，一律重建。
    //   复用 calc_todo_stats().total（唯一统计口径，禁止再写一遍过滤）。
    const size_t total_todos = calc_todo_stats().total;
    const size_t expected = total_todos < kMaxCards ? total_todos : kMaxCards;
    const bool cards_match = (s_card_count == expected);

    // ★★ 顺序一致性校验（2026-09-17 新增，修"已完成的不沉底"）。
    //
    // 病根：patch_todo_list_from_snapshot 按【旧的 s_visible_indices[i]】
    //   改样式 —— 它认的是"第 i 张卡是快照第 si 条"，这个映射是上一轮
    //   重建时留下的。手机端勾选某条后同步回来，该条在快照里的排序位置
    //   变了（sort 把它沉底），但卡片位置没动 → 卡片变灰却停在原位。
    //
    //   与清单子项那条路是同一个病根：patch 只改样式、不重排。
    //   数量一致（cards_match）挡不住这种错配 —— 总数没变，只是顺序变了。
    //
    // 判据：快照里若出现"已完成项排在未完成项之前"，就一定需要重排。
    //   这个检查是 O(n)、无需缓冲，且不会误判 —— 因为 rebuild 后的顺序
    //   必然满足"所有未完成在前、已完成在后"（sort_todo_entries 保证）。
    //   反过来若已满足该性质，就没有沉底错误需要修，patch 是安全的。
    bool order_match = true;
    if (cards_match && s_card_count > 0) {
        bool seen_done = false;
        for (size_t i = 0; i < snap.count; i++) {
            const XiaomiNoteEntry &e = snap.entries[i];
            if (e.status != 0) continue;
            if (e.type != kNoteTypeTodo && e.type != kNoteTypeTodoChecklist) {
                continue;
            }
            if (e.is_finish != 0) {
                seen_done = true;
            } else if (seen_done) {
                // 未完成项出现在已完成项之后 → 顺序不符，需重排
                order_match = false;
                break;
            }
        }
    }

    // ★ 检测是否有清单条目（子项用 snippet 位图描述）。
    //   patch_todo_list_from_snapshot 只更新卡片级 is_finish，不碰 snippet；
    //   清单子项的勾选态必须走 rebuild 才能从新快照的 snippet 里读出来。
    bool has_checklists = false;
    if (s_card_count > 0 && s_pending_count == 0 && cards_match && order_match) {
        for (size_t i = 0; i < snap.count; i++) {
            if (snap.entries[i].status != 0) continue;
            if (snap.entries[i].type == kNoteTypeTodoChecklist) {
                has_checklists = true;
                break;
            }
        }
    }

    if (s_card_count > 0 && s_pending_count == 0 && cards_match && order_match &&
        !has_checklists) {
        // ★ 已有卡片、无 pending、集合与顺序都一致、且无清单 → 原地更新样式。
        //   清单条目不能走 patch：snippet 子项位图变了但 patch 不碰它，
        //   手机端改了子项勾选后设备侧不会更新。
        patch_todo_list_from_snapshot(snap);
    } else {
        // ★ 需要重建的情形：pending 意图 / 首次建页 / 集合或顺序不一致 /
        //   【有清单条目（子项 snippet 可能已更新）】。
        if (s_card_count > 0 && !cards_match) {
            ESP_LOGI(kTag, "[todo] card/data mismatch (%u vs %u) -> rebuild",
                     static_cast<unsigned>(s_card_count),
                     static_cast<unsigned>(expected));
        } else if (s_card_count > 0 && !order_match) {
            ESP_LOGI(kTag, "[todo] order mismatch -> rebuild");
        }
        rebuild_todo_list();
        ++s_diag.list_rebuilt;
    }
}


} // namespace

// 自测后门（匿名 namespace 的 stats_text_impl 转发到外部可见符号）。
bool xiaomi_todo_stats_text(char *buf, unsigned len)
{
    return stats_text_impl(buf, len);
}

// ★ 只读探针导出（2026-09-16）：不改任何状态，只把内部计数与关键引用
//   暴露给自测后门，用于定位"首次进待办不显示列表"。
//   screen_ok / card_count 是判据核心：
//     · screen_ok=0 → 骨架没建（build 早退或从未调用）
//     · screen_ok=1 但 cards=0 → 骨架在但列表没填（show_todo_list 未走到重建）
void xiaomi_todo_list_diag(int *build_calls, int *build_earlyout,
                           int *list_calls, int *list_ret_ver,
                           int *list_ret_sync, int *list_rebuilt,
                           int *ns_calls, int *upd_calls,
                           int *upd_ret_noscreen, int *screen_ok,
                           int *card_count, int *last_status)
{
    if (build_calls) *build_calls = static_cast<int>(s_diag.build_calls);
    if (build_earlyout) *build_earlyout = static_cast<int>(s_diag.build_earlyout);
    if (list_calls) *list_calls = static_cast<int>(s_diag.list_calls);
    if (list_ret_ver) *list_ret_ver = static_cast<int>(s_diag.list_ret_ver);
    if (list_ret_sync) *list_ret_sync = static_cast<int>(s_diag.list_ret_sync);
    if (list_rebuilt) *list_rebuilt = static_cast<int>(s_diag.list_rebuilt);
    if (ns_calls) *ns_calls = static_cast<int>(s_diag.ns_calls);
    if (upd_calls) *upd_calls = static_cast<int>(s_diag.upd_calls);
    if (upd_ret_noscreen) *upd_ret_noscreen = static_cast<int>(s_diag.upd_ret_noscreen);
    if (screen_ok) *screen_ok = s_screen ? 1 : 0;
    if (card_count) *card_count = static_cast<int>(s_card_count);
    if (last_status) *last_status = static_cast<int>(s_last_status);
}

void build_todo_page()
{
    ++s_diag.build_calls;
    lv_obj_t *screen = work_page_root(kWorkPageTodo);
    if (screen) {
        ++s_diag.build_earlyout;
        // ★ 切回待办页时触发一次同步拉取（2026-09-17）。
        //   首次建页时由下面的 kVisibleXiaomiNotesSyncBit 触发；
        //   但页面对象在切页时保留（不销毁），再次进入走此早退路径，
        //   无任何同步触发 → 60 秒周期同步不因切回而重置。
        //   修法：重置周期计时器（下一轮 update_todo_page 立即触发同步）
        //   + 清版本缓存（show_todo_list 版本守卫放行，强制刷新列表）。
        if (xiaomi_note_credentials_configured()) {
            s_last_periodic_sync_tick = xTaskGetTickCount();
            s_last_snapshot_version = 0;
            app_event_group_set_bits(kVisibleXiaomiNotesSyncBit);
        }
        return;
    }

    screen = create_page_root();
    if (!screen) {
        return;
    }
    s_screen = screen;
    set_work_page_root(kWorkPageTodo, screen);

    // 大表从 PSRAM 惰性分配（首次建页时），避免占用内部 SRAM。
    ensure_psram_tables();

    build_work_page_battery_icon(screen, kWorkPageTodo);
    build_work_page_status_bar(screen, kWorkPageTodo, false, true);

    lv_obj_t *sep = lv_obj_create(screen);
    lv_obj_set_pos(sep, ui_work_page_layout::kTopSeparatorX,
                   ui_work_page_layout::kTopSeparatorY);
    lv_obj_set_size(sep, ui_work_page_layout::kTopSeparatorWidth,
                    ui_work_page_layout::kTopSeparatorHeight);
    lv_obj_set_style_bg_color(sep, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(sep, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(sep, 2, LV_PART_MAIN);
    lv_obj_clear_flag(sep, LV_OBJ_FLAG_SCROLLABLE);

    s_title_label = lv_label_create(screen);
    lv_obj_set_pos(s_title_label, kTitleX, kTitleY);
    lv_label_set_text(s_title_label, "待办事项");
    lv_obj_set_style_text_font(s_title_label, &zh_font_16, 0);
    lv_obj_set_style_text_color(s_title_label, lv_color_black(), 0);

    s_stats_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s_stats_label, &zh_font_16, 0);
    lv_obj_set_style_text_color(s_stats_label, lv_color_make(0x66, 0x66, 0x66), 0);
    lv_obj_align(s_stats_label, LV_ALIGN_TOP_RIGHT, -16, kTitleY);
    lv_obj_add_flag(s_stats_label, LV_OBJ_FLAG_HIDDEN);

    s_scroll = lv_obj_create(screen);
    lv_obj_set_pos(s_scroll, kScrollX, kScrollY);
    lv_obj_set_size(s_scroll, kScrollW, kScrollH);
    lv_obj_set_style_pad_all(s_scroll, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_scroll, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_scroll, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_scroll_dir(s_scroll, LV_DIR_NONE);
    lv_obj_add_flag(s_scroll, LV_OBJ_FLAG_HIDDEN);

    // ★ 本地优先：SD 卡缓存已在开机时载入快照，有数据就直接渲染，
    //   不先摆"加载中..."——随后云端同步失败也只更新角标，不遮列表。
    XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    if (snap.count > 0) {
        show_todo_list(false);
    } else {
        show_empty_state("加载中...");
    }

    if (xiaomi_note_credentials_configured()) {
        app_event_group_set_bits(kVisibleXiaomiNotesSyncBit);
        s_last_periodic_sync_tick = xTaskGetTickCount();  // 进页即同步，周期从现在起算
    }

    // ★ 立即用已有快照填充列表（2026-09-17 修复：开机同步已完成但页面未建，
    //   on_new_snapshot 回调时 s_screen 为空 → 列表永远不建）。
    //   如果快照为空（开机同步还没跑完），show_todo_list 会显示"暂无待办"，
    //   等同步完成后 on_new_snapshot 回调会再次调用 show_todo_list 刷新。
    show_todo_list(false);
}

bool update_todo_page(const struct tm &local)
{
    ++s_diag.upd_calls;
    update_work_page_status_time(kWorkPageTodo, local);

    if (!s_screen) {
        ++s_diag.upd_ret_noscreen;
        return false;
    }

    XiaomiNoteSyncStatus status = xiaomi_note_sync_status_load();

    // ★ kFailed 也触发重试（2026-09-17 修复：初始同步失败后永远不重试）。
    //   原条件只检查 kIdle，但 boot 同步失败后状态为 kFailed，
    //   idle 触发器和周期触发器都不会再置 kVisibleXiaomiNotesSyncBit。
    if ((status == XiaomiNoteSyncStatus::kIdle ||
         status == XiaomiNoteSyncStatus::kFailed) &&
        xiaomi_note_credentials_configured()) {
        XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
        if (snap.count == 0) {
            app_event_group_set_bits(kVisibleXiaomiNotesSyncBit);
        }
    }

    // ★ 周期同步：停留在待办页时每 60 秒自动拉一次最新数据。
    //   手机端修改后设备不会主动感知，必须靠轮询。
    //   条件：空闲/失败 + 无写回进行中 + 距上次触发 ≥ 60s。
    {
        const TickType_t now = xTaskGetTickCount();
        if ((status == XiaomiNoteSyncStatus::kIdle ||
             status == XiaomiNoteSyncStatus::kFailed) &&
            xiaomi_note_todo_write_queue_depth() == 0 &&
            !xiaomi_note_todo_writer_running() &&
            (now - s_last_periodic_sync_tick) >= kPeriodicSyncIntervalTicks) {
            s_last_periodic_sync_tick = now;
            app_event_group_set_bits(kVisibleXiaomiNotesSyncBit);
        }
    }

    if (status != s_last_status) {
        s_last_status = status;
        switch (status) {
        case XiaomiNoteSyncStatus::kNoCredentials:
            show_empty_state("未配置凭据");
            update_stats_label("未配置");
            break;
        case XiaomiNoteSyncStatus::kSyncing:
            // ★ 不更新标签 —— 反射屏刷新 ~1s 会阻塞 core 1 的 UI 任务。
            //   保持之前的"已同步"显示，等同步完成后再更新。
            break;
        case XiaomiNoteSyncStatus::kFailed:
            // ★ 写回后触发的同步失败不覆盖"已同步" —— 数据已在云端。
            if (s_suppress_next_sync_failure) {
                s_suppress_next_sync_failure = false;
                ESP_LOGI(kTag, "sync failed after todo write, suppressed");
                break;
            }
            if (xiaomi_note_snapshot_read().count == 0) {
                show_empty_state("同步失败，请重试");
            } else {
                // ★ 本地优先/静默同步：有缓存时只更新角标，不遮列表。
                update_stats_label("离线(缓存)");
            }
            break;
        default:
            // kSuccess / kIdle：同步正常，清除 suppress 标记
            s_suppress_next_sync_failure = false;
            if (status == XiaomiNoteSyncStatus::kSuccess) {
                s_last_sync_done_tick = xTaskGetTickCount();
            }
            break;
        }
    }

    // 写回结果反馈（阶段D）：只在状态【变化】时刷一次标签。
    // ★ 反射式 LCD 刷新慢（整屏 ~1s），不做动画、不逐帧刷。
    const XiaomiTodoWriteResult wr = xiaomi_note_todo_write_result();
    if (wr != s_last_write_result) {
        s_last_write_result = wr;
        switch (wr) {
        case XiaomiTodoWriteResult::kPending:
        case XiaomiTodoWriteResult::kWriting:
            update_stats_label("同步中...");
            // ★ 在途期间禁止提交新意图（写任务会用同一份 eTag，会互相打架）。
            break;
        case XiaomiTodoWriteResult::kSuccess:
            update_stats_label("已同步");
            s_write_success_tick = xTaskGetTickCount();  // 屏蔽 stats 覆盖
            xiaomi_note_todo_write_result_clear();
            s_last_write_result = XiaomiTodoWriteResult::kIdle;
            // ★ 秒同步：POST 成功后触发同步取回新快照。
            //   不清除 submitted pending —— 等同步确认后 show_todo_list() 再清。
            //   否则清除后快照还是旧值，父项会闪回"已完成"。
            if (xiaomi_note_todo_write_queue_depth() == 0 &&
                !xiaomi_note_todo_writer_running()) {
                app_event_group_set_bits(kVisibleXiaomiNotesSyncBit);
            }
            break;
        case XiaomiTodoWriteResult::kFailed:
            update_stats_label("同步失败");
            // ★ 不清除 submitted pending —— 冲突类失败是【可恢复】的。
            //
            //   实测 2026-09-16：eTag 比云端旧一个版本时服务端返回
            //   code=0 但 conflictType="eTag"（拒绝写入）。此时正确做法是
            //   保留意图 → 重新同步取新 eTag → 自动重发；若在这里清除，
            //   用户的勾选就凭空消失（"勾了没反应、动作凭空消失"）。
            //   pending 会在同步确认（show_todo_list）后自然清除。
            xiaomi_note_todo_write_result_clear();
            s_last_write_result = XiaomiTodoWriteResult::kIdle;
            break;
        case XiaomiTodoWriteResult::kFailedEtagRefresh:
            // ★ 本轮只栽在 eTag 冲突上：这是连勾多条的【正常时序】而非拒绝。
            //   同清单的 eTag 是 entity 级的、用一次即分叉，前几次 POST 必然
            //   撞冲突；同步补回新 eTag 后重发即可成功。
            //
            // ★ 本分支【不改任何可见状态】，只做两件内部记账：
            //   ① 回退 attempts —— 冲突不是"服务端拒绝这条意图"，不能消耗重发
            //      上限，否则连勾多条时意图会被正常时序耗尽而静默丢弃；
            //   ② 置 suppress 标记 —— 紧跟其后的 eTag 刷新同步若失败，不该把
            //      "同步失败，请重试" 糊到屏幕上：数据本身没被拒绝，只是这一轮
            //      刷新没成功，下一轮会自动重发。
            //
            //   为什么不写标签：这一轮写回【还要继续】（同步补 eTag 后重发），
            //   中间态没有值得呈现的语义。此前这里写 "同步中..." 是个 bug ——
            //   它会把标签永久停在中间态（s_last_write_result 已置回 kIdle，
            //   后续没有状态变化再触发 switch），还会让空列表进入
            //   show_empty_state("同步失败，请重试") 霸屏。
            for (size_t pi = 0; pi < s_pending_count; pi++) {
                if (s_pending[pi].submitted && s_pending[pi].attempts > 0) {
                    s_pending[pi].attempts--;
                }
            }
            s_suppress_next_sync_failure = true;
            xiaomi_note_todo_write_result_clear();
            s_last_write_result = XiaomiTodoWriteResult::kIdle;
            break;
        default:
            break;
        }
    }

    // ★ "已同步"显示 3 秒后恢复为计数（如 "7/9 完成"）
    if (s_write_success_tick != 0 &&
        (xTaskGetTickCount() - s_write_success_tick) >= pdMS_TO_TICKS(3000)) {
        s_write_success_tick = 0;
        // 手动刷新计数，不等下次 rebuild
        refresh_stats_label(-1);
    }

    // ★ 每 30 秒刷新一次 stats 标签，追加同步龄（如 "7/9 30s"）。
    //   反射屏刷新慢，不宜逐秒更新。
    if (s_write_success_tick == 0 && s_last_sync_done_tick != 0 &&
        status != XiaomiNoteSyncStatus::kSyncing &&
        (xTaskGetTickCount() - s_last_stats_refresh_tick) >= pdMS_TO_TICKS(30000)) {
        const unsigned age_s = static_cast<unsigned>(
            pdTICKS_TO_MS(xTaskGetTickCount() - s_last_sync_done_tick) / 1000);
        // >90s 不显示秒数，避免占太多空间
        refresh_stats_label(age_s < 90 ? static_cast<int>(age_s) : -1);
    }

    // ★ 勾选只暂存意图（见 pending_put 的注释），真正的提交在这里：
    //   写任务空闲 + 该条素材（eTag）可用时才发。素材要等同步重建旁路表，
    //   所以同步期间这里一直是"表非空但发不出去"，属正常等待而非失败。
    flush_pending_when_writable();

    // ★★★ 消费"新快照已发布"的跨任务刷新请求（2026-09-17，修 TLSF 池并发损坏）。
    //
    //   网络任务在 xiaomi_todo_page_on_new_snapshot() 里只置标志 + notify，
    //   真正的 show_todo_list() 在这里执行 —— 本函数运行在 ui_task 上下文，
    //   其调用链（ui_views.cpp:645，持 Lvgl_lock）保证了 LVGL 访问被串行化。
    //
    //   ★ 取后立即清零：否则每轮都重建列表（反射屏 ~1s）。
    //   ★ from_snapshot=true 跳过 kSyncing 守卫：网络任务可能在 UI 任务更新
    //     s_last_status 之前就发布了快照，两者时序不确定；而"快照已发布"本身
    //     就是数据最新的权威证明，与同步状态机无关。
    //
    //   ★ 必须 return true：本页不自己调 lv_refr_now（全文件零处调用），
    //     刷新完全靠这里的返回值上抛给 ui_views 的 refresh_now。
    //     返回 false 会让重建后的列表停在屏外（反射屏不刷新就不动）。
    bool refresh_from_snapshot = false;
    if (s_todo_refresh_requested) {
        s_todo_refresh_requested = false;
        refresh_from_snapshot = s_todo_refresh_from_snapshot;
        s_todo_refresh_from_snapshot = false;
        show_todo_list(refresh_from_snapshot);
        return true;
    }

    // ★ kFailed 也放行列表：有快照数据时它仍然有效（只是本轮同步失败）。
    //   否则"写回成功后触发的那轮同步 401"会把刚勾好的列表整屏清空。
    if (status == XiaomiNoteSyncStatus::kSuccess ||
        status == XiaomiNoteSyncStatus::kIdle ||
        (status == XiaomiNoteSyncStatus::kFailed &&
         xiaomi_note_snapshot_read().count > 0)) {
        show_todo_list(false);
    }

    return false;
}

// 一番同步发布新快照后由 xiaomi_note_state 调用。
// ★ 为什么必须在这里补发：勾选后那条 eTag 已作废，直到本轮同步重建旁路表
//   才重新可用。用户"点一下 → 等一会儿"看到的迟滞就来自这个等待窗口。
//
// ★★ 必须同时刷新列表（2026-09-16 实测修复"首次进待办显示暂无事项，
//    切走再回来才有"）。
//
//    病根：列表重建的唯一入口是 show_todo_list()，而它全项目只有
//    update_todo_page() 一个调用点，且被两道门挡住：
//      ① update_todo_page() 开头的 if (!s_screen) return;
//      ② 尾部的 status ∈ {kSuccess,kIdle,kFailed+data} 才调 show_todo_list()
//    而【首次进页】的时序恰好两头不讨好：
//      · 进页即触发同步（build_todo_page 里 set kVisibleXiaomiNotesSyncBit）
//        → 这一刻 status == kSyncing → ② 不成立，不建列表；
//      · 同步走完发布新快照 → 本回调被调用，但旧实现只 flush_pending，
//        不建列表 → 数据到位却无人渲染；
//      · 此后 status 变 kSuccess 了，但已经没有事件再唤醒
//        update_todo_page() 去做那次判断（它只在页面可见时被 tick）。
//    → 表现为屏幕上停在"加载中/暂无事项"，而 [v] 显示 snap_v=4、todo=8
//      数据齐全、last_rebuilt_v=0（列表从未建过）。
//      切走再回来会走一遍 build + 某次 update 恰好 status 已就绪，才显示出来。
//
//    为什么在这里修而不是放宽 ② 的条件：本回调是"新快照已发布"的权威信号，
//    与同步状态机无关，不受 kSyncing 影响 —— 它一触发就说明数据一定是最新的，
//    正是重建列表的最佳时机。放宽 ② 则会让同步中反复重建（反射屏每次 ~1s）。
//
//    注意 show_todo_list() 内部自己有版本守卫（snap.version 未变则早退），
//    所以这里无条件调用不会造成重复重建。
//
// ★★★ 2026-09-17 二次修复：本函数【不得直接操作 LVGL】（TLSF 池并发损坏）。
//
//    上面那段注释结尾原本写着"只做入队不阻塞，故可安全地在同步任务上下文里
//    调用" —— 但实现是【同步直调】show_todo_list()，根本没入队。这是全项目
//    唯一的跨任务直操作 LVGL 的违例（其余都是"写共享状态 + notify_ui_task"，
//    见 airkan_remote.cpp 的注释约定）。
//
//    崩溃现场（coredump 实证）：
//      · exccause 0x1d StoreProhibited，excvaddr 0x80013（垃圾小地址）
//      · pc 落在 lv_tlsf.c remove_free_block 的 `next->prev_free = prev`
//      · control=0x3c8109e8 正是 nm 查到的 s_lvgl_pool 首地址
//      · block=0x3c817490 = 池内 +27304，是池内真实块（非越池写）
//      → free-list 双向指针被写坏，块头读出垃圾指针后写入 → 崩
//      触发点 lv_mem_buf_get(400) 在 draw_bg() 里，是【受害者不是元凶】。
//
//    竞争双方：
//      A) network_sync 任务：本回调 → rebuild_todo_list() → lv_obj_del()
//         把块归还进 TLSF 池（无锁）
//      B) LVGL 任务：lv_timer_handler() → draw_bg() → lv_mem_buf_get()
//         遍历同一条 free-list（持有 lvgl_mux，但 A 根本没取锁 → 挡不住）
//
//    为什么不能就地加锁：rebuild_todo_list() 在反射屏上要 ~1s，网络任务持锁
//    1s 会掐住 lv_timer_handler() 让整屏卡死，并可能触发 lvgl_bsp.cpp 里
//    "持锁 60s 视为 stall → esp_restart()" 的健康检查。
//
//    修法：本回调只置请求标志 + 唤醒 ui_task。show_todo_list() 改由
//    update_todo_page() 消费 —— 那条路径在 ui_task 上下文中持有 Lvgl_lock。
//    flush_pending_when_writable() 保留在同步任务执行：它是纯业务逻辑
//    （只动 s_pending[] 与写回队列，不碰 LVGL），且必须在此刻执行才能
//    抓住"eTag 素材刚好就绪"的窗口。
void xiaomi_todo_page_on_new_snapshot()
{
    ++s_diag.ns_calls;
    // 纯业务逻辑，不碰 LVGL —— 保留在本任务上下文（时机敏感，不可延后）。
    flush_pending_when_writable();

    // 页面未建时不必请求：build_todo_page() 会自己走一次初始刷新。
    if (!s_screen) {
        return;
    }

    // 只请求、不执行。ui_task 会在下一轮 update_todo_page() 里持锁完成重建。
    s_todo_refresh_from_snapshot = true;
    s_todo_refresh_requested = true;
    notify_ui_task();
}

void clear_todo_page_object_refs()
{
    s_screen = nullptr;
    s_title_label = nullptr;
    s_stats_label = nullptr;
    s_empty_label = nullptr;
    s_scroll = nullptr;
    s_card_count = 0;
    s_last_status = XiaomiNoteSyncStatus::kIdle;
    s_last_snapshot_version = 0;
    s_last_write_result = XiaomiTodoWriteResult::kIdle;
    s_pending_count = 0;   // 页面销毁时丢弃未提交意图（避免指向已重建的列表）
    // 页面销毁时丢弃未消费的刷新请求 —— 新页面由 build_todo_page 自己走初始刷新，
    // 残留的请求会在重建后多刷一次（反射屏 ~1s）。
    s_todo_refresh_requested = false;
    s_todo_refresh_from_snapshot = false;
    s_selected_index = 0;
    s_detail_open = false;
    s_detail_dirty_needs_rebuild = false;  // 页面销毁，脏标记随列表一起作废
    s_detail_overlay = nullptr;
    s_detail_subject = nullptr;
    s_detail_snippet = nullptr;
    s_detail_date = nullptr;
    s_detail_hint = nullptr;
    s_detail_scroll = nullptr;
    memset(s_detail_rows, 0, sizeof(s_detail_rows));
    s_detail_sel = 0;
    s_detail_row_count = 0;
    s_detail_last_scroll = 0;
    s_detail_is_checklist = false;
    if (s_cards) memset(s_cards, 0, sizeof(TodoCardWidgets) * kMaxCards);
    if (s_visible_indices) {
        for (size_t i = 0; i < kMaxCards; i++) s_visible_indices[i] = -1;
    }
}

void move_todo_selection(int direction)
{
    // 详情打开时：上下键移动详情内的子项光标。
    if (s_detail_open) {
        move_todo_detail_selection(direction);
        return;
    }
    if (s_card_count == 0) return;
    int new_idx = s_selected_index + direction;
    if (new_idx < 0) new_idx = 0;
    if (new_idx >= static_cast<int>(s_card_count)) new_idx = static_cast<int>(s_card_count) - 1;
    if (new_idx == s_selected_index) return;
    const int prev_idx = s_selected_index;
    s_selected_index = new_idx;
    // ★ 顺序关键：先 reposition（滚动会把卡片搬到新位置），再刷样式。
    //   反过来会让反色块停在旧坐标 —— 用户看到的"高亮只亮一半"就是这么来的。
    ensure_visible(s_selected_index);
    apply_card_styles_for(prev_idx, s_selected_index);
}

// 一级界面：切换当前选中单条待办的完成态（就地改 UI，并【立即】提交写回）。
// ★ 不改快照里的 is_finish —— 快照是同步任务的产物，由下轮同步刷新；
//   这里只负责"本地立即反馈 + 提交写回"。
// 一级界面：按下 OK 后调用。
//   立即 rebuild_todo_list()：排序把已完成项沉底 + 勾线/删除线/颜色一次到位。
//   不等 show_todo_list() 的版本/同步守卫 —— 同步期间勾选会被挡住。
//   ★ 光标留在原下标（重建一律不按 id 找回，见 rebuild_todo_list 的"光标策略"）。
void toggle_selected_card_done()
{
    if (s_selected_index < 0 ||
        s_selected_index >= static_cast<int>(s_card_count) || !s_cards) {
        return;
    }
    if (!s_visible_indices) return;
    const int snap_idx = s_visible_indices[s_selected_index];
    const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
    if (snap_idx < 0 || static_cast<size_t>(snap_idx) >= snap.count || !snap.entries) {
        return;
    }
    const XiaomiNoteEntry &entry = snap.entries[snap_idx];
    if (entry.type != kNoteTypeTodo) return;  // 清单走详情，不在此切换

    // ★ 不再因素材缺失拒绝勾选 —— 只记意图，由 flush_pending_when_writable
    //   等素材就绪再发。没有旁路表条目的待办会一直挂在 pending 表里，
    //   直到同步补回素材或用户离开页面（commit_pending_writes 兜底清）。
    //   用户按下 OK 就应该看到反馈，不能被后台状态静默吞掉。
    if (!xiaomi_todo_xfer_can_write(entry.id)) {
        ESP_LOGI(kTag, "todo %s 素材暂不可用，先记意图", entry.id);
    }

    TodoCardWidgets &w = s_cards[s_selected_index];
    const bool next_done = !w.done;
    w.done = next_done;

    // ★★ 同步改快照 is_finish —— 这是 sort_todo_entries 的排序依据。
    //   不改它的话 sort 结果不变，下次同步重建会让卡片跳回原位。
    //   这是对「双缓冲前台快照」的就地 patch，不会与同步任务冲突：
    //   同步写的是 back buffer，发布时整个替换，此处的 patch 自然被覆盖。
    if (snap.entries && static_cast<size_t>(snap_idx) < snap.count) {
        const_cast<XiaomiNoteEntry &>(snap.entries[snap_idx]).is_finish =
            next_done ? 1 : 0;
    }

    // ★ 写回成功前【不提交】意图 —— 提交即触发下轮同步重建旁路表，
    //   而每次 update 都会让该条 eTag 作废（见 xiaomi_todo_xfer_invalidate_etag）。
    //   紧接着的【取消勾选】会落在 eTag 已作废的空窗里：
    //     can_write() 为假 → write_one 直接 return false → 结果 kFailed。
    //   修法：勾选只【暂存】意图 + 在途合并，由 update_todo_page 在
    //   有素材可写时提交（见 flush_pending_when_writable）。
    pending_put(entry.id, kTodoWriteWhole, next_done);

    // ★★ 立即重建列表：排序把已完成项沉底，勾线/删除线/颜色一次到位。
    //   不等 show_todo_list() —— 它有版本守卫和同步守卫，
    //   同步期间用户勾选会被挡住，卡片不跳到正确位置。
    //   rebuild_todo_list() 内部会：
    //     1. 按 pending overlay 排序（勾了的沉底）
    //     2. 重建所有卡片（样式与排序一步到位）
    //     3. 保留光标原下标 —— "勾完第 N 条，光标还在第 N 格"
    //        （重建一律不按 id 找回，见 rebuild_todo_list 内的"光标策略"）
    rebuild_todo_list();

    ESP_LOGI(kTag, "todo %s -> %d (pending + rebuild)",
             entry.id, next_done ? 1 : 0);
}

// request: -1 = OK（回车/选择），-2 = 返回。
void handle_todo_selection_request(int request)
{
    if (request == -1) {  // OK
        if (s_detail_open) {
            // 清单有子项：OK 切换选中子项的完成态；单条待办无子项，OK 关闭详情。
            if (s_detail_row_count > 0) {
                toggle_todo_detail_selection();
            } else {
                close_todo_detail();
            }
        } else if (s_card_count > 0 && s_visible_indices &&
                   s_visible_indices[s_selected_index] >= 0) {
            // 一级界面：清单进详情；单条待办直接切换完成态。
            const XiaomiNoteSnapshot snap = xiaomi_note_snapshot_read();
            const int snap_idx = s_visible_indices[s_selected_index];
            const bool is_checklist =
                (static_cast<size_t>(snap_idx) < snap.count && snap.entries &&
                 snap.entries[snap_idx].type == kNoteTypeTodoChecklist);
            if (is_checklist) {
                open_todo_detail();
            } else {
                toggle_selected_card_done();
            }
        }
    } else if (request == -2) {  // 返回：关闭详情，并【立即保存】本次改动
        if (s_detail_open) {
            close_todo_detail();
        }
        // ★ 返回 = 用户确认保存。立刻提交本页攒下的意图，不等 5 秒防抖。
        //   只提交不清表 —— 表里的意图仍要兼作 overlay 与重发依据，
        //   否则紧接着的同步会用服务端旧值把刚改的状态覆盖回去。
        flush_pending_on_leave();
    }
}

bool todo_detail_is_open()
{
    return s_detail_open;
}

// 自测后门：导出待办页的选中/布局状态（只读，无副作用）。
//
// ★ 为什么需要：move_todo_selection 有 4 个提前退出点
//   （详情打开转发 / 卡片数为 0 / 边界夹取后下标不变 / 下标越界）。
//   只看屏幕无法区分"按键没走到"和"走到了但没重绘"，
//   而这两者的修法完全不同。故把内部量直接读出来做判据。
// ★ 纯只读：不调用任何 LVGL API，不加锁，不改任何状态
//   —— 诊断代码不得扰动被诊断的系统。
void xiaomi_todo_debug_state(int *sel_index, int *card_count,
                             int *last_scroll, bool *detail_open)
{
    if (sel_index) *sel_index = s_selected_index;
    if (card_count) *card_count = static_cast<int>(s_card_count);
    if (last_scroll) *last_scroll = s_last_scroll;
    if (detail_open) *detail_open = s_detail_open;
}

// 自测后门：读版本记账 —— 判断"重建被版本守卫挡住"还是"数据本身不对"。
void xiaomi_todo_debug_version(uint32_t *last_rebuilt_version,
                               uint32_t *snap_version, int *pending_count)
{
    if (last_rebuilt_version) *last_rebuilt_version = s_last_snapshot_version;
    if (snap_version) *snap_version = xiaomi_note_snapshot_read().version;
    if (pending_count) *pending_count = static_cast<int>(s_pending_count);
}
