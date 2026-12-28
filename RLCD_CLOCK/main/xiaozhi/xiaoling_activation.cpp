// 小聆 AI 后端：设备激活、Token 鉴权与绑定状态持久化。
#include "xiaoling_activation.h"

#include "app_display_config.h"
#include "app_metadata.h"
#include "internal_stack_call.h"
#include "network_http_transaction_lock.h"
#include "network_https_resources.h"
#include "network_task_guards.h"
#include "scoped_http_client.h"
#include "scoped_nvs_handle.h"
#include "xiaoling_config.h"
#include "xiaozhi_activation_storage.h"
#include "xiaozhi_binding_voice.h"
#include "xiaozhi_snapshot_state.h"

#include <cJSON.h>
#include <esp_app_desc.h>
#include <esp_chip_info.h>
#include <esp_crt_bundle.h>
#include <esp_flash.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <nvs.h>

#include <cstdio>
#include <cstring>
#include <ctime>
#include <utility>
#include <vector>

namespace {

using app_storage::ScopedNvsHandle;

constexpr const char *kTag = "Xiaoling";
constexpr uint32_t kHttpTimeoutMs = 12000;
constexpr size_t kMaxResponseBytes = 16384;
constexpr const char *kNvsNamespace = "xiaoling";
constexpr const char *kBoundKey = "bound_v1";
constexpr const char *kTokenKey = "token";
constexpr const char *kPidKey = "pid";
constexpr const char *kSidKey = "sid";
constexpr const char *kDeviceIdKey = "device_id";

constexpr const char *kActivatingStatus = "正在连接小聆服务";
constexpr const char *kBindingStatus = "请绑定设备";
constexpr const char *kReadyStatus = "等待唤醒词";
constexpr const char *kErrorStatus = "小聆服务不可用";
constexpr const char *kBoundDetail = "说出唤醒词即可开始对话";
constexpr const char *kBindingFallbackDetail = "请在小聆小程序中添加设备";
constexpr const char *kActivationFailureDetail = "稍后将自动重试";

esp_err_t response_event(esp_http_client_event_t *event)
{
    if (!event || event->event_id != HTTP_EVENT_ON_DATA || !event->user_data ||
        !event->data || event->data_len <= 0) {
        return ESP_OK;
    }
    auto *body = static_cast<std::string *>(event->user_data);
    if (body->size() >= kMaxResponseBytes) {
        return ESP_OK;
    }
    const size_t room = kMaxResponseBytes - body->size();
    const size_t copy = static_cast<size_t>(event->data_len) < room
                            ? static_cast<size_t>(event->data_len)
                            : room;
    body->append(reinterpret_cast<const char *>(event->data), copy);
    return ESP_OK;
}

struct HttpResult {
    bool transport_ok = false;
    int status = 0;
    std::string body;
};

bool perform_http_request(const char *url,
                          const char *method,
                          const std::string *body,
                          const std::vector<std::pair<std::string, std::string>> &headers,
                          bool tls,
                          HttpResult *result)
{
    if (!result || !url || !method) {
        return false;
    }
    result->body.clear();
    NetworkHttpTransactionGuard transaction(pdMS_TO_TICKS(kHttpTimeoutMs));
    if (!transaction.locked()) {
        ESP_LOGW(kTag, "小聆 HTTP 事务锁暂时不可用: %s", url);
        return false;
    }
    esp_http_client_config_t config = {};
    config.url = url;
    config.method = strcmp(method, "GET") == 0 ? HTTP_METHOD_GET : HTTP_METHOD_POST;
    config.timeout_ms = kHttpTimeoutMs;
    config.event_handler = response_event;
    config.user_data = &result->body;
    if (tls) {
        config.crt_bundle_attach = esp_crt_bundle_attach;
    }
    ScopedHttpClient client(&config);
    if (!client) {
        return false;
    }
    for (const auto &header : headers) {
        if (esp_http_client_set_header(client.get(),
                                       header.first.c_str(),
                                       header.second.c_str()) != ESP_OK) {
            return false;
        }
    }
    if (body && esp_http_client_set_post_field(client.get(),
                                               body->data(),
                                               static_cast<int>(body->size())) != ESP_OK) {
        return false;
    }
    {
        NetworkDisplayDmaGuard display_guard(true);
        result->transport_ok = esp_http_client_perform(client.get()) == ESP_OK;
    }
    result->status = esp_http_client_get_status_code(client.get());
    return result->transport_ok;
}

std::vector<std::pair<std::string, std::string>> build_common_headers(const char *device_id,
                                                                      const char *client_id,
                                                                      const char *serial,
                                                                      const char *activation_version)
{
    char user_agent[xiaoling::kFieldSize] = {};
    xiaoling::user_agent(user_agent, sizeof(user_agent));
    std::vector<std::pair<std::string, std::string>> headers = {
        {"Content-Type", "application/json"},
        {"Accept-Language", "zh-CN"},
        {"User-Agent", user_agent},
        {"Activation-Version", activation_version ? activation_version : "1"},
        {"Device-Id", device_id},
        {"Client-Id", client_id},
    };
    if (serial && serial[0] != '\0') {
        headers.emplace_back("Serial-Number", serial);
    }
    return headers;
}

bool read_json_string(const cJSON *root, const char *key, std::string *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsString(item) && item->valuestring) {
        *out = item->valuestring;
        return true;
    }
    return false;
}

