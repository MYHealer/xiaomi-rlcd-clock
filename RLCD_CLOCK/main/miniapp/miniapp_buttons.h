// 小应用按键列表 JSON 与按键 ID 白名单。
#pragma once

#include <cJSON.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

cJSON *MiniappButtonsJson(void);
bool MiniappButtonKnown(const char *id);

// 物理按键映射（输入任务调用）。
#define MINIAPP_BUTTON_BOOT "boot"
#define MINIAPP_BUTTON_KEY "key"

#ifdef __cplusplus
}
#endif
