// 小聆 AI 后端：WebSocket 连接、全双工会话启动与打断控制。
#include "xiaoling_ws.h"

#include "app_metadata.h"
#include "app_tick_time.h"
#include "xiaoling_activation.h"
#include "xiaoling_config.h"
#include "xiaoling_protocol.h"
#include "xiaozhi_websocket_session.h"

#include <cJSON.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_transport.h>
#include <esp_transport_ws.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

constexpr const char *kTag = "Xiaoling";
constexpr const char *kActionConnected = "connected";
constexpr const char *kActionStarted = "started";

std::string json_to_string(cJSON *root)
{
    char *text = cJSON_PrintUnformatted(root);
    std::string result = text ? text : "";
    cJSON_free(text);
    return result;
}

const char *json_string(const cJSON *root, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsString(item) ? item->valuestring : nullptr;
}

std::string build_interaction_url()
{
    cJSON *params = cJSON_CreateObject();
    if (!params) {
        return {};
    }
    cJSON_AddStringToObject(params, "scene", "main");
    cJSON_AddBoolToObject(params, "mcp", true);
    cJSON_AddStringToObject(params, "tool_protocol_version", "v2");
    cJSON_AddStringToObject(params, "type", "fullduplex");
    cJSON *firmware = cJSON_AddObjectToObject(params, "firmware_info");
    if (firmware) {
        cJSON_AddStringToObject(firmware, "type", "esp32");
        cJSON_AddStringToObject(firmware, "version", APP_VERSION);
    }
    const std::string params_json = json_to_string(params);
    cJSON_Delete(params);
    std::string encoded;
    if (!xiaoling::base64_encode(reinterpret_cast<const uint8_t *>(params_json.data()),
                                 params_json.size(),
                                 encoded)) {
        return {};
    }
    return std::string("ws://") + xiaoling::host() + "/v1/interaction?param=" + encoded;
}

std::string build_start_message(const char *rid)
{
    char device_id[xiaoling::kFieldSize] = {};
    xiaoling::cloud_device_id(device_id, sizeof(device_id));
    cJSON *root = cJSON_CreateObject();
    cJSON *params = root ? cJSON_AddObjectToObject(root, "params") : nullptr;
    if (!root || !params) {
        cJSON_Delete(root);
        return {};
    }
    cJSON_AddStringToObject(root, "action", "start");
    cJSON_AddStringToObject(params, "fullduplex", "1");
    cJSON_AddStringToObject(params, "fullduplex_timeout", "30");
    cJSON_AddStringToObject(params, "data_type", "audio");
    cJSON_AddStringToObject(params, "aue", "opus-wb");

    cJSON *features = cJSON_AddArrayToObject(params, "features");
    if (features) {
        cJSON_AddItemToArray(features, cJSON_CreateString("nlu"));
        cJSON_AddItemToArray(features, cJSON_CreateString("tts"));
    }
    cJSON *nlu = cJSON_AddObjectToObject(params, "nlu_properties");
    cJSON *custom = nlu ? cJSON_AddObjectToObject(nlu, "custom") : nullptr;
    if (nlu) {
        cJSON_AddStringToObject(nlu, "sn", device_id);
        cJSON *abilities = cJSON_AddArrayToObject(nlu, "abilities");
        cJSON *ability = abilities ? cJSON_CreateObject() : nullptr;
        if (ability) {
            cJSON_AddStringToObject(ability, "name", "event");
            cJSON *intents = cJSON_AddArrayToObject(ability, "intents");
            if (intents) {
                cJSON_AddItemToArray(intents, cJSON_CreateString("reply_interrupted"));
            }
            cJSON_AddItemToArray(abilities, ability);
        } else {
            cJSON_Delete(ability);
        }
    }
    if (custom) {
        cJSON_AddStringToObject(custom, "rid", rid);
    }
    cJSON *asr = cJSON_AddObjectToObject(params, "asr_properties");
    if (asr) {
        cJSON_AddStringToObject(asr, "audio_gain", "3.0");
    }
    const std::string message = json_to_string(root);
    cJSON_Delete(root);
    return message;
}

bool send_text(xiaozhi_websocket::WebsocketSession *session, const std::string &text)
{
    return xiaozhi_websocket::websocket_send_text(session, text.c_str());
}

