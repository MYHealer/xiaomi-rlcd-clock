// 小米便签页面 — 显示从 noteapi 同步的笔记列表。
#pragma once

#include <time.h>

void build_xiaomi_notes_page();
bool update_xiaomi_notes_page(const struct tm &local);
void clear_xiaomi_notes_object_refs();
// 遥控器上下键：移动选中项，到边界自动翻页
void move_notes_selection(int direction);
// 选中项请求处理：-1=确认/OK（打开或关闭详情）
void handle_notes_selection_request(int request);
// 详情浮层是否打开
bool notes_detail_is_open();
// 详情浮层滚动（direction: -1=上, 1=下）
void scroll_notes_detail(int direction);
