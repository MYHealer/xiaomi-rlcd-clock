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
// 用途：① 把已攒下的勾选意图在素材就绪时补发；② 重建列表让写回结果落到屏上。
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
