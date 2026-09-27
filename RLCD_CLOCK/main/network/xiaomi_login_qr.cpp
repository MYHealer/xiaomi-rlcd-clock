// 小米账号 QR 码登录实现。
//
// 流程：
//   1. GET longPolling/loginUrl?sid=micloud → loginUrl + lp
//   2. UI 显示 loginUrl 的 QR 码
//   3. GET lp（长轮询 300s）→ passToken + ssecurity + userId
//   4. Phase1: GET serviceLogin?sid=micloud → location + ssecurity + nonce
//   5. Phase2: GET location + clientSign → serviceToken
//   6. 保存 serviceToken/ssecurity/cUserId 到 NVS
#include "xiaomi_login_qr.h"
#include "xiaomi_note_state.h"

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "mbedtls/base64.h"
#include "mbedtls/md5.h"
#include "mbedtls/sha1.h"

#include <string.h>

namespace {
constexpr char kTag[] = "xiaomi_qr";

constexpr char kAccountHost[] = "https://account.xiaomi.com";
constexpr char kServiceLoginUrl[] =
    "https://account.xiaomi.com/pass/serviceLogin";
constexpr char kPcUA[] =
    "APP/Xiaomi miclaw APPV/0.0.1-beta.114+a3e3203f Chrome/144.0.7559.111";

constexpr size_t kRespBufSize = 8192;
constexpr size_t kUrlMaxLen = 512;
constexpr int kLongPollTimeoutMs = 300000;  // 5 分钟

volatile XiaomiLoginQrStatus s_status = XiaomiLoginQrStatus::kIdle;
volatile bool s_stop_requested = false;  // 优雅停止信号
TaskHandle_t s_task_handle = nullptr;     // 当前任务句柄，用于检测任务是否存活
char s_login_url[kUrlMaxLen] = {};
char s_lp_url[kUrlMaxLen] = {};
char s_error[128] = {};

// 响应缓冲区（PSRAM 分配，避免占用内部 SRAM）
char *s_resp_buf = nullptr;

void ensure_resp_buf()
{
    if (!s_resp_buf) {
        s_resp_buf = static_cast<char *>(
            heap_caps_malloc(kRespBufSize, MALLOC_CAP_SPIRAM));
        if (!s_resp_buf) {
            ESP_LOGE(kTag, "PSRAM alloc failed for resp buf");
        }
    }
}

// 当前响应累积状态（全 static，回调用）
char *g_resp_buf = nullptr;
size_t g_resp_size = 0;
size_t g_resp_len = 0;
volatile bool g_resp_done = false;

esp_err_t http_get_event(esp_http_client_event_t *evt)
{
    switch (evt->event_id) {
    case HTTP_EVENT_ON_HEADER:
        return ESP_OK;
    case HTTP_EVENT_ON_DATA:
        if (g_resp_buf && evt->data && evt->data_len > 0) {
            size_t room = g_resp_size - 1 - g_resp_len;
            if (room > static_cast<size_t>(evt->data_len)) {
                memcpy(g_resp_buf + g_resp_len, evt->data, evt->data_len);
            } else {
                memcpy(g_resp_buf + g_resp_len, evt->data, room);
            }
            g_resp_len += evt->data_len > room ? room : evt->data_len;
            g_resp_buf[g_resp_len] = '\0';
        }
        return ESP_OK;
    case HTTP_EVENT_DISCONNECTED:
    case HTTP_EVENT_ON_FINISH:
        g_resp_done = true;
        return ESP_OK;
    default:
        return ESP_OK;
    }
}

// ── HTTP GET ────────────────────────────────────────────────────
size_t do_http_get(const char *url, const char *cookie, int timeout_ms,
                   char *buf, size_t buf_size)
{
    ESP_LOGI(kTag, "HTTP GET: %.100s (timeout=%d)", url, timeout_ms);

    g_resp_buf = buf;
    g_resp_size = buf_size;
    g_resp_len = 0;
    g_resp_done = false;

    esp_http_client_config_t config = {};
    config.url = url;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.timeout_ms = timeout_ms;
    config.buffer_size = 2048;
    config.event_handler = http_get_event;
    config.user_data = nullptr;

    // ★ 连接类失败退避重试（2026-09-16 实测）：
    //   长轮询(45s)结束后立刻新建连接常报 ESP_ERR_HTTP_CONNECT /
    //   FETCH_HEADER（socket 未干净释放 + 天气/MiPlay 抢 WiFi）。
    //   这类是【网络抖动】，重试即可自愈；而 EAGAIN 是【超时没人扫码】，
    //   不该在这里空转，交给外层刷新 URL。
    const int kMaxRetry = 3;
    for (int try_i = 0; try_i < kMaxRetry; try_i++) {
        if (try_i > 0) {
            ESP_LOGI(kTag, "retry %d after %d ms", try_i, try_i * 1000);
            vTaskDelay(pdMS_TO_TICKS(try_i * 1000));
        }
        esp_http_client_handle_t c2 = esp_http_client_init(&config);
        if (!c2) {
            ESP_LOGE(kTag, "esp_http_client_init failed");
            continue;
        }
        esp_http_client_set_header(c2, "User-Agent", kPcUA);
        if (cookie && cookie[0]) {
            esp_http_client_set_header(c2, "Cookie", cookie);
        }

        g_resp_len = 0;
        esp_err_t e2 = esp_http_client_perform(c2);
        int st2 = esp_http_client_get_status_code(c2);
        esp_http_client_cleanup(c2);

        if (e2 == ESP_OK || g_resp_len > 0) {
            ESP_LOGI(kTag, "HTTP status=%d len=%d try=%d", st2,
                     (int)g_resp_len, try_i);
            if (g_resp_len > 0) {
                ESP_LOGI(kTag, "HTTP read %d bytes", (int)g_resp_len);
            }
            return g_resp_len;
        }
        // 超时(EAGAIN)不算抖动，直接放弃让外层刷新
        if (e2 == ESP_ERR_HTTP_EAGAIN) {
            ESP_LOGW(kTag, "poll timeout (no scan yet)");
            return 0;
        }
        ESP_LOGW(kTag, "http err=%s status=%d (try %d)",
                 esp_err_to_name(e2), st2, try_i);
    }
    return 0;
}

// ── 辅助函数 ────────────────────────────────────────────────────
const char *strip_prefix(const char *s)
{
    const char *p = strstr(s, "&&&START&&&");
    return p ? p + 11 : s;
}

// ★ deviceId 必须用 "pc_" 前缀 + md5（与 HyperConnect 实测一致：
//   pc_5b441f841b04d031e54fcba518aff353）。
//   用 "esp_" 前缀服务端不认 → serviceLogin 报 20014「参数检查有误」。
//   md5 输入用 MAC（每设备唯一且稳定），PC 端用的是 BIOS 序列号。
void make_device_id(char *out, size_t out_size)
{
    uint8_t mac[6];
    esp_efuse_mac_get_default(mac);
    char input[32];
    snprintf(input, sizeof(input), "%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    unsigned char hash[16];
    mbedtls_md5(reinterpret_cast<const unsigned char *>(input),
                strlen(input), hash);
    snprintf(out, out_size, "pc_");
    for (int i = 0; i < 16 && 3 + i * 2 + 2 < out_size; i++) {
        snprintf(out + 3 + i * 2, 3, "%02x", hash[i]);
    }
    out[out_size - 1] = '\0';
}

// base64(sha1(input)) —— 用 mbedtls 官方实现（手写 base64 的 padding 极易错，
// SHA1 是 20B，base64 后 28 字符且末位恒为 '='）
void b64_sha1_str(const char *input, char *out, size_t out_size)
{
    unsigned char hash[20];
    mbedtls_sha1(reinterpret_cast<const unsigned char *>(input),
                 strlen(input), hash);
    size_t olen = 0;
    mbedtls_base64_encode(reinterpret_cast<unsigned char *>(out), out_size,
                          &olen, hash, 20);
    out[out_size - 1] = '\0';
}

// base64(sha1(userId + deviceId))，带 + / = 的 URL 安全编码，用于 Cookie
// ★ clientSign 必须做 URL 百分号编码（2026-09-16 实测）：
//   base64 含 '+' '/' '='，其中 '+' 在 URL query 里会被服务端解析成【空格】，
//   '=' '/' 也会破坏参数 → 签名校验失败 → Phase2 返回 401。
//   PC 端 noteapi_auth.py 用 urllib.parse.quote(cs, safe='')，这里等价实现。
void url_encode_component(const char *src, char *dst, size_t dst_size)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 3 < dst_size; i++) {
        unsigned char c = (unsigned char)src[i];
        bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                    c == '.' || c == '~';
        if (safe) {
            dst[j++] = (char)c;
        } else {
            dst[j++] = '%';
            dst[j++] = hex[c >> 4];
            dst[j++] = hex[c & 0xF];
        }
    }
    dst[j] = '\0';
}

