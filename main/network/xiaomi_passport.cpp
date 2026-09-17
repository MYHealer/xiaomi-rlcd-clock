// 小米 Passport 认证实现 — 登录 + 2FA + Token 交换。
#include "xiaomi_passport.h"
#include "xiaomi_note_crypto.h"

#include "app_metadata.h"
#include "network_json_root.h"
#include "scoped_heap_buffer.h"
#include "scoped_http_client.h"

#include "cJSON.h"
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "mbedtls/md5.h"

#include <string.h>

using namespace xiaomi_note_crypto;

namespace {
constexpr char kTag[] = "xiaomi_pass";

constexpr char kLoginUrl[] =
    "https://account.xiaomi.com/pass/serviceLoginAuth2";
constexpr char kServiceLoginUrl[] =
    "https://account.xiaomi.com/pass/serviceLogin";
constexpr char kIdentityListUrl[] =
    "https://account.xiaomi.com/identity/list";
constexpr char kSendPhoneTicketUrl[] =
    "https://account.xiaomi.com/identity/auth/sendPhoneTicket";
constexpr char kSendEmailTicketUrl[] =
    "https://account.xiaomi.com/identity/auth/sendEmailTicket";
constexpr char kVerifyPhoneUrl[] =
    "https://account.xiaomi.com/identity/auth/verifyPhone";
constexpr char kVerifyEmailUrl[] =
    "https://account.xiaomi.com/identity/auth/verifyEmail";

constexpr char kAndroidUA[] =
    "Dalvik/2.1.0 (Linux; U; Android 16; Pixel 9 Build/BP22.250325.006)";
constexpr char kPcUA[] =
    "APP/Xiaomi miclaw APPV/0.0.1-beta.114 Chrome/144.0.7559.111";

constexpr size_t kResponseBufSize = 16384;
constexpr size_t kBodyBufSize = 2048;

// Persistent login state for 2FA flow
XiaomiPassportResult s_login_result;
char s_login_user[128] = {};
char s_login_hash[64] = {};
bool s_login_pending = false;

void md5_hex(const char *input, char output[33])
{
    uint8_t digest[16];
    mbedtls_md5(reinterpret_cast<const uint8_t *>(input), strlen(input), digest);
    for (int i = 0; i < 16; i++) {
        snprintf(output + i * 2, 3, "%02X", digest[i]);
    }
    output[32] = '\0';
}

// Extract Set-Cookie value for a specific cookie name.
bool extract_cookie(const char *headers, const char *name,
                    char *out, size_t out_size)
{
    if (!headers || !name || !out) return false;
    size_t name_len = strlen(name);
    const char *p = headers;
    while ((p = strstr(p, "Set-Cookie:")) != nullptr) {
        p += 11;
        while (*p == ' ') p++;
        if (strncmp(p, name, name_len) == 0 && p[name_len] == '=') {
            p += name_len + 1;
            size_t i = 0;
            while (*p && *p != ';' && *p != '\r' && *p != '\n' && i < out_size - 1) {
                out[i++] = *p++;
            }
            out[i] = '\0';
            return true;
        }
    }
    return false;
}

// Perform an HTTP POST with form body. Returns response body.
// headers_out (if non-null) receives the response headers.
size_t http_post_form(const char *url, const char *body,
                      const char *cookie, const char *user_agent,
                      char *resp_buf, size_t resp_size,
                      char *headers_buf, size_t headers_size)
{
    esp_http_client_config_t config = {};
    config.url = url;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.timeout_ms = 20000;
    config.buffer_size = 4096;

    ScopedHttpClient client(&config);
    if (!client) return 0;

    esp_http_client_set_method(client.get(), HTTP_METHOD_POST);
    esp_http_client_set_header(client.get(), "Content-Type",
                               "application/x-www-form-urlencoded");
    esp_http_client_set_header(client.get(), "User-Agent",
                               user_agent ? user_agent : kAndroidUA);
    if (cookie && cookie[0]) {
        esp_http_client_set_header(client.get(), "Cookie", cookie);
    }

    esp_err_t err = esp_http_client_open(client.get(), strlen(body));
    if (err != ESP_OK) return 0;
    esp_http_client_write(client.get(), body, strlen(body));

    int content_length = esp_http_client_fetch_headers(client.get());
    (void)esp_http_client_get_status_code(client.get());

    if (headers_buf && headers_size > 0) {
        // Read all response headers
        headers_buf[0] = '\0';
        // esp_http_client doesn't expose raw headers easily; we'll extract cookies from response
    }

    int to_read = content_length > 0 && content_length < static_cast<int>(resp_size) - 1
                      ? content_length
                      : resp_size - 1;
    int read_len = esp_http_client_read(client.get(), resp_buf, to_read);
    esp_http_client_close(client.get());

    if (read_len <= 0) return 0;
    resp_buf[read_len] = '\0';

    // Extract Set-Cookie headers (esp_http_client stores them internally)
    if (headers_buf && headers_size > 0) {
        headers_buf[0] = '\0';
        // We'll use esp_http_client_get_header for cookie extraction instead
    }

    return static_cast<size_t>(read_len);
}

// Perform an HTTP GET. Returns response body.
size_t http_get(const char *url, const char *cookie, const char *user_agent,
                char *resp_buf, size_t resp_size)
{
    esp_http_client_config_t config = {};
    config.url = url;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.timeout_ms = 20000;
    config.buffer_size = 4096;

    ScopedHttpClient client(&config);
    if (!client) return 0;

    esp_http_client_set_header(client.get(), "User-Agent",
                               user_agent ? user_agent : kPcUA);
    if (cookie && cookie[0]) {
        esp_http_client_set_header(client.get(), "Cookie", cookie);
    }

    esp_err_t err = esp_http_client_perform(client.get());
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "http_get failed: %s", esp_err_to_name(err));
        return 0;
    }

    int content_length = esp_http_client_get_content_length(client.get());
    int to_read = content_length > 0 && content_length < static_cast<int>(resp_size) - 1
                      ? content_length
                      : resp_size - 1;
    int read_len = esp_http_client_read(client.get(), resp_buf, to_read);
    if (read_len <= 0) return 0;
    resp_buf[read_len] = '\0';
    return static_cast<size_t>(read_len);
}

