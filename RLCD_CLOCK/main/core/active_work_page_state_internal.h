// 声明页面协调者使用的当前工作页原子写入口。
#pragma once

#include "active_work_page_state.h"

void active_work_page_store(int page);
// 设置遥控器滚动请求（+1=向下，-1=向上，0=清除）
void work_page_scroll_request_store(int direction);
// 设置选中项请求（1=向下，2=向上，-1=确认/OK，0=清除）
void work_page_selection_request_store(int value);
