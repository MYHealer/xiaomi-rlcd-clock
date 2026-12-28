// 小聆 AI 后端：设备身份、应用凭据与编解码工具函数实现。
#include "xiaoling_config.h"

#include "app_metadata.h"
#include "internal_stack_call.h"
#include "scoped_nvs_handle.h"
#include "xiaozhi_activation_client.h"
#include "xiaozhi_activation_storage.h"

#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <nvs.h>

#ifdef SOC_HMAC_SUPPORTED
#include <esp_hmac.h>
#endif
#include <mbedtls/base64.h>
#include <mbedtls/md.h>
#include <mbedtls/md5.h>

#include <cstdio>
#include <cstring>

namespace xiaoling {
namespace {

using app_storage::ScopedNvsHandle;

constexpr const char *kTag = "Xiaoling";
constexpr const char *kGlobalProductId =
    "ef22350d-6863-4814-8ed8-47c5b0c514a6";
constexpr const char *kGlobalSecretId =
    "47b04b35-ccb6-4c08-9735-201cf22eb39b";

bool read_user_nvs_string(const char *key, char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return false;
    }
    out[0] = '\0';
    ScopedNvsHandle nvs;
    if (nvs.open("user", NVS_READONLY) != ESP_OK) {
        return false;
    }
    size_t len = out_len;
    if (nvs_get_str(nvs.get(), key, out, &len) != ESP_OK || out[0] == '\0') {
        out[0] = '\0';
        return false;
    }
    return true;
}

void resolve_identity(const char *nvs_key,
                      const char *configured,
                      const char *fallback,
                      char *out,
                      size_t out_len)
{
    if (!out || out_len == 0) {
        return;
    }
    if (read_user_nvs_string(nvs_key, out, out_len)) {
        return;
    }
    const char *source = (configured && configured[0] != '\0') ? configured : fallback;
    std::snprintf(out, out_len, "%s", source ? source : "");
}

struct IdentityArgs {
    const char *key;
    const char *configured;
    const char *fallback;
    char *out;
    size_t out_len;
};

bool resolve_identity_cb(void *raw)
{
    auto *args = static_cast<IdentityArgs *>(raw);
    char tmp[xiaoling::kFieldSize] = {};
    resolve_identity(args->key,
                     args->configured,
                     args->fallback,
                     tmp,
                     sizeof(tmp));
    if (args->out && args->out_len > 0) {
        std::snprintf(args->out, args->out_len, "%s", tmp);
    }
    return true;
}

bool cloud_device_id_cb(void *raw)
{
    auto *args = static_cast<IdentityArgs *>(raw);
    char mac[kXiaozhiDeviceIdSize] = {};
    char tmp[xiaoling::kFieldSize] = {};
    if (!read_user_nvs_string("device_id", tmp, sizeof(tmp))) {
        xiaozhi_format_device_id(mac, sizeof(mac));
        size_t pos = 0;
        for (size_t i = 0; mac[i] != '\0' && pos + 1 < sizeof(tmp); ++i) {
            if (mac[i] != ':') {
                tmp[pos++] = mac[i];
            }
        }
        tmp[pos] = '\0';
    }
    if (args->out && args->out_len > 0) {
        std::snprintf(args->out, args->out_len, "%s", tmp);
    }
    return true;
}

bool client_id_cb(void *raw)
{
    auto *args = static_cast<IdentityArgs *>(raw);
    char tmp[xiaoling::kFieldSize] = {};
    const bool ok = xiaozhi_load_or_create_client_id(tmp, sizeof(tmp));
    if (args->out && args->out_len > 0) {
        std::snprintf(args->out, args->out_len, "%s", tmp);
    }
    return ok;
}

} // namespace

const char *host()
{
    return CONFIG_XIAOLING_HOST;
}

void product_id(char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return;
    }
    // NVS 读取会短暂关闭 Flash cache，调用方可能在 PSRAM 栈上，需切到内部栈。
    IdentityArgs args{"pid", CONFIG_XIAOLING_PRODUCT_ID, kGlobalProductId, out, out_len};
    internal_stack_call(resolve_identity_cb, &args);
}

void secret_id(char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return;
    }
    IdentityArgs args{"sid", CONFIG_XIAOLING_SECRET_ID, kGlobalSecretId, out, out_len};
    internal_stack_call(resolve_identity_cb, &args);
}

void cloud_device_id(char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return;
    }
    IdentityArgs args{nullptr, nullptr, nullptr, out, out_len};
    internal_stack_call(cloud_device_id_cb, &args);
}

