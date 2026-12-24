// 提供跨任务共享的当前工作页原子只读接口。
#pragma once

int active_work_page_load();

// 遥控器滚动请求：读取并清除（0=无请求，+1=向下，-1=向上）
int work_page_scroll_request_consume();

// 选中项请求：读取并清除（0=无请求，1=向下，2=向上，-1=确认/OK，-2=关闭详情）
int work_page_selection_request_consume();