// Strip "&&&START&&&" prefix from Xiaomi API response.
const char *strip_start_prefix(const char *body)
{
    if (!body) return body;
    const char *p = body;
    while (*p == ' ' || *p == '\r' || *p == '\n') p++;
    if (strncmp(p, "&&&START&&&", 11) == 0) {
        p += 11;
        while (*p == ' ' || *p == '\r' || *p == '\n') p++;
    }
    return p;
}

// Generate a stable device ID from MAC address.
void make_device_id(char *out, size_t out_size)
{
    uint8_t mac[6];
    esp_efuse_mac_get_default(mac);
    // md5 hex of MAC, take first 16 chars
    char mac_str[18];
    snprintf(mac_str, sizeof(mac_str), "%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    uint8_t digest[16];
    mbedtls_md5(reinterpret_cast<const uint8_t *>(mac_str), strlen(mac_str), digest);
    snprintf(out, out_size, "pc_");
    for (int i = 0; i < 8 && 3 + i * 2 + 2 < out_size; i++) {
        snprintf(out + 3 + i * 2, 3, "%02x", digest[i]);
    }
}

// Compute clientSign for token swap.
void compute_client_sign(const char *nonce, const char *ssecurity,
                         char *out, size_t out_size)
{
    // "nonce=<nonce>&<ssecurity>" → SHA1 → base64 → URL encode
    char input[1536];
    snprintf(input, sizeof(input), "nonce=%s&%s", nonce, ssecurity);

    uint8_t digest[20];
    sha1(reinterpret_cast<const uint8_t *>(input), strlen(input), digest);

    char b64[64];
    base64_encode(digest, 20, b64, sizeof(b64));

    // URL encode
    size_t pos = 0;
    for (const char *p = b64; *p && pos < out_size - 4; p++) {
        unsigned char c = static_cast<unsigned char>(*p);
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out[pos++] = static_cast<char>(c);
        } else {
            snprintf(out + pos, 4, "%%%02X", c);
            pos += 3;
        }
    }
    out[pos] = '\0';
}