void make_udevid(const char *user_id, const char *device_id,
                 char *out, size_t out_size)
{
    char input[128];
    snprintf(input, sizeof(input), "%s%s", user_id, device_id);
    b64_sha1_str(input, out, out_size);
}

// ★ nonce 是 62 位大整数（如 2844694594576745472），cJSON 用 double 存会丢
//   精度（double 尾数仅 53 位），必须直接从【原始 JSON 文本】提取数字串。
//   PC 端 noteapi_auth.py 同样这么处理（注释：防 float 丢精度）。
bool json_find_raw_number(const char *json, const char *key,
                          char *out, size_t out_size)
{
    char needle[32];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = strstr(json, needle);
    if (!p) return false;
    p += strlen(needle);
    while (*p && (*p == ' ' || *p == ':')) p++;
    size_t n = 0;
    while (*p >= '0' && *p <= '9' && n + 1 < out_size) {
        out[n++] = *p++;
    }
    out[n] = '\0';
    return n > 0;
}

void compute_client_sign(const char *nonce, const char *ssecurity,
                         char *out, size_t out_size)
{
    char input[512];
    snprintf(input, sizeof(input), "nonce=%s&%s", nonce, ssecurity);
    b64_sha1_str(input, out, out_size);
}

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
            while (*p && *p != ';' && *p != '\r' && *p != '\n' &&
                   i < out_size - 1) {
                out[i++] = *p++;
            }
            out[i] = '\0';
            return true;
        }
    }
    return false;
}

