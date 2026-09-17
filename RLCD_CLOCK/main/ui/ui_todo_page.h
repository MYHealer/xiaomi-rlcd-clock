// 待办事项页面 — 从 noteapi 同步的待办列表，墨水屏显示。
#pragma once

#include <time.h>

void build_todo_page();
bool update_todo_page(const struct tm &local);
void clear_todo_page_object_refs();
// 遥控器上下键：移动选中项，到边界自动翻页
void move_todo_selection(int direction);
// 选中项请求处理：-1=确认/OK（打开或关闭详情）
void handle_todo_selection_request(int request);
// 详情浮层是否打开
bool todo_detail_is_open();
// 一轮同步【已发布新快照】后调用（由 xiaomi_note_state 在 end_write 之后调）。
// ★ 本函数运行在【网络任务】上下文，因此【禁止直接操作 LVGL】—— 会与 LVGL 任务
//   并发读写同一 TLSF 池元数据，导致 free-list 损坏 + StoreProhibited
//   （2026-09-17 coredump 实证）。
// 实际行为：① 补发已攒下的勾选意图（纯业务逻辑，时机敏感，就地执行）；
//           ② 置刷新请求标志 + notify_ui_task()，改由 ui_task 在持有 Lvgl_lock 的
//              update_todo_page() 里执行 show_todo_list()。
void xiaomi_todo_page_on_new_snapshot();

// 自测后门：把当前 stats 标签文本拷出来（用于自动化验证显示是否正确）。
// 返回 false 表示标签还没创建。buf 至少 32 字节。
bool xiaomi_todo_stats_text(char *buf, unsigned len);

// 自测后门：导出待办页内部状态（只读，无副作用，不碰 LVGL）。
// 任一指针为 NULL 则该量不写出。用于区分"按键没走到"与"走到了但没重绘"。
void xiaomi_todo_debug_state(int *sel_index, int *card_count,
                             int *last_scroll, bool *detail_open);

// 自测后门：读版本记账 —— 区分"重建被版本守卫挡住"与"数据本身不对"。
void xiaomi_todo_debug_version(uint32_t *last_rebuilt_version,
                               uint32_t *snap_version, int *pending_count);

// 自测后门：读各入口计数与关键引用（只读，无副作用，不碰 LVGL）。
// 用于定位"首次进待办不显示列表"到底卡在哪一环：
//   build_earlyout 高 → build_todo_page 早退，骨架没建；
//   screen_ok=1 但 rebuild=0 → 骨架在，是 show_todo_list 的各守卫挡的。
// 任一指针为 NULL 则该量不写出。
void xiaomi_todo_list_diag(int *build_calls, int *build_earlyout,
                           int *list_calls, int *list_ret_ver,
                           int *list_ret_sync, int *list_rebuilt,
                           int *ns_calls, int *upd_calls,
                           int *upd_ret_noscreen, int *screen_ok,
                           int *card_count, int *last_status);