XiaomiPassportResult do_login(const char *account, const char *password_hash)
{
    XiaomiPassportResult result = {};

    // Build POST body
    char body[kBodyBufSize];
    snprintf(body, sizeof(body),
             "user=%s&hash=%s&sid=miclaw&_json=true&_locale=zh_CN",
             account, password_hash);

    char resp[kResponseBufSize];
    size_t resp_len = http_post_form(kLoginUrl, body, nullptr, kAndroidUA,
                                     resp, sizeof(resp), nullptr, 0);
    if (resp_len == 0) {
        result.error_code = -1;
        return result;
    }

    const char *json_str = strip_start_prefix(resp);
    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        ESP_LOGW(TAG, "login parse failed: %.80s", json_str);
        result.error_code = -2;
        return result;
    }

    const cJSON *code = cJSON_GetObjectItem(root, "code");
    result.error_code = code ? code->valueint : -2;

    if (result.error_code != 0) {
        const cJSON *desc = cJSON_GetObjectItem(root, "desc");
        if (desc && cJSON_IsString(desc)) {
            strncpy(result.nick, desc->valuestring, sizeof(result.nick) - 1);
        }
        // Check for captcha
        const cJSON *captcha = cJSON_GetObjectItem(root, "captchaUrl");
        if (captcha && cJSON_IsString(captcha) && captcha->valuestring[0]) {
            result.has_captcha = true;
            strncpy(result.captcha_url, captcha->valuestring,
                    sizeof(result.captcha_url) - 1);
        }
        cJSON_Delete(root);
        return result;
    }

    // Extract credentials from response body
    const cJSON *j_pass_token = cJSON_GetObjectItem(root, "passToken");
    const cJSON *j_user_id = cJSON_GetObjectItem(root, "userId");
    const cJSON *j_cuser_id = cJSON_GetObjectItem(root, "cUserId");
    const cJSON *j_ssecurity = cJSON_GetObjectItem(root, "ssecurity");
    const cJSON *j_nick = cJSON_GetObjectItem(root, "nick");
    const cJSON *j_notif = cJSON_GetObjectItem(root, "notificationUrl");

    if (j_pass_token && cJSON_IsString(j_pass_token)) {
        strncpy(result.service_token, j_pass_token->valuestring,
                sizeof(result.service_token) - 1);
    }
    if (j_user_id && cJSON_IsString(j_user_id)) {
        strncpy(result.user_id, j_user_id->valuestring,
                sizeof(result.user_id) - 1);
    } else if (j_user_id && cJSON_IsNumber(j_user_id)) {
        snprintf(result.user_id, sizeof(result.user_id), "%lld",
                 static_cast<long long>(j_user_id->valuedouble));
    }
    if (j_cuser_id && cJSON_IsString(j_cuser_id)) {
        strncpy(result.cuser_id, j_cuser_id->valuestring,
                sizeof(result.cuser_id) - 1);
    }
    if (j_ssecurity && cJSON_IsString(j_ssecurity)) {
        strncpy(result.ssecurity, j_ssecurity->valuestring,
                sizeof(result.ssecurity) - 1);
    }
    if (j_nick && cJSON_IsString(j_nick)) {
        strncpy(result.nick, j_nick->valuestring, sizeof(result.nick) - 1);
    }

    // Check for 2FA
    if (j_notif && cJSON_IsString(j_notif) &&
        strcmp(j_notif->valuestring, "null") != 0 &&
        j_notif->valuestring[0] != '\0') {
        result.need_2fa = true;
        strncpy(result.notification_url, j_notif->valuestring,
                sizeof(result.notification_url) - 1);
        // Store passToken temporarily in service_token field
        // (will be overwritten after token swap)
    }

    cJSON_Delete(root);
    return result;
}

} // namespace