// URL encode (minimal: only encode spaces and a few special chars)
// ── 核心流程 ────────────────────────────────────────────────────

// Step 1: 获取登录 URL
bool step_get_login_url()
{
    s_status = XiaomiLoginQrStatus::kGettingUrl;
    ensure_resp_buf();
    if (!s_resp_buf) {
        snprintf(s_error, sizeof(s_error), "内存分配失败");
        return false;
    }

    char url[512];
    snprintf(url, sizeof(url),
             "%s/longPolling/loginUrl?"
             "_qrsize=480&qs=%%3Fsid%%3Dmicloud%%26_json%%3Dtrue"
             "&callback=&_hasLogo=false&sid=micloud&serviceParam="
             "&_locale=zh_CN&_dc=%lld",
             kAccountHost,
             static_cast<long long>(esp_timer_get_time() / 1000));

    char *resp = s_resp_buf;
    size_t len = do_http_get(url, nullptr, 15000, resp, kRespBufSize);
    if (len == 0) {
        ESP_LOGE(kTag, "step_get_login_url: HTTP request failed");
        snprintf(s_error, sizeof(s_error), "获取登录链接失败（网络错误）");
        return false;
    }

    ESP_LOGI(kTag, "step_get_login_url: got %d bytes", (int)len);
    ESP_LOGI(kTag, "step_get_login_url: resp first 200: %.200s", resp);

    const char *json = strip_prefix(resp);
    cJSON *root = cJSON_Parse(json);
    if (!root) {
        snprintf(s_error, sizeof(s_error), "解析登录链接失败");
        return false;
    }

    const cJSON *code = cJSON_GetObjectItem(root, "code");
    if (code && code->valueint != 0) {
        const cJSON *desc = cJSON_GetObjectItem(root, "description");
        snprintf(s_error, sizeof(s_error), "错误 %d: %s",
                 code->valueint,
                 desc && cJSON_IsString(desc) ? desc->valuestring : "");
        cJSON_Delete(root);
        return false;
    }

    const cJSON *j_login_url = cJSON_GetObjectItem(root, "loginUrl");
    const cJSON *j_lp_url = cJSON_GetObjectItem(root, "lp");

    if (!j_login_url || !cJSON_IsString(j_login_url) ||
        !j_lp_url || !cJSON_IsString(j_lp_url)) {
        snprintf(s_error, sizeof(s_error), "无 loginUrl/lp");
        cJSON_Delete(root);
        return false;
    }

    snprintf(s_login_url, sizeof(s_login_url), "%s", j_login_url->valuestring);
    snprintf(s_lp_url, sizeof(s_lp_url), "%s", j_lp_url->valuestring);
    cJSON_Delete(root);

    ESP_LOGI(kTag, "login URL ready: %.80s...", s_login_url);
    return true;
}