std::string build_system_info_json(const char *device_id, const char *client_id)
{
    char pid[xiaoling::kFieldSize] = {};
    xiaoling::product_id(pid, sizeof(pid));
    uint32_t flash_size = 0;
    (void)esp_flash_get_size(nullptr, &flash_size);
    esp_chip_info_t chip_info = {};
    esp_chip_info(&chip_info);
    const esp_app_desc_t *app = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();
    char buffer[1024] = {};
    int len = std::snprintf(
        buffer,
        sizeof(buffer),
        "{\"version\":2,\"language\":\"zh-CN\",\"flash_size\":%lu,"
        "\"minimum_free_heap_size\":\"%lu\",\"mac_address\":\"%s\",\"uuid\":\"%s\","
        "\"chip_model_name\":\"esp32s3\",\"chip_info\":{\"model\":%d,\"cores\":%d,"
        "\"revision\":%d,\"features\":%lu},"
        "\"application\":{\"name\":\"%s\",\"version\":\"%s\",\"compile_time\":\"%sT%sZ\","
        "\"idf_version\":\"%s\"},\"ota\":{\"label\":\"%s\"},"
        "\"display\":{\"monochrome\":true,\"width\":%d,\"height\":%d},"
        "\"board\":{\"type\":\"wifi\",\"name\":\"s3-rlcd-4.2\",\"mac\":\"%s\"},"
        "\"product_id\":\"%s\"}",
        static_cast<unsigned long>(flash_size),
        static_cast<unsigned long>(esp_get_minimum_free_heap_size()),
        device_id,
        client_id,
        static_cast<int>(chip_info.model),
        static_cast<int>(chip_info.cores),
        static_cast<int>(chip_info.revision),
        static_cast<unsigned long>(chip_info.features),
        app ? app->project_name : "weather_clock",
        app ? app->version : APP_VERSION,
        app ? app->date : __DATE__,
        app ? app->time : __TIME__,
        app ? app->idf_ver : "unknown",
        running ? running->label : "ota_0",
        kDisplayWidth,
        kDisplayHeight,
        device_id,
        pid);
    return len > 0 ? std::string(buffer, static_cast<size_t>(len)) : std::string();
}

} // namespace

bool xiaoling_activation_fetch(XiaolingActivationInfo *info)
{
    if (!info) {
        return false;
    }
    *info = {};
    char pid[xiaoling::kFieldSize] = {};
    char device_id[xiaoling::kFieldSize] = {};
    char client_id[xiaoling::kFieldSize] = {};
    char serial[xiaoling::kFieldSize] = {};
    xiaoling::product_id(pid, sizeof(pid));
    xiaoling::cloud_device_id(device_id, sizeof(device_id));
    if (!xiaoling::client_id(client_id, sizeof(client_id)) ||
        pid[0] == '\0' || device_id[0] == '\0') {
        return false;
    }
    xiaoling::serial_number(serial, sizeof(serial));

    char url[384] = {};
    std::snprintf(url, sizeof(url), "https://%s/v1/xiaoling/%s/ota/",
                  xiaoling::host(), pid);
    const std::string body = build_system_info_json(device_id, client_id);
    const auto headers = build_common_headers(device_id,
                                              client_id,
                                              serial,
                                              serial[0] ? "2" : "1");
    HttpResult result;
    if (!perform_http_request(url, "POST", &body, headers, true, &result) ||
        result.status != 200 || result.body.empty()) {
        ESP_LOGW(kTag, "小聆激活信息请求失败: status=%d", result.status);
        return false;
    }
    cJSON *root = cJSON_ParseWithLength(result.body.data(), result.body.size());
    if (!root) {
        ESP_LOGW(kTag, "小聆激活信息响应不是有效 JSON");
        return false;
    }
    const cJSON *activation = cJSON_GetObjectItemCaseSensitive(root, "activation");
    if (!cJSON_IsObject(activation)) {
        activation = root;
    }
    read_json_string(activation, "message", &info->message);
    read_json_string(activation, "code", &info->code);
    read_json_string(activation, "challenge", &info->challenge);
    read_json_string(activation, "qrcode", &info->qrcode);
    cJSON_Delete(root);
    return true;
}