XiaomiPassportResult xiaomi_passport_login(const char *account,
                                           const char *password)
{
    s_login_result = {};
    s_login_user[0] = '\0';
    s_login_hash[0] = '\0';
    s_login_pending = false;

    if (!account || !password) {
        XiaomiPassportResult r = {};
        r.error_code = -2;
        return r;
    }

    // MD5 hash the password
    char hash[33];
    md5_hex(password, hash);

    XiaomiPassportResult result = do_login(account, hash);

    if (result.need_2fa) {
        // Save state for 2FA callback
        s_login_result = result;
        strncpy(s_login_user, account, sizeof(s_login_user) - 1);
        strncpy(s_login_hash, hash, sizeof(s_login_hash) - 1);
        s_login_pending = true;
        return result;
    }

    if (result.error_code == 0 && result.service_token[0]) {
        // Swap passToken for serviceToken
        XiaomiPassportResult swapped =
            xiaomi_passport_swap_token(result.service_token,
                                       result.user_id,
                                       result.cuser_id);
        if (swapped.error_code == 0) {
            // Preserve nick from login response
            snprintf(swapped.nick, sizeof(swapped.nick), "%s", result.nick);
            return swapped;
        }
        // Swap failed, return login result with passToken as-is
        ESP_LOGW(TAG, "token swap failed: %d", swapped.error_code);
    }

    return result;
}

XiaomiPassportResult xiaomi_passport_verify_2fa(const char *ticket, int flag)
{
    XiaomiPassportResult result = {};

    if (!s_login_pending || !ticket) {
        result.error_code = -2;
        return result;
    }

    // Send verification ticket
    const char *url = (flag == 4) ? kSendPhoneTicketUrl : kSendEmailTicketUrl;
    char body[kBodyBufSize];
    snprintf(body, sizeof(body), "_json=true&retry=0&icode=%s", ticket);

    char resp[kResponseBufSize];
    size_t resp_len = http_post_form(url, body, nullptr, kAndroidUA,
                                     resp, sizeof(resp), nullptr, 0);
    if (resp_len == 0) {
        result.error_code = -1;
        return result;
    }

    // Verify
    const char *verify_url = (flag == 4) ? kVerifyPhoneUrl : kVerifyEmailUrl;
    snprintf(body, sizeof(body),
             "_flag=%d&ticket=%s&trust=true&_json=true", flag, ticket);

    resp_len = http_post_form(verify_url, body, nullptr, kAndroidUA,
                              resp, sizeof(resp), nullptr, 0);
    if (resp_len == 0) {
        result.error_code = -1;
        return result;
    }

    const char *json_str = strip_start_prefix(resp);
    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        result.error_code = -2;
        return result;
    }

    const cJSON *code = cJSON_GetObjectItem(root, "code");
    result.error_code = code ? code->valueint : -2;

    if (result.error_code == 0) {
        // Follow redirects to complete verification
        const cJSON *location = cJSON_GetObjectItem(root, "location");
        if (location && cJSON_IsString(location) && location->valuestring[0]) {
            // Follow up to 5 redirects
            char current_url[512];
            strncpy(current_url, location->valuestring, sizeof(current_url) - 1);
            for (int i = 0; i < 5; i++) {
                resp_len = http_get(current_url, nullptr, kAndroidUA,
                                    resp, sizeof(resp));
                if (resp_len == 0) break;
                // Check for redirect in response (would need headers)
                // esp_http_client follows redirects automatically
                break;
            }
        }

        // Replay login to get fresh passToken
        XiaomiPassportResult replay = do_login(s_login_user, s_login_hash);
        if (replay.error_code == 0) {
            result = replay;
        }
    }

    cJSON_Delete(root);
    return result;
}