// Step 2: 长轮询等待扫码（URL 过期自动刷新并重新长轮询）
bool step_wait_scan(char *pass_token, size_t pt_size,
                    char *ssecurity, size_t ss_size,
                    char *user_id, size_t uid_size,
                    char *location, size_t loc_size,
                    char *cuser_id, size_t cid_size)
{
    s_status = XiaomiLoginQrStatus::kWaitingScan;
    ensure_resp_buf();
    if (!s_resp_buf) {
        snprintf(s_error, sizeof(s_error), "内存分配失败");
        return false;
    }

    // ★ 必须是【一次长轮询等到底】（2026-09-16 纠正）：
    //   我一度改成"短轮询循环（每 5s 重连）"，那是错的 —— 每次重连服务端
    //   都当成新请求，扫码状态传不回来，用户根本扫不了码。
    //   长轮询的本意：一条连接挂住，服务端在用户扫码时【主动推送】结果。
    //
    //   但要对【真正的网络故障】重试：lp 子域（c3./ak. lp.account.xiaomi.com）
    //   偶发 DNS/连接失败（ESP_ERR_HTTP_CONNECT / ESP_ERR_HTTP_CONNECTING），
    //   这和"超时没人扫码"(EAGAIN) 不同，前者须重连，后者须继续等。
    // ★ 25s 而不是 45s（2026-09-16 实测）：
    //   登录 URL 约 60s 过期，而长轮询期间【连接被占住、QR 无法更新】。
    //   45s 轮询换来新码只剩 ~15s 寿命 → 用户看到"卡住几十秒才出现过期二维码"。
    //   25s 轮询给新码留 ~35s 可用窗口，够扫（墨水屏刷新还要 ~1s）。
    const int kLongPollMs = 25000;
    int attempt = 0;
    while (true) {
        attempt++;
        if (attempt > 1) {
            // ★ 刷新 URL 时保持 kWaitingScan 状态，不清空旧 URL
            //   UI 定时器只在 kWaitingScan 时检查 URL 变化并重绘 QR 码。
            //   step_get_login_url() 内部设 kGettingUrl，但新 URL 写入后
            //   回到这里时已恢复 kWaitingScan → UI 状态守卫通过 → QR 更新。
            if (s_stop_requested) return false;
            if (!step_get_login_url()) {
                s_status = XiaomiLoginQrStatus::kFailed;
                return false;
            }
            s_status = XiaomiLoginQrStatus::kWaitingScan;
            ESP_LOGI(kTag, "QR URL refreshed (attempt %d)", attempt);
        }

        char *resp = s_resp_buf;
        size_t len = do_http_get(s_lp_url, nullptr, kLongPollMs,
                                 resp, kRespBufSize);
        ESP_LOGI(kTag, "long poll return len=%d (attempt %d)", (int)len,
                 attempt);
        if (len > 0) {
            // 拿到扫码结果（可能是真正的扫码数据，也可能是服务端心跳/错误）
            ESP_LOGI(kTag, "scan response len=%d", (int)len);
            ESP_LOGI(kTag, "scan resp first 300: %.300s", resp);

            const char *json = strip_prefix(resp);
            cJSON *root = cJSON_Parse(json);
            if (!root) {
                // JSON 解析失败 → 可能是服务端返回了非 JSON（心跳/HTML 错误页）
                // 不要 return false，继续循环刷新 URL 重试
                ESP_LOGW(kTag, "non-JSON response, will refresh URL (attempt %d)",
                         attempt);
                // fall through to refresh logic below
            } else {
                auto get_str = [&](const char *key, char *out, size_t out_size) {
                    const cJSON *item = cJSON_GetObjectItem(root, key);
                    if (item && cJSON_IsString(item)) {
                        snprintf(out, out_size, "%s", item->valuestring);
                        out[out_size - 1] = '\0';
                    } else if (item && cJSON_IsNumber(item)) {
                        // userId 是 JSON number（如 2287884510），转字符串
                        snprintf(out, out_size, "%lld",
                                 static_cast<long long>(item->valuedouble));
                        out[out_size - 1] = '\0';
                    }
                };
                get_str("passToken", pass_token, pt_size);
                get_str("ssecurity", ssecurity, ss_size);
                get_str("userId", user_id, uid_size);
                get_str("location", location, loc_size);
                get_str("cUserId", cuser_id, cid_size);
                cJSON_Delete(root);

                ESP_LOGI(kTag, "scan extract: userId=%s passToken_len=%d",
                         user_id, (int)strlen(pass_token));
                if (pass_token[0] && ssecurity[0] && user_id[0]) {
                    ESP_LOGI(kTag, "scan OK: userId=%s", user_id);
                    return true;
                }
                // 数据不完整 → 服务端返回了 JSON 但不是扫码结果，继续重试
                ESP_LOGW(kTag, "incomplete scan data, will refresh URL (attempt %d)",
                         attempt);
            }
        }

        // len==0：分情况
        //   · 连接类失败（CONNECT/CONNECTING）→ 重连重试
        //   · 超时 EAGAIN（没人扫码）→ 也算这一轮结束，刷新 URL 继续等
        //   两者都走外层刷新（刷新代价小，且 URL 本身也会过期）。
        ESP_LOGI(kTag, "long poll ended without data, refreshing (attempt %d)",
                 attempt);
        // 25s × 12 ≈ 5 分钟，给用户充足扫码时间
        if (attempt >= 12) {
            snprintf(s_error, sizeof(s_error), "扫码等待超时，请重试");
            return false;
        }
        if (s_stop_requested) return false;
        vTaskDelay(pdMS_TO_TICKS(300));
    }
}

