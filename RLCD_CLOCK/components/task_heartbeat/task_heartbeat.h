// 关键任务心跳计数：定位“界面卡死但后台仍活着”一类问题。
// housekeeping 任务周期性打印计数；计数停止增长的任务即卡死点。
#pragma once

#include <stdint.h>

namespace task_heartbeat {

void bump_lvgl();
void bump_ui();
void bump_button();

uint32_t lvgl_count();
uint32_t ui_count();
uint32_t button_count();

} // namespace task_heartbeat