esp_err_t xiaoling_activation_submit(const std::string &challenge)
{
    if (challenge.empty()) {
        return ESP_ERR_INVALID_STATE;
    }
    char pid[xiaoling::kFieldSize] = {};
    char device_id[xiaoling::kFieldSize] = {};
    char client_id[xiaoling::kFieldSize] = {};
    char serial[xiaoling::kFieldSize] = {};
    xiaoling::product_id(pid, sizeof(pid));
    xiaoling::cloud_device_id(device_id, sizeof(device_id));
    if (!xiaoling::client_id(client_id, sizeof(client_id))) {
        return ESP_ERR_INVALID_STATE;
    }
    xiaoling::serial_number(serial, sizeof(serial));

    std::string hmac;
    if (!xiaoling::activation_hmac(challenge, hmac)) {
        return ESP_FAIL;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "algorithm", "hmac-sha256");
    cJSON_AddStringToObject(root, "serial_number", serial);
    cJSON_AddStringToObject(root, "challenge", challenge.c_str());
    cJSON_AddStringToObject(root, "hmac", hmac.c_str());
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) {
        return ESP_FAIL;
    }
    const std::string body(text);
    cJSON_free(text);

    char url[384] = {};
    std::snprintf(url, sizeof(url), "https://%s/v1/xiaoling/%s/ota/activate",
                  xiaoling::host(), pid);
    const auto headers = build_common_headers(device_id,
                                              client_id,
                                              serial,
                                              serial[0] ? "2" : "1");
    HttpResult result;
    if (!perform_http_request(url, "POST", &body, headers, true, &result)) {
        return ESP_FAIL;
    }
    if (result.status == 202) {
        return ESP_ERR_TIMEOUT;
    }
    if (result.status != 200) {
        ESP_LOGW(kTag, "小聆激活提交返回 HTTP %d: %.160s", result.status,
                 result.body.c_str());
        return ESP_FAIL;
    }
    return ESP_OK;
}

bool xiaoling_request_token(char *token, size_t token_len)
{
    if (!token || token_len == 0) {
        return false;
    }
    token[0] = '\0';
    char pid[xiaoling::kFieldSize] = {};
    char sid[xiaoling::kFieldSize] = {};
    char device_id[xiaoling::kFieldSize] = {};
    char client_id[xiaoling::kFieldSize] = {};
    char serial[xiaoling::kFieldSize] = {};
    xiaoling::product_id(pid, sizeof(pid));
    xiaoling::secret_id(sid, sizeof(sid));
    xiaoling::cloud_device_id(device_id, sizeof(device_id));
    if (!xiaoling::client_id(client_id, sizeof(client_id)) ||
        pid[0] == '\0' || sid[0] == '\0' || device_id[0] == '\0') {
        ESP_LOGE(kTag, "小聆鉴权参数不完整，请检查 PID/SID");
        return false;
    }
    xiaoling::serial_number(serial, sizeof(serial));
    const unsigned long long curtime =
        static_cast<unsigned long long>(std::time(nullptr));
    char checksum[33] = {};
    if (!xiaoling::token_checksum(sid, device_id, curtime, checksum, sizeof(checksum))) {
        return false;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "productId", pid);
    cJSON_AddStringToObject(root, "deviceId", device_id);
    cJSON_AddNumberToObject(root, "curtime", static_cast<double>(curtime));
    cJSON_AddStringToObject(root, "checksum", checksum);
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) {
        return false;
    }
    const std::string body(text);
    cJSON_free(text);

    char url[256] = {};
    std::snprintf(url, sizeof(url), "http://%s/v1/auth/tokens", xiaoling::host());
    const auto headers = build_common_headers(device_id,
                                              client_id,
                                              serial,
                                              "1");
    HttpResult result;
    if (!perform_http_request(url, "POST", &body, headers, false, &result) ||
        result.status < 200 || result.status >= 300 || result.body.empty()) {
        ESP_LOGW(kTag, "小聆 Token 请求失败: status=%d", result.status);
        return false;
    }
    cJSON *json = cJSON_ParseWithLength(result.body.data(), result.body.size());
    if (!json) {
        return false;
    }
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(json, "code");
    const bool auth_failed = cJSON_IsNumber(code) && code->valueint == 20104;
    const cJSON *token_item = cJSON_GetObjectItemCaseSensitive(json, "token");
    bool ok = false;
    if (cJSON_IsString(token_item) && token_item->valuestring &&
        token_item->valuestring[0] != '\0') {
        std::snprintf(token, token_len, "%s", token_item->valuestring);
        ok = true;
    }
    cJSON_Delete(json);
    if (auth_failed) {
        ESP_LOGE(kTag, "小聆云端鉴权失败: code=20104，请检查 PID/SID");
        xiaoling_invalidate_token();
    }
    return ok;
}

