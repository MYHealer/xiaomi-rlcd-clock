// 小聆小应用在 RLCD 时钟上的平台适配：能力上报、时间与无音频桩。
#include "miniapp.h"
#include "miniapp_platform.h"
#include "miniapp_buttons.h"
#include "miniapp_store.h"

#include "app_display_config.h"
#include "app_metadata.h"

#include <cJSON.h>
#include <esp_app_desc.h>
#include <esp_timer.h>

#include <cstring>
#include <ctime>
#include <sys/time.h>
#include <time.h>

extern "C" {

int miniapp_screen_width(void)
{
    return kDisplayWidth;
}

int miniapp_screen_height(void)
{
    return kDisplayHeight;
}

bool miniapp_has_screen(void)
{
    return true;
}

bool miniapp_has_speaker(void)
{
    // 小应用暂不接管扬声器；语音对话仍由小聆会话负责。
    return false;
}

bool miniapp_has_led(void)
{
    return false;
}

cJSON *miniapp_capabilities(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return nullptr;
    }
    cJSON_AddNumberToObject(root, "schema_version", 2);
    cJSON *firmware = cJSON_AddObjectToObject(root, "firmware_info");
    if (firmware) {
        cJSON_AddStringToObject(firmware, "type", "esp32");
        const esp_app_desc_t *app = esp_app_get_description();
        cJSON_AddStringToObject(firmware, "version", app ? app->version : APP_VERSION);
    }

    cJSON *hardware = cJSON_AddObjectToObject(root, "hardware");
    if (hardware) {
        cJSON_AddBoolToObject(hardware, "network", true);
        cJSON *display = cJSON_AddObjectToObject(hardware, "display");
        if (display) {
            cJSON_AddBoolToObject(display, "supported", true);
            cJSON_AddNumberToObject(display, "width_px", kDisplayWidth);
            cJSON_AddNumberToObject(display, "height_px", kDisplayHeight);
            cJSON_AddStringToObject(display, "shape", "rectangle");
            cJSON_AddBoolToObject(display, "monochrome", true);
        }
        cJSON *input = cJSON_AddObjectToObject(hardware, "input");
        if (input) {
            cJSON_AddItemToObject(input, "buttons", MiniappButtonsJson());
        }
        cJSON *audio = cJSON_AddObjectToObject(hardware, "audio");
        if (audio) {
            cJSON_AddBoolToObject(audio, "speaker", false);
            cJSON_AddBoolToObject(audio, "microphone", false);
        }
        cJSON *lighting = cJSON_AddObjectToObject(hardware, "lighting");
        if (lighting) {
            cJSON_AddItemToObject(lighting, "leds", cJSON_CreateArray());
        }
    }

    cJSON *runtime = cJSON_AddObjectToObject(root, "runtime");
    cJSON *sdk = runtime ? cJSON_AddObjectToObject(runtime, "lua_sdk") : nullptr;
    if (!sdk) {
        cJSON_Delete(root);
        return nullptr;
    }
    cJSON_AddNumberToObject(sdk, "version", MINIAPP_API_VERSION);
    cJSON_AddNumberToObject(sdk, "source_max_bytes", MINIAPP_SOURCE_MAX);
    cJSON_AddBoolToObject(sdk, "retained_source", miniapp_store_supported());
    cJSON_AddNumberToObject(sdk, "heap_max_bytes", MINIAPP_LUA_HEAP_LIMIT);
    cJSON *graphics = cJSON_AddObjectToObject(sdk, "graphics");
    if (graphics) {
        cJSON_AddNumberToObject(graphics, "max_shapes", MINIAPP_MAX_SHAPES);
        cJSON_AddNumberToObject(graphics, "max_texts", MINIAPP_MAX_TEXTS);
        cJSON_AddNumberToObject(graphics, "text_max_bytes", MINIAPP_TEXT_MAX);
    }
    cJSON *storage = cJSON_AddObjectToObject(sdk, "storage");
    if (storage) {
        cJSON_AddNumberToObject(storage, "max_bytes", 1024);
        cJSON_AddNumberToObject(storage, "max_apps", 4);
        cJSON_AddNumberToObject(storage, "default_ttl_seconds", 604800);
        cJSON_AddNumberToObject(storage, "max_ttl_seconds", 2592000);
        cJSON_AddNumberToObject(storage, "write_interval_ms", 10000);
    }
    return root;
}

bool miniapp_platform_busy(void)
{
    return false;
}

bool miniapp_platform_alarm(void)
{
    return false;
}

bool miniapp_platform_can_reopen(void)
{
    return true;
}

void miniapp_platform_mode_changed(bool active)
{
    (void)active;
}

void miniapp_platform_interrupt(void)
{
}

bool miniapp_platform_tts_claim(uint32_t id)
{
    (void)id;
    return false;
}

void miniapp_platform_tts_cancel(uint32_t id)
{
    (void)id;
}

void miniapp_platform_tts_release(uint32_t id)
{
    (void)id;
}

void miniapp_platform_tts(const char *text, uint32_t id, const char **result, const char **error)
{
    (void)text;
    (void)id;
    if (result) {
        *result = "failed";
    }
    if (error) {
        *error = "speaker unavailable in miniapp";
    }
}

void miniapp_platform_sound(const miniapp_score_t *score, bool loop, uint16_t hz, uint16_t ms,
                            uint32_t generation, const volatile uint32_t *current,
                            const volatile bool *paused)
{
    (void)score;
    (void)loop;
    (void)hz;
    (void)ms;
    (void)generation;
    (void)current;
    (void)paused;
}

bool miniapp_time_valid(void)
{
    return time(nullptr) > 1700000000;
}

int miniapp_get_time(struct timeval *tv)
{
    if (!tv) {
        return -1;
    }
    return gettimeofday(tv, nullptr);
}

int miniapp_localtime(struct tm *tm_out)
{
    if (!tm_out) {
        return -1;
    }
    const time_t now = time(nullptr);
    return localtime_r(&now, tm_out) ? 0 : -1;
}

int miniapp_utc_offset(void)
{
    const time_t now = time(nullptr);
    struct tm local = {};
    struct tm utc = {};
    if (!localtime_r(&now, &local) || !gmtime_r(&now, &utc)) {
        return 0;
    }
    int offset = (local.tm_hour - utc.tm_hour) * 3600 +
                 (local.tm_min - utc.tm_min) * 60 +
                 (local.tm_sec - utc.tm_sec);
    offset += (local.tm_yday - utc.tm_yday) * 86400;
    return offset;
}

void miniapp_led_on(void)
{
}

void miniapp_led_off(void)
{
}

void miniapp_led_blink(uint32_t on, uint32_t off)
{
    (void)on;
    (void)off;
}

} // extern "C"