// Step 3: Phase1 + Phase2 换取 serviceToken
bool step_exchange_token(const char *pass_token, const char *user_id,
                         const char *cuser_id,
                         char *service_token, size_t st_size,
                         char *ssecurity_out, size_t ss_out_size,
                         char *cuser_id_out, size_t cid_out_size)
{
    s_status = XiaomiLoginQrStatus::kExchanging;
    ensure_resp_buf();
    if (!s_resp_buf) {
        snprintf(s_error, sizeof(s_error), "内存分配失败");
        return false;
    }

    char device_id[36];
    make_device_id(device_id, sizeof(device_id));
    char udevid[128];
    make_udevid(user_id, device_id, udevid, sizeof(udevid));
    ESP_LOGI(kTag, "device_id=%s udevid=%s", device_id, udevid);

    // Phase 1: serviceLogin?sid=micloud
    // ★ 官方 buildCookieHeader 精确顺序（缺 uDevId 会报 20014 参数检查有误）：
    //   passToken; userId; cUserId; deviceId; uDevId; uLocale; pass_ua
    // ★ 同 qr_login_task 的理由：这些缓冲放 static，别压在栈上
    // passToken 最长 1023，加上其余字段需要 ~1400
    static EXT_RAM_BSS_ATTR char cookie[1400];
    static EXT_RAM_BSS_ATTR char swap_url[1024];
    static EXT_RAM_BSS_ATTR char req[1024];
    snprintf(cookie, sizeof(cookie),
             "passToken=%s; userId=%s; cUserId=%s; deviceId=%s; "
             "uDevId=%s; uLocale=zh_CN; pass_ua=pc",
             pass_token, user_id,
             cuser_id ? cuser_id : "", device_id, udevid);

    char url[256];
    snprintf(url, sizeof(url),
             "%s?_locale=zh_CN&_snsNone=true&sid=micloud&_json=true",
             kServiceLoginUrl);

    char *resp = s_resp_buf;
    size_t len = do_http_get(url, cookie, 20000, resp, kRespBufSize);
    if (len == 0) {
        snprintf(s_error, sizeof(s_error), "Phase1 网络错误");
        return false;
    }

    const char *json = strip_prefix(resp);
    ESP_LOGI(kTag, "Phase1 resp: %.300s", json);
    cJSON *root = cJSON_Parse(json);
    if (!root) {
        snprintf(s_error, sizeof(s_error), "Phase1 解析失败");
        return false;
    }

    const cJSON *code = cJSON_GetObjectItem(root, "code");
    if (!code || code->valueint != 0) {
        // 打印服务端描述，便于定位（20014 = 参数检查有误，多为 uDevId 错）
        const cJSON *desc = cJSON_GetObjectItem(root, "description");
        ESP_LOGE(kTag, "Phase1 code=%d desc=%s",
                 code ? code->valueint : -1,
                 desc && cJSON_IsString(desc) ? desc->valuestring : "");
        snprintf(s_error, sizeof(s_error), "Phase1 错误 %d",
                 code ? code->valueint : -1);
        cJSON_Delete(root);
        return false;
    }

    const cJSON *j_location = cJSON_GetObjectItem(root, "location");
    const cJSON *j_ssecurity = cJSON_GetObjectItem(root, "ssecurity");
    const cJSON *j_nonce = cJSON_GetObjectItem(root, "nonce");

    if (!j_location || !j_ssecurity || !j_nonce) {
        snprintf(s_error, sizeof(s_error), "Phase1 字段缺失");
        cJSON_Delete(root);
        return false;
    }

    snprintf(ssecurity_out, ss_out_size, "%s", j_ssecurity->valuestring);
    ssecurity_out[ss_out_size - 1] = '\0';

    // Extract cUserId from response if available
    const cJSON *j_cid = cJSON_GetObjectItem(root, "cUserId");
    if (j_cid && cJSON_IsString(j_cid)) {
        snprintf(cuser_id_out, cid_out_size, "%.*s",
                 (int)cid_out_size - 1, j_cid->valuestring);
    } else if (cuser_id) {
        snprintf(cuser_id_out, cid_out_size, "%.*s",
                 (int)cid_out_size - 1, cuser_id);
    }

    // Compute nonce string
    char nonce_str[32];
    if (!json_find_raw_number(json, "nonce", nonce_str,
                              sizeof(nonce_str))) {
        snprintf(s_error, sizeof(s_error), "nonce 缺失");
        cJSON_Delete(root);
        return false;
    }

    // Phase 2: GET location + clientSign
    char client_sign[128];
    compute_client_sign(nonce_str, ssecurity_out,
                        client_sign, sizeof(client_sign));

    {
        const char *loc = j_location->valuestring;
        const char *sep = strchr(loc, '?') ? "&" : "?";
        char cs_enc[256];
        url_encode_component(client_sign, cs_enc, sizeof(cs_enc));
        snprintf(swap_url, sizeof(swap_url), "%s%sclientSign=%s",
                 loc, sep, cs_enc);
    }
    cJSON_Delete(root);
    ESP_LOGI(kTag, "Phase2 swap_url: %.400s", swap_url);

    // 诊断：确认 api.micloud.xiaomi.net 能否 DNS 解析（解析失败则连不通）
    {
        struct hostent *he = gethostbyname("api.micloud.xiaomi.net");
        if (he && he->h_addr_list && he->h_addr_list[0]) {
            const uint8_t *ip = (const uint8_t *)he->h_addr_list[0];
            ESP_LOGI(kTag,
                     "Phase2 DNS ok: api.micloud.xiaomi.net -> %u.%u.%u.%u",
                     (unsigned)ip[0], (unsigned)ip[1],
                     (unsigned)ip[2], (unsigned)ip[3]);
        } else {
            ESP_LOGE(kTag, "Phase2 DNS FAILED (no A record)");
        }
    }

    // Phase 2 request — extract serviceToken from Set-Cookie
    //
    // ★★ 必须【禁用重定向】，只取【第一跳】的 Set-Cookie（2026-09-16 实测）。
    //   location 返回 302，serviceToken 在第一跳的 Set-Cookie 里；
    //   esp_http_client_perform 默认跟随重定向，等它返回时拿到的已经是
    //   最后一跳的 cookie，serviceToken 被冲掉 → 永远 Phase2 失败。
    //   PC 端 noteapi_auth.py 正是用 NoRedirect 拦截，这里是同一坑。
    // ★★ 改用 esp_tls 手写 HTTP 请求（2026-09-16 实测，唯一可行路径）
    //   esp_http_client（perform / open+fetch_headers 都试过）访问
    //   api.micloud.xiaomi.net 挂满 timeout 且【收不到任何响应头】；
    //   而 PC 端 noteapi_pc.py 用【裸 socket 手写请求】访问同一 IP
    //   (220.181.52.214) 秒回。故这里复刻 PC 端：TLS 连接 → 手写请求 → 读头。
    const char *hostname = "api.micloud.xiaomi.net";
    const char *path_only = strstr(swap_url, "/sts");   // "/sts?..."
    if (!path_only) path_only = "/";

    esp_tls_cfg_t tls_cfg = {};
    tls_cfg.crt_bundle_attach = esp_crt_bundle_attach;
    tls_cfg.timeout_ms = 30000;

    struct esp_tls *tls = esp_tls_init();
    if (!tls) {
        snprintf(s_error, sizeof(s_error), "Phase2 TLS 初始化失败");
        return false;
    }
    if (esp_tls_conn_new_sync(hostname, strlen(hostname), 443,
                              &tls_cfg, tls) <= 0) {
        ESP_LOGE(kTag, "Phase2 TLS connect failed");
        esp_tls_conn_destroy(tls);
        snprintf(s_error, sizeof(s_error), "Phase2 连接失败");
        return false;
    }
    ESP_LOGI(kTag, "Phase2 TLS connected, GET %.90s", path_only);

    int req_len = snprintf(req, sizeof(req),
                           "GET %s HTTP/1.1\r\n"
                           "Host: %s\r\n"
                           "User-Agent: %s\r\n"
                           "Accept: */*\r\n"
                           "Connection: close\r\n"
                           "\r\n",
                           path_only, hostname, kPcUA);
    esp_tls_conn_write(tls, req, req_len);

    // 读响应头（直到 "\r\n\r\n"），复用 PSRAM 响应缓冲
    char *hdr = s_resp_buf;
    size_t hdr_len = 0;
    while (hdr_len + 1 < kRespBufSize) {
        int r = esp_tls_conn_read(tls, (unsigned char *)(hdr + hdr_len),
                                  kRespBufSize - 1 - hdr_len);
        if (r <= 0) break;
        hdr_len += (size_t)r;
        hdr[hdr_len] = '\0';
        if (strstr(hdr, "\r\n\r\n")) break;
    }
    esp_tls_conn_destroy(tls);
    ESP_LOGI(kTag, "Phase2 header %d bytes", (int)hdr_len);
    ESP_LOGI(kTag, "Phase2 raw: %.240s", hdr);

    bool found = false;
    if (hdr_len > 0) {
        found = extract_cookie(hdr, "serviceToken",
                               service_token, st_size);
        if (!cuser_id_out[0]) {
            extract_cookie(hdr, "cUserId",
                           cuser_id_out, cid_out_size);
        }
    }
    if (!found) {
        snprintf(s_error, sizeof(s_error), "Phase2 未获取到 serviceToken");
        return false;
    }

    ESP_LOGI(kTag, "token exchange OK: serviceToken len=%d",
             (int)strlen(service_token));
    return true;
}