bool client_id(char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return false;
    }
    IdentityArgs args{nullptr, nullptr, nullptr, out, out_len};
    return internal_stack_call(client_id_cb, &args);
}

void serial_number(char *out, size_t out_len)
{
    if (out && out_len > 0) {
        out[0] = '\0';
    }
}

void user_agent(char *out, size_t out_len)
{
    const esp_app_desc_t *app = esp_app_get_description();
    std::snprintf(out,
                  out_len,
                  "s3-rlcd-4.2/%s",
                  app ? app->version : APP_VERSION);
}

bool base64_encode(const uint8_t *input, size_t input_len, std::string &output)
{
    if (!input || input_len == 0) {
        output.clear();
        return false;
    }
    // 目标缓冲为 0 时 mbedtls 返回 BUFFER_TOO_SMALL 并填出所需长度，
    // 这不是失败；只有其它错误或长度无效才算失败。
    size_t out_len = 0;
    const int probe_rc = mbedtls_base64_encode(nullptr, 0, &out_len, input, input_len);
    if (probe_rc != 0 && probe_rc != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL) {
        output.clear();
        return false;
    }
    if (out_len == 0) {
        output.clear();
        return false;
    }
    output.resize(out_len);
    size_t written = 0;
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char *>(&output[0]),
                              output.size(),
                              &written,
                              input,
                              input_len) != 0) {
        output.clear();
        return false;
    }
    output.resize(written);
    return true;
}

bool base64_decode(const char *input, std::string &output)
{
    output.clear();
    if (!input || input[0] == '\0') {
        return false;
    }
    size_t out_len = 0;
    const int probe_rc = mbedtls_base64_decode(
        nullptr, 0, &out_len,
        reinterpret_cast<const unsigned char *>(input),
        std::strlen(input));
    if (probe_rc != 0 && probe_rc != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL) {
        return false;
    }
    output.resize(out_len + 1);
    size_t written = 0;
    if (mbedtls_base64_decode(reinterpret_cast<unsigned char *>(&output[0]),
                              output.size(),
                              &written,
                              reinterpret_cast<const unsigned char *>(input),
                              std::strlen(input)) != 0) {
        output.clear();
        return false;
    }
    output.resize(written);
    return !output.empty() && output.find('\0') == std::string::npos;
}

bool token_checksum(const char *secret,
                    const char *device_id,
                    unsigned long long curtime,
                    char *out,
                    size_t out_len)
{
    if (!secret || !device_id || !out || out_len < 33) {
        return false;
    }
    char payload[512] = {};
    int len = std::snprintf(payload, sizeof(payload), "%s%s%llu", secret, device_id, curtime);
    if (len <= 0 || static_cast<size_t>(len) >= sizeof(payload)) {
        return false;
    }
    unsigned char digest[16] = {};
    mbedtls_md5(reinterpret_cast<const unsigned char *>(payload),
                static_cast<size_t>(len),
                digest);
    for (size_t i = 0; i < sizeof(digest); ++i) {
        std::snprintf(out + i * 2, 3, "%02x", digest[i]);
    }
    return true;
}

bool activation_hmac(const std::string &challenge, std::string &out)
{
    out.clear();
    if (challenge.empty()) {
        return false;
    }
    unsigned char digest[32] = {};
    bool computed = false;
#ifdef SOC_HMAC_SUPPORTED
    const esp_err_t err = esp_hmac_calculate(
        HMAC_KEY0,
        reinterpret_cast<const uint8_t *>(challenge.data()),
        challenge.size(),
        digest);
    if (err == ESP_OK) {
        computed = true;
    } else {
        ESP_LOGW(kTag, "esp_hmac unavailable (%s), falling back to secret-derived HMAC",
                 esp_err_to_name(err));
    }
#endif
    if (!computed) {
        char sid[kFieldSize] = {};
        secret_id(sid, sizeof(sid));
        if (sid[0] == '\0') {
            return false;
        }
        const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
        if (!info ||
            mbedtls_md_hmac(info,
                            reinterpret_cast<const unsigned char *>(sid),
                            std::strlen(sid),
                            reinterpret_cast<const unsigned char *>(challenge.data()),
                            challenge.size(),
                            digest) != 0) {
            return false;
        }
    }
    char hex[65] = {};
    for (size_t i = 0; i < sizeof(digest); ++i) {
        std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
    }
    out = hex;
    return true;
}

} // namespace xiaoling