bool wait_for_action(xiaozhi_websocket::WebsocketSession *session,
                     char *buffer,
                     size_t capacity,
                     const char *expected_action,
                     const char *expected_rid)
{
    const TickType_t deadline = xTaskGetTickCount() +
                                pdMS_TO_TICKS(xiaozhi_websocket::kTimeoutMs);
    while (app_tick_deadline_pending(xTaskGetTickCount(), deadline)) {
        const int received = esp_transport_read(session->socket, buffer, capacity, 250);
        if (received <= 0) {
            continue;
        }
        if (esp_transport_ws_get_read_opcode(session->socket) !=
            WS_TRANSPORT_OPCODES_TEXT) {
            continue;
        }
        cJSON *root = cJSON_ParseWithLength(buffer, static_cast<size_t>(received));
        if (!root) {
            continue;
        }
        const char *action = json_string(root, "action");
        const char *rid = json_string(root, "rid");
        const bool match = action && strcmp(action, expected_action) == 0 &&
                           (!expected_rid || (rid && strcmp(rid, expected_rid) == 0));
        cJSON_Delete(root);
        if (match) {
            return true;
        }
        // started / result / finish 等会话消息交由协议层同步处理，避免丢失字幕与 MCP。
        (void)xiaoling_handle_incoming_text_frame(session,
                                                  buffer,
                                                  capacity,
                                                  static_cast<size_t>(received));
    }
    ESP_LOGW(kTag, "等待小聆 %s 超时", expected_action);
    return false;
}

} // namespace

bool xiaoling_ws_open(xiaozhi_websocket::WebsocketSession *session, const char *token)
{
    if (!session || !token || token[0] == '\0') {
        ESP_LOGW(kTag, "小聆链路参数无效: session=%d token_len=%u",
                 session ? 1 : 0,
                 token ? static_cast<unsigned>(strlen(token)) : 0);
        return false;
    }
    const std::string url = build_interaction_url();
    if (url.empty()) {
        ESP_LOGW(kTag, "小聆交互 URL 构建失败");
        return false;
    }
    char device_id[xiaoling::kFieldSize] = {};
    char client_id[xiaoling::kFieldSize] = {};
    xiaoling::cloud_device_id(device_id, sizeof(device_id));
    if (!xiaoling::client_id(client_id, sizeof(client_id))) {
        ESP_LOGW(kTag, "小聆 Client-Id 获取失败");
        return false;
    }
    ESP_LOGI(kTag, "连接小聆 WebSocket: %s", xiaoling::host());
    if (!open_xiaoling_websocket(session, url.c_str(), token, device_id, client_id)) {
        return false;
    }
    char buffer[2048] = {};
    if (!wait_for_action(session, buffer, sizeof(buffer), kActionConnected, nullptr)) {
        xiaozhi_websocket::close_websocket(session);
        return false;
    }
    ESP_LOGI(kTag, "小聆协议链路已就绪");
    return true;
}

bool xiaoling_send_start_session(xiaozhi_websocket::WebsocketSession *session)
{
    if (!session || !session->socket) {
        return false;
    }
    uint32_t random_id = esp_random();
    if (random_id == 0) {
        random_id = 1;
    }
    std::snprintf(session->session_id,
                  sizeof(session->session_id),
                  "%lu",
                  static_cast<unsigned long>(random_id));
    const std::string message = build_start_message(session->session_id);
    if (message.empty() || !send_text(session, message)) {
        session->session_id[0] = '\0';
        return false;
    }
    ESP_LOGI(kTag, "小聆已发送全双工 start: rid=%s", session->session_id);
    return true;
}

bool xiaoling_start_voice_session(xiaozhi_websocket::WebsocketSession *session,
                                  char *buffer,
                                  size_t buffer_capacity)
{
    if (!session || !buffer || buffer_capacity == 0 ||
        !xiaoling_send_start_session(session)) {
        return false;
    }
    char rid[sizeof(session->session_id)] = {};
    std::snprintf(rid, sizeof(rid), "%s", session->session_id);
    if (!wait_for_action(session, buffer, buffer_capacity, kActionStarted, rid)) {
        return false;
    }
    ESP_LOGI(kTag, "小聆语音会话已启动: rid=%s", rid);
    return true;
}

bool xiaoling_send_abort_and_restart(xiaozhi_websocket::WebsocketSession *session,
                                     char *buffer,
                                     size_t buffer_capacity)
{
    if (!session || !session->socket) {
        return false;
    }
    cJSON *root = cJSON_CreateObject();
    if (root) {
        cJSON_AddStringToObject(root, "action", "event");
        cJSON *params = cJSON_AddObjectToObject(root, "params");
        if (params) {
            cJSON_AddStringToObject(params, "event_name", "reply_interrupted");
            cJSON *payload = cJSON_AddObjectToObject(params, "payload");
            if (payload) {
                cJSON_AddStringToObject(payload, "sid", session->session_id);
            }
        }
        const std::string event_message = json_to_string(root);
        cJSON_Delete(root);
        (void)send_text(session, event_message);
    }
    (void)send_text(session, "{\"action\":\"cancel\"}");
    xiaoling_tts_url_stop();
    return xiaoling_start_voice_session(session, buffer, buffer_capacity);
}