// ── 主任务 ──────────────────────────────────────────────────────

// 凭据暂存（QR 任务写入，UI 任务读取并保存到 NVS）
char g_save_token[1024] = {};
char g_save_ssec[256] = {};
char g_save_cuid[64] = {};

// ★ 凭据缓冲全部放【文件级 static】而不是任务栈（2026-09-16 崩溃实测）：
//   这些数组加起来 ~5KB，全压在任务栈上会导致栈溢出
//   （StoreProhibited + Backtrace CORRUPTED，加到 24KB 仍崩）。
//   本文件只有一个登录任务在用，static 无重入风险。
// ★ 这些缓冲在 qr_login_task 里以【指针】形式使用，sizeof(指针) 恒为 4，
//   所以传递长度时必须用这里的常量，绝不能写 sizeof(var)。
static EXT_RAM_BSS_ATTR char s_pass_token[1024];
static EXT_RAM_BSS_ATTR char s_scan_ssec[256];
static char s_user_id[32];
static EXT_RAM_BSS_ATTR char s_location[1024];
static char s_cuser_id[64];
static EXT_RAM_BSS_ATTR char s_service_token[1024];
static EXT_RAM_BSS_ATTR char s_ssec_final[256];
static char s_cuid_final[64];
constexpr size_t kLenPassToken = sizeof(s_pass_token);
constexpr size_t kLenSsec = sizeof(s_scan_ssec);
constexpr size_t kLenUserId = sizeof(s_user_id);
constexpr size_t kLenLocation = sizeof(s_location);
constexpr size_t kLenCuserId = sizeof(s_cuser_id);
constexpr size_t kLenServiceToken = sizeof(s_service_token);

