// 小应用按键列表 JSON 与按键 ID 白名单实现（BOOT / KEY 两个物理键）。
#include "miniapp_buttons.h"
#include "miniapp.h"

#include <cstring>

extern "C" cJSON *MiniappButtonsJson(void)
{
    cJSON *array = cJSON_CreateArray();
    if (!array) {
        return nullptr;
    }
    struct Button {
        const char *id;
        const char *label;
    };
    const Button buttons[] = {
        {MINIAPP_BUTTON_BOOT, "BOOT"},
        {MINIAPP_BUTTON_KEY, "KEY"},
    };
    for (const Button &button : buttons) {
        cJSON *item = cJSON_CreateObject();
        if (!item) {
            continue;
        }
        cJSON_AddStringToObject(item, "id", button.id);
        cJSON_AddStringToObject(item, "label", button.label);
        cJSON *events = cJSON_Parse("[\"click\"]");
        if (events) {
            cJSON_AddItemToObject(item, "events", events);
        }
        cJSON_AddItemToArray(array, item);
    }
    return array;
}

extern "C" bool MiniappButtonKnown(const char *id)
{
    return id && (std::strcmp(id, MINIAPP_BUTTON_BOOT) == 0 ||
                  std::strcmp(id, MINIAPP_BUTTON_KEY) == 0);
}

extern "C" bool miniapp_button_known(const char *id)
{
    return MiniappButtonKnown(id);
}