XiaomiPassportResult xiaomi_passport_swap_token(const char *pass_token,
                                                 const char *user_id,
                                                 const char *cuser_id)
{
    XiaomiPassportResult result = {};
    if (!pass_token || !user_id) {
        result.error_code = -2;
        return result;
    }

    char device_id[32];
    make_device_id(device_id, sizeof(device_id));

    // Phase 1: GET serviceLogin
    char cookie[512];
    snprintf(cookie, sizeof(cookie),
             "passToken=%s; userId=%s; cUserId=%s; deviceId=%s; "
             "uLocale=zh_CN; pass_ua=pc",
             pass_token, user_id,
             cuser_id ? cuser_id : "", device_id);

    char resp[kResponseBufSize];
    size_t resp_len = http_get(kServiceLoginUrl, cookie, kPcUA,
                               resp, sizeof(resp));
    if (resp_len == 0) {
        result.error_code = -1;
        return result;
    }

    const char *json_str = strip_start_prefix(resp);
    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        ESP_LOGW(TAG, "swap phase1 parse failed: %.80s", json_str);
        result.error_code = -2;
        return result;
    }

    const cJSON *code = cJSON_GetObjectItem(root, "code");
    if (!code || code->valueint != 0) {
        result.error_code = code ? code->valueint : -2;
        cJSON_Delete(root);
        return result;
    }

    const cJSON *j_location = cJSON_GetObjectItem(root, "location");
    const cJSON *j_ssecurity = cJSON_GetObjectItem(root, "ssecurity");
    const cJSON *j_nonce = cJSON_GetObjectItem(root, "nonce");

    if (!j_location || !j_ssecurity || !j_nonce) {
        result.error_code = -2;
        cJSON_Delete(root);
        return result;
    }

    strncpy(result.ssecurity, j_ssecurity->valuestring,
            sizeof(result.ssecurity) - 1);
    if (cuser_id) {
        strncpy(result.cuser_id, cuser_id, sizeof(result.cuser_id) - 1);
    }
    strncpy(result.user_id, user_id, sizeof(result.user_id) - 1);

    // Extract cUserId from Set-Cookie if available
    // (esp_http_client stores cookies internally)

    // Compute nonce string
    char nonce_str[32];
    if (cJSON_IsString(j_nonce)) {
        strncpy(nonce_str, j_nonce->valuestring, sizeof(nonce_str) - 1);
    } else if (cJSON_IsNumber(j_nonce)) {
        snprintf(nonce_str, sizeof(nonce_str), "%lld",
                 static_cast<long long>(j_nonce->valuedouble));
    } else {
        result.error_code = -2;
        cJSON_Delete(root);
        return result;
    }

    // Phase 2: GET location with clientSign
    char client_sign[256];
    compute_client_sign(nonce_str, result.ssecurity,
                        client_sign, sizeof(client_sign));

    char swap_url[1024];
    snprintf(swap_url, sizeof(swap_url), "%s&clientSign=%s",
             j_location->valuestring, client_sign);

    cJSON_Delete(root);

    // Phase 2 request — NO cookies
    resp_len = http_get(swap_url, nullptr, kPcUA, resp, sizeof(resp));
    if (resp_len == 0) {
        result.error_code = -1;
        return result;
    }

    // Extract serviceToken from response cookies
    // esp_http_client stores cookies; we need to read from the client handle
    // For now, check if the response contains the token
    // The serviceToken is typically in Set-Cookie header

    // Parse response for any useful data
    json_str = strip_start_prefix(resp);
    root = cJSON_Parse(json_str);
    if (root) {
        // Some responses include the token in the body
        const cJSON *j_token = cJSON_GetObjectItem(root, "serviceToken");
        if (j_token && cJSON_IsString(j_token)) {
            strncpy(result.service_token, j_token->valuestring,
                    sizeof(result.service_token) - 1);
        }
        cJSON_Delete(root);
    }

    // If we didn't get the token from the body, it was in Set-Cookie
    // We need to extract it from the HTTP client's cookie jar
    if (!result.service_token[0]) {
        // Re-do the request to extract cookies
        esp_http_client_config_t config = {};
        config.url = swap_url;
        config.crt_bundle_attach = esp_crt_bundle_attach;
        config.timeout_ms = 20000;

        ScopedHttpClient client(&config);
        if (client) {
            esp_http_client_set_header(client.get(), "User-Agent", kPcUA);
            esp_err_t err = esp_http_client_perform(client.get());
            if (err == ESP_OK) {
                // Extract cookies from Set-Cookie header
                char *cookie_hdr = nullptr;
                esp_err_t hdr_err = esp_http_client_get_header(client.get(),
                    "Set-Cookie", &cookie_hdr);
                if (hdr_err == ESP_OK && cookie_hdr && cookie_hdr[0]) {
                    extract_cookie(cookie_hdr, "serviceToken",
                                   result.service_token,
                                   sizeof(result.service_token));
                    if (!result.cuser_id[0]) {
                        extract_cookie(cookie_hdr, "cUserId",
                                       result.cuser_id,
                                       sizeof(result.cuser_id));
                    }
                }
                free(cookie_hdr);
            }
        }
    }

    if (!result.service_token[0]) {
        ESP_LOGW(TAG, "token swap: no serviceToken in response");
        result.error_code = -2;
    }

    return result;
}