void qr_login_task(void *arg)
{
    s_stop_requested = false;
    char *pass_token = s_pass_token;
    char *ssecurity = s_scan_ssec;
    char *user_id = s_user_id;
    char *location = s_location;
    char *cuser_id = s_cuser_id;
    char *service_token = s_service_token;
    char *ssecurity_final = s_ssec_final;
    char *cuser_id_final = s_cuid_final;
    memset(pass_token, 0, kLenPassToken);
    memset(ssecurity, 0, kLenSsec);
    memset(user_id, 0, kLenUserId);
    memset(location, 0, kLenLocation);
    memset(cuser_id, 0, kLenCuserId);
    memset(service_token, 0, kLenServiceToken);
    memset(ssecurity_final, 0, kLenSsec);
    memset(cuser_id_final, 0, kLenCuserId);

    // Step 1: 获取登录 URL
    if (s_stop_requested || !step_get_login_url()) {
        s_status = XiaomiLoginQrStatus::kFailed;
        s_task_handle = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    // Step 2: 等待扫码（UI 任务会在此期间显示 QR 码）
    if (s_stop_requested || !step_wait_scan(pass_token, kLenPassToken,
                        ssecurity, kLenSsec,
                        user_id, kLenUserId,
                        location, kLenLocation,
                        cuser_id, kLenCuserId)) {
        if (!s_stop_requested) s_status = XiaomiLoginQrStatus::kFailed;
        s_task_handle = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    // Step 3: 换取 serviceToken
    if (s_stop_requested || !step_exchange_token(pass_token, user_id, cuser_id,
                             service_token, kLenServiceToken,
                             ssecurity_final, kLenSsec,
                             cuser_id_final, kLenCuserId)) {
        if (!s_stop_requested) s_status = XiaomiLoginQrStatus::kFailed;
        s_task_handle = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    // Step 4: 凭据就绪，通知 UI 任务保存到 NVS
    snprintf(g_save_token, sizeof(g_save_token), "%s", service_token);
    snprintf(g_save_ssec, sizeof(g_save_ssec), "%s", ssecurity_final);
    snprintf(g_save_cuid, sizeof(g_save_cuid), "%s", cuser_id_final);
    s_status = XiaomiLoginQrStatus::kCredentialsReady;
    ESP_LOGI(kTag, "credentials ready, waiting for UI save");
    s_task_handle = nullptr;
    vTaskDelete(nullptr);
}

}  // namespace

// ── 公开 API ────────────────────────────────────────────────────
bool xiaomi_login_qr_start()
{
    ESP_LOGI(kTag, "xiaomi_login_qr_start called, status=%d task=%p",
             static_cast<int>(s_status), (void *)s_task_handle);

    // ★ 必须等旧任务真正退出（2026-09-17 coredump 实锤）：
    //   static TCB 被两个任务同时用 → spinlock_acquire 断言崩溃。
    //   s_task_handle 会被任务自己清 nullptr（在 vTaskDelete 之前），
    //   有竞态窗口，所以双重检查：先查 handle，再查 eTaskGetState。
    if (s_task_handle) {
        for (int i = 0; i < 50; i++) {
            eTaskState st = eTaskGetState(s_task_handle);
            if (st == eDeleted || st == eInvalid) {
                ESP_LOGI(kTag, "previous task exited (state=%d)", st);
                break;
            }
            ESP_LOGW(kTag, "waiting for old task (state=%d, %dms)", st, i * 100);
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        s_task_handle = nullptr;
    }

    s_status = XiaomiLoginQrStatus::kIdle;
    s_login_url[0] = '\0';
    s_lp_url[0] = '\0';
    s_error[0] = '\0';

    static StaticTask_t tcb;
    constexpr uint32_t kQrStackWords = 24 * 1024 / sizeof(StackType_t);
    static StackType_t *stack_buf = nullptr;
    if (!stack_buf) {
        stack_buf = static_cast<StackType_t *>(
            heap_caps_malloc(kQrStackWords * sizeof(StackType_t),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (!stack_buf) {
        ESP_LOGE(kTag, "PSRAM alloc failed for task stack");
        snprintf(s_error, sizeof(s_error), "任务栈分配失败");
        return false;
    }
    // ★ TCB 必须清零再复用（2026-09-16 崩溃实测）
    memset(&tcb, 0, sizeof(tcb));
    TaskHandle_t handle = xTaskCreateStaticPinnedToCore(
        qr_login_task, "qr_login", kQrStackWords, nullptr, 3,
        stack_buf, &tcb, 1);
    if (!handle) {
        ESP_LOGE(kTag, "xTaskCreateStaticPinnedToCore failed");
        snprintf(s_error, sizeof(s_error), "任务创建失败");
        return false;
    }
    s_task_handle = handle;
    return true;
}

void xiaomi_login_qr_stop()
{
    s_stop_requested = true;
    s_login_url[0] = '\0';
    s_lp_url[0] = '\0';

    // 等待任务自行退出（最长等 3s：长轮询 25s timeout + 300ms delay，但
    // stop_requested 会让下一次循环提前退出，实际最多等一个 HTTP timeout）
    if (s_task_handle) {
        for (int i = 0; i < 30; i++) {
            eTaskState st = eTaskGetState(s_task_handle);
            if (st == eDeleted || st == eInvalid) {
                s_task_handle = nullptr;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        if (s_task_handle) {
            ESP_LOGW(kTag, "task did not exit in time, forcing delete");
            vTaskDelete(s_task_handle);
            s_task_handle = nullptr;
        }
    }
    s_status = XiaomiLoginQrStatus::kIdle;
}

XiaomiLoginQrStatus xiaomi_login_qr_status()
{
    return s_status;
}

const char *xiaomi_login_qr_url()
{
    return s_login_url;
}

const char *xiaomi_login_qr_error()
{
    return s_error;
}

void xiaomi_login_qr_save_credentials()
{
    ESP_LOGI(kTag, "UI save: serviceToken len=%d", (int)strlen(g_save_token));
    xiaomi_note_save_service_token(g_save_token);
    ESP_LOGI(kTag, "UI save: serviceToken done");
    xiaomi_note_save_ssecurity(g_save_ssec);
    ESP_LOGI(kTag, "UI save: ssecurity=%s", g_save_ssec);
    xiaomi_note_save_cuser_id(g_save_cuid);
    ESP_LOGI(kTag, "UI save: cUserId=%s", g_save_cuid);
    // ★ passToken + userId 必须一并保存：serviceToken ~24h 过期，
    //   passToken 长期有效，过期后用它走 Phase1/Phase2 自动换新 serviceToken，
    //   否则用户每天都要重新扫码。
    xiaomi_note_save_pass_token(s_pass_token);
    xiaomi_note_save_user_id(s_user_id);
    ESP_LOGI(kTag, "UI save: passToken len=%d userId=%s",
             (int)strlen(s_pass_token), s_user_id);
    ESP_LOGI(kTag, "credentials saved to NVS from UI task");
    s_status = XiaomiLoginQrStatus::kSuccess;
}

// ── 凭据自动刷新 ─────────────────────────────────────────────────
// serviceToken ~24h 过期；passToken 长期有效。过期后用 passToken 走
// Phase1/Phase2 换新 serviceToken，免去用户每天重新扫码。
bool xiaomi_auth_refresh()
{
    static EXT_RAM_BSS_ATTR char pass_token[1024];
    static char user_id[32];
    static EXT_RAM_BSS_ATTR char service_token[1024];
    static EXT_RAM_BSS_ATTR char ssecurity_out[256];
    static char cuser_id_out[64];

    memset(pass_token, 0, sizeof(pass_token));
    memset(user_id, 0, sizeof(user_id));
    if (!xiaomi_note_load_pass_token(pass_token, sizeof(pass_token)) ||
        !xiaomi_note_load_user_id(user_id, sizeof(user_id))) {
        ESP_LOGW(kTag, "auth refresh: passToken/userId not in NVS, need QR re-login");
        return false;
    }
    if (!pass_token[0] || !user_id[0]) {
        ESP_LOGW(kTag, "auth refresh: passToken or userId empty");
        return false;
    }

    // cUserId 从 NVS 取（Phase1 可能返回新值，也写回）
    static char cuser_id[64];
    memset(cuser_id, 0, sizeof(cuser_id));
    xiaomi_note_load_cuser_id(cuser_id, sizeof(cuser_id));

    ESP_LOGI(kTag, "auth refresh: exchanging passToken (len=%d) for new serviceToken",
             (int)strlen(pass_token));

    // 复用登录时的 Phase1/Phase2 换取逻辑
    memset(service_token, 0, sizeof(service_token));
    memset(ssecurity_out, 0, sizeof(ssecurity_out));
    memset(cuser_id_out, 0, sizeof(cuser_id_out));
    if (!step_exchange_token(pass_token, user_id, cuser_id,
                             service_token, sizeof(service_token),
                             ssecurity_out, sizeof(ssecurity_out),
                             cuser_id_out, sizeof(cuser_id_out))) {
        ESP_LOGW(kTag, "auth refresh: token exchange failed");
        return false;
    }

    // 新凭据写回 NVS
    xiaomi_note_save_service_token(service_token);
    xiaomi_note_save_ssecurity(ssecurity_out);
    if (cuser_id_out[0]) {
        xiaomi_note_save_cuser_id(cuser_id_out);
    }
    ESP_LOGI(kTag, "auth refresh OK: new serviceToken len=%d",
             (int)strlen(service_token));
    return true;
}