namespace {
bool load_activation_token_body(char *token, size_t token_len)
{
    char pid[xiaoling::kFieldSize] = {};
    char sid[xiaoling::kFieldSize] = {};
    char device_id[xiaoling::kFieldSize] = {};
    char bound_pid[xiaoling::kFieldSize] = {};
    char bound_sid[xiaoling::kFieldSize] = {};
    char bound_device_id[xiaoling::kFieldSize] = {};
    char stored_token[xiaoling::kTokenSize] = {};
    xiaoling::product_id(pid, sizeof(pid));
    xiaoling::secret_id(sid, sizeof(sid));
    xiaoling::cloud_device_id(device_id, sizeof(device_id));

    ScopedNvsHandle nvs;
    if (nvs.open(kNvsNamespace, NVS_READONLY) != ESP_OK) {
        return false;
    }
    uint8_t bound = 0;
    if (nvs_get_u8(nvs.get(), kBoundKey, &bound) != ESP_OK || bound != 1) {
        return false;
    }
    size_t len = sizeof(bound_pid);
    if (nvs_get_str(nvs.get(), kPidKey, bound_pid, &len) != ESP_OK ||
        std::strcmp(bound_pid, pid) != 0) {
        return false;
    }
    len = sizeof(bound_sid);
    if (nvs_get_str(nvs.get(), kSidKey, bound_sid, &len) != ESP_OK ||
        std::strcmp(bound_sid, sid) != 0) {
        return false;
    }
    len = sizeof(bound_device_id);
    if (nvs_get_str(nvs.get(), kDeviceIdKey, bound_device_id, &len) != ESP_OK ||
        std::strcmp(bound_device_id, device_id) != 0) {
        return false;
    }
    len = sizeof(stored_token);
    if (nvs_get_str(nvs.get(), kTokenKey, stored_token, &len) != ESP_OK ||
        stored_token[0] == '\0') {
        return false;
    }
    if (token && token_len > 0) {
        std::snprintf(token, token_len, "%s", stored_token);
    }
    return true;
}

struct LoadTokenArgs {
    char *token;
    size_t token_len;
    bool result;
};

bool load_activation_token_cb(void *raw)
{
    auto *args = static_cast<LoadTokenArgs *>(raw);
    args->result = load_activation_token_body(args->token, args->token_len);
    return args->result;
}
} // namespace

bool xiaoling_load_activation_token(char *token, size_t token_len)
{
    if (!token || token_len == 0) {
        return false;
    }
    token[0] = '\0';
    // NVS 读取会关闭 Flash cache，调用方栈可能在 PSRAM，需切到内部栈。
    LoadTokenArgs args{token, token_len, false};
    (void)internal_stack_call(load_activation_token_cb, &args);
    return args.result;
}

