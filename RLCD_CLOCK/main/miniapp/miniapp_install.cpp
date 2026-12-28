// 小应用安装：从云端 URL 下载 Lua 源码，校验长度与 MD5 后交给运行时执行。
#include "miniapp.h"

#include "network_https_resources.h"

#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <mbedtls/md5.h>

#include <cstdio>
#include <cstring>

namespace {

constexpr const char *kTag = "miniapp";
constexpr int kHttpTimeoutMs = 15000;

bool md5_matches(const char *source, size_t size, const char *expected_hex)
{
    unsigned char digest[16] = {};
    mbedtls_md5(reinterpret_cast<const unsigned char *>(source), size, digest);
    char hex[33] = {};
    for (size_t i = 0; i < sizeof(digest); ++i) {
        std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
    }
    return std::strcmp(hex, expected_hex) == 0;
}

} // namespace

bool miniapp_install_from_url(const char *id,
                              const char *version,
                              const char *name,
                              const char *url,
                              uint32_t size,
                              const char *hash,
                              char *error,
                              size_t error_size)
{
    auto set_error = [error, error_size](const char *text) {
        if (error && error_size) {
            std::snprintf(error, error_size, "%s", text ? text : "miniapp install failed");
        }
    };
    if (!id || !version || !name || !url || !hash || id[0] == '\0' || version[0] == '\0' ||
        name[0] == '\0' || hash[0] == '\0' || size == 0 || size > MINIAPP_SOURCE_MAX ||
        (std::strncmp(url, "http://", 7) != 0 && std::strncmp(url, "https://", 8) != 0)) {
        set_error("invalid miniapp package arguments");
        return false;
    }
    if (miniapp_init() != 0) {
        set_error("miniapp runtime unavailable");
        return false;
    }
    if (!miniapp_install_begin()) {
        set_error("miniapp unavailable or install in progress");
        return false;
    }

    miniapp_package_t package = {};
    std::snprintf(package.id, sizeof(package.id), "%s", id);
    std::snprintf(package.version, sizeof(package.version), "%s", version);
    std::snprintf(package.name, sizeof(package.name), "%s", name);
    std::snprintf(package.hash, sizeof(package.hash), "%s", hash);
    package.size = size;

    if (miniapp_matches(&package)) {
        miniapp_install_end();
        set_error("miniapp already running");
        return true;
    }

    NetworkDisplayDmaGuard display_guard(true);
    char *source = static_cast<char *>(
        heap_caps_malloc(static_cast<size_t>(size) + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!source) {
        miniapp_install_end();
        set_error("not enough memory for source download");
        return false;
    }

    esp_http_client_config_t config = {};
    config.url = url;
    config.timeout_ms = kHttpTimeoutMs;
    config.disable_auto_redirect = true;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    bool ok = false;
    if (!client) {
        set_error("source download init failed");
    } else if (esp_http_client_open(client, 0) != ESP_OK) {
        set_error("source download failed");
    } else {
        const int64_t content_length = esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        if (status != 200 || (content_length > 0 && content_length != static_cast<int64_t>(size))) {
            ESP_LOGW(kTag, "miniapp source http status=%d length=%lld expected=%u", status,
                     static_cast<long long>(content_length), static_cast<unsigned>(size));
            set_error("source length or HTTP status mismatch");
        } else {
            size_t read_total = 0;
            bool read_error = false;
            while (read_total < size) {
                const int n = esp_http_client_read(client,
                                                   source + read_total,
                                                   static_cast<int>(size - read_total));
                if (n <= 0) {
                    if (n < 0 || !esp_http_client_is_complete_data_received(client)) {
                        read_error = true;
                    }
                    break;
                }
                read_total += static_cast<size_t>(n);
            }
            if (read_error || read_total != size) {
                set_error("source download interrupted");
            } else if (!md5_matches(source, size, hash)) {
                set_error("source MD5 mismatch");
            } else {
                source[size] = '\0';
                char install_error[128] = {};
                if (miniapp_install(&package, source, install_error, sizeof(install_error)) == 0) {
                    ok = true;
                    ESP_LOGI(kTag, "miniapp installed and started: id=%s name=%s",
                             package.id, package.name);
                } else {
                    set_error(install_error[0] ? install_error : "miniapp startup failed");
                }
            }
        }
    }
    if (client) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    heap_caps_free(source);
    miniapp_install_end();
    return ok;
}
