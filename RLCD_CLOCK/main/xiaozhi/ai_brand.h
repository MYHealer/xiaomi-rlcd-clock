// 语音 AI 界面品牌名。必须通过 UTF-8 源文件定义，禁止用 CMake -D 传中文：
// Windows 下 GCC 会把命令行宏按系统 ANSI 代码页(GBK)解码，导致 LVGL 显示小方块。
#pragma once

#include "sdkconfig.h"

#ifdef CONFIG_XIAOLING_AI_BACKEND
#define AI_BRAND_NAME "小聆"
#define XIAOZHI_DEFAULT_STATUS AI_BRAND_NAME "准备中"
#else
#define AI_BRAND_NAME "小智"
#define XIAOZHI_DEFAULT_STATUS AI_BRAND_NAME "准备中"
#endif