namespace {
bool save_activation_config_body(const char *token)
{
    char pid[xiaoling::kFieldSize] = {};
    char sid[xiaoling::kFieldSize] = {};
    char device_id[xiaoling::kFieldSize] = {};
    xiaoling::product_id(pid, sizeof(pid));
    xiaoling::secret_id(sid, sizeof(sid));
    xiaoling::cloud_device_id(device_id, sizeof(device_id));
    ScopedNvsHandle nvs;
    esp_err_t err = nvs.open(kNvsNamespace, NVS_READWRITE);
    if (err != ESP_OK) {
        return false;
    }
    bool changed = false;
    err = nvs_set_u8(nvs.get(), kBoundKey, 1);
    if (err == ESP_OK) {
        changed = true;
    }
    if (err == ESP_OK) err = nvs_set_str(nvs.get(), kPidKey, pid);
    if (err == ESP_OK) err = nvs_set_str(nvs.get(), kSidKey, sid);
    if (err == ESP_OK) err = nvs_set_str(nvs.get(), kDeviceIdKey, device_id);
    if (err == ESP_OK) err = nvs_set_str(nvs.get(), kTokenKey, token);
    if (err == ESP_OK && changed) {
        err = nvs_commit(nvs.get());
    }
    nvs.close();
    return err == ESP_OK;
}

bool clear_activation_storage_body()
{
    ScopedNvsHandle nvs;
    esp_err_t err = nvs.open(kNvsNamespace, NVS_READWRITE);
    if (err != ESP_OK) {
        return false;
    }
    err = nvs_erase_all(nvs.get());
    if (err == ESP_OK) {
        err = nvs_commit(nvs.get());
    }
    nvs.close();
    return err == ESP_OK;
}

void invalidate_token_body()
{
    ScopedNvsHandle nvs;
    if (nvs.open(kNvsNamespace, NVS_READWRITE) != ESP_OK) {
        return;
    }
    (void)nvs_erase_key(nvs.get(), kTokenKey);
    (void)nvs_commit(nvs.get());
    nvs.close();
    ESP_LOGW(kTag, "已清除小聆缓存令牌，下次将重新鉴权");
}

bool save_activation_config_cb(void *arg)
{
    return save_activation_config_body(static_cast<const char *>(arg));
}

bool clear_activation_storage_cb(void *)
{
    return clear_activation_storage_body();
}

bool invalidate_token_cb(void *)
{
    invalidate_token_body();
    return true;
}
} // namespace

bool xiaoling_save_activation_config(const char *token)
{
    if (!token || token[0] == '\0') {
        return false;
    }
    // NVS 写入会关闭 Flash cache，必须切到内部栈执行（调用方栈可能在 PSRAM）。
    return internal_stack_call(save_activation_config_cb, const_cast<char *>(token));
}

bool xiaoling_clear_activation_storage()
{
    return internal_stack_call(clear_activation_storage_cb, nullptr);
}

void xiaoling_invalidate_token()
{
    (void)internal_stack_call(invalidate_token_cb, nullptr);
}

void xiaoling_activate_or_restore_session()
{
    char token[xiaoling::kTokenSize] = {};
    if (xiaoling_load_activation_token(token, sizeof(token))) {
        xiaozhi_snapshot_set(kXiaozhiAiReady, kReadyStatus, kBoundDetail);
        return;
    }
    xiaozhi_snapshot_set(kXiaozhiAiActivating,
                         kActivatingStatus,
                         "正在请求小聆设备绑定信息");
    XiaolingActivationInfo info;
    if (!xiaoling_activation_fetch(&info)) {
        xiaozhi_snapshot_set(kXiaozhiAiError, kErrorStatus, kActivationFailureDetail);
        return;
    }
    if (!info.challenge.empty()) {
        const char *detail = info.message.empty() ? kBindingFallbackDetail : info.message.c_str();
        if (!info.code.empty()) {
            xiaozhi_snapshot_set(kXiaozhiAiBinding,
                                 kBindingStatus,
                                 detail,
                                 info.code.c_str());
            xiaozhi_announce_binding_id_once(info.code.c_str());
        }
        const esp_err_t submit_result = xiaoling_activation_submit(info.challenge);
        if (submit_result == ESP_ERR_TIMEOUT) {
            ESP_LOGI(kTag, "小聆等待用户在小程序中确认绑定");
            return;
        }
        if (submit_result != ESP_OK) {
            xiaozhi_snapshot_set(kXiaozhiAiError, kErrorStatus, kActivationFailureDetail);
            return;
        }
        ESP_LOGI(kTag, "小聆设备绑定成功");
    }
    if (!xiaoling_request_token(token, sizeof(token)) ||
        !xiaoling_save_activation_config(token)) {
        xiaozhi_snapshot_set(kXiaozhiAiError, kErrorStatus, kActivationFailureDetail);
        return;
    }
    xiaozhi_snapshot_set(kXiaozhiAiReady, kReadyStatus, kBoundDetail);
    ESP_LOGI(kTag, "小聆设备已就绪");
}
