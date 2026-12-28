// 小米笔记 API 客户端实现 — TLS + 参数加密 + 分帧解析。
#include "xiaomi_note_client.h"

#include "app_metadata.h"
#include "network_json_root.h"
#include "scoped_heap_buffer.h"
#include "scoped_http_client.h"
#include "xiaomi_note_crypto.h"
#include "xiaomi_note_state.h"
#include "xiaomi_login_qr.h"
#include "xiaomi_todo_xfer.h"
#include "note_persistence.h"

#include "cJSON.h"
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_tls.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <lwip/dns.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>

#include <inttypes.h>
#include <string.h>
#include <strings.h>

#include <atomic>

using namespace xiaomi_note_crypto;

const char *const kNoteApiBasePath = "/mic/note/pc/v3.1/user";
const char *const kTodoApiPath = "/mic/todo/pc/v1/user/records";

namespace {
std::atomic<bool> s_todo_fetch_succeeded{false};
constexpr const char *kNoteApiHost = "noteapi.micloud.xiaomi.net";
constexpr const char *kNoteApiIp = "220.181.52.214";
constexpr const char *kUserAgent =
    "APP/Xiaomi miclaw APPV/0.0.1-beta.114+a3e3203f "
    "Chrome/144.0.7559.111";

constexpr const uint8_t kAesIv[16] = {
    '0', '1', '0', '2', '0', '3', '0', '4',
    '0', '5', '0', '6', '0', '7', '0', '8'};

constexpr size_t kResponseBufSize = 256 * 1024;  // 256KB PSRAM (freed early in parse, peak ≤ 256KB)
constexpr size_t kUrlBufSize = 2048;
constexpr size_t kCookieBufSize = 1536;
constexpr size_t kCredentialBufSize = 512;
constexpr size_t kSignatureBufSize = 128;
constexpr size_t kHexBufSize = 512;

#define NOTE_API_LOG_FMT "noteapi %s: %s"

// ★ 内部别名，等于头文件里公开的 XiaomiNoteContentCredential。
//   同一个类型才能直接把预载凭据传给 noteapi_* 系列函数，避免强转。
using NoteApiCredentials = XiaomiNoteContentCredential;

static_assert(XiaomiNoteContentCredential::kFieldSize == kCredentialBufSize,
              "credential field size must match kCredentialBufSize");

bool load_credentials(NoteApiCredentials *cred)
{
    return xiaomi_note_load_service_token(cred->service_token, sizeof(cred->service_token)) &&
           xiaomi_note_load_ssecurity(cred->ssecurity, sizeof(cred->ssecurity)) &&
           xiaomi_note_load_cuser_id(cred->cuser_id, sizeof(cred->cuser_id));
}


// URL-encode a value into out_buf (RFC 3986 unreserved only).
// Encodes everything except A-Z, a-z, 0-9, -, _, ., ~
// This matches Python's urllib.parse.quote(safe='').
size_t url_encode(const char *in, char *out_buf, size_t out_size)
{
    if (!in || !out_buf || out_size < 2) return 0;
    const char *hex = "0123456789ABCDEF";
    size_t pos = 0;
    for (const char *p = in; *p && pos + 4 < out_size; p++) {
        unsigned char c = static_cast<unsigned char>(*p);
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out_buf[pos++] = static_cast<char>(c);
        } else {
            out_buf[pos++] = '%';
            out_buf[pos++] = hex[c >> 4];
            out_buf[pos++] = hex[c & 0x0F];
        }
    }
    out_buf[pos] = '\0';
    return pos;
}

// Encrypt a parameter value with AES and return base64-encoded result.
// Returns bytes written to out_b64 (excluding NUL), 0 on failure.
size_t encrypt_param_b64(const char *value, const char *ssecurity,
                         char *out_b64, size_t out_b64_size)
{
    if (!value || !ssecurity || !out_b64) return 0;

    // Decode ssecurity from base64 to get AES key
    uint8_t key[16];
    size_t key_len = base64_decode(ssecurity, strlen(ssecurity), key, sizeof(key));
    if (key_len != 16) return 0;

    // AES-CBC encrypt
    size_t vlen = strlen(value);
    size_t padded_len = ((vlen / 16) + 1) * 16;
    ScopedHeapBuffer<uint8_t> enc_buf(padded_len);
    if (!enc_buf) return 0;

    size_t enc_len = aes_cbc_encrypt(key, sizeof(key), kAesIv,
                                     reinterpret_cast<const uint8_t *>(value), vlen,
                                     enc_buf.get(), padded_len);
    if (enc_len == 0) return 0;

    // Base64 encode
    return base64_encode(enc_buf.get(), enc_len, out_b64, out_b64_size);
}

// Build the cookie header value.
size_t build_cookies(const NoteApiCredentials *cred,
                     char *out, size_t out_size)
{
    int n = snprintf(out, out_size, "serviceToken=%s; cUserId=%s",
                     cred->service_token, cred->cuser_id);
    return n > 0 && static_cast<size_t>(n) < out_size ? n : 0;
}

// Build common query parameters (_apkversion, _count, etc.)
// Returns the number of param entries written.
//
// ★ `_count` 必须是【进程级单调递增】的请求序号，不能在 GET/POST 之间
//   各用独立计数器。Python 侧 `Client._count` 就是 Client 级共享计数器
//   （noteapi_pc.py:117-125，get 与 post_form 共用）。实测 2026-09-15：
//   写回用独立计数器时首次即 _count=1，服务端判为重放并恒返回
//   {"code":-1,"reason":"服务维护中,请等待","retriable":true}；
//   而 Python 侧同 eTag、同路径写回 code=0 成功 —— 差异仅在序号连续性。
uint32_t s_noteapi_request_seq = 0;

uint32_t noteapi_next_request_seq()
{
    return ++s_noteapi_request_seq;
}

size_t build_common_params(const char **keys, const char **values,
                           size_t max_params, uint32_t count)
{
    static char s_count_buf[12];
    snprintf(s_count_buf, sizeof(s_count_buf), "%" PRIu32, count);

    size_t n = 0;
    auto add = [&](const char *k, const char *v) {
        if (n < max_params) {
            keys[n] = k;
            values[n] = v;
            n++;
        }
    };
    add("_apkversion", "4.3.5");
    add("_apkversioncode", "43005");
    add("_backend", "false");
    add("_delta", "0");
    add("_count", s_count_buf);
    return n;
}

// Join parameters into a `k=v&k=v` form string.
// Keys are emitted verbatim (all callers use ASCII literals); values are
// URL-encoded — this mirrors Python's urllib.parse.quote(value, safe='').
// Returns bytes written to out (excluding NUL).
size_t build_encoded_form(const char **keys, const char **values, size_t count,
                          char *out, size_t out_size)
{
    if (!out || out_size < 2) return 0;
    size_t pos = 0;
    for (size_t i = 0; i < count && pos < out_size - 4; i++) {
        if (i > 0) out[pos++] = '&';
        const size_t klen = strlen(keys[i]);
        if (pos + klen < out_size) {
            memcpy(out + pos, keys[i], klen);
            pos += klen;
        }
        out[pos++] = '=';
        const size_t remaining = out_size > pos ? out_size - pos - 1 : 0;
        pos += url_encode(values[i], out + pos, remaining);
    }
    out[pos] = '\0';
    return pos;
}

// Perform an HTTP request with the noteapi protocol.
// `method` is "GET" or "POST"; both sign the same param set, but only GET
// carries it in the query string — POST puts the identical form string in the
// body behind a Content-Length, matching the PC tool byte-for-byte.
// Uses esp_tls directly for full control over SNI and request format.
// Response body is written to resp_buf. Returns bytes read, 0 on failure.
// Large buffers are heap-allocated to avoid stack overflow in FreeRTOS tasks.
size_t noteapi_request(const char *method,
                       const NoteApiCredentials *cred,
                       const char *path,
                       const char **extra_keys, const char **extra_values,
                       size_t extra_count,
                       uint32_t request_count,
                       char *resp_buf, size_t resp_buf_size)
{
    const bool is_post = (method && strcmp(method, "POST") == 0);

    // Prepare param arrays: common + extra + signature
    constexpr size_t kMaxParams = 32;
    const char *keys[kMaxParams];
    const char *values[kMaxParams];
    size_t param_count = build_common_params(keys, values, kMaxParams - extra_count - 1, request_count);

    // Add extra params (already encrypted by caller)
    for (size_t i = 0; i < extra_count && param_count < kMaxParams - 1; i++) {
        keys[param_count] = extra_keys[i];
        values[param_count] = extra_values[i];
        param_count++;
    }

    // Compute signature (small, keep on stack).
    // ★ 签名覆盖【加密后的原值】，不做 url_encode —— 与 body 编码是两层，
    //   混淆顺序会导致服务端签名校验失败。GET/POST 签名算法完全一致。
    char sig_buf[kSignatureBufSize];
    size_t sig_len = sign_request(is_post ? "POST" : "GET", path, keys, values,
                                  param_count, cred->ssecurity, sig_buf,
                                  sizeof(sig_buf));
    if (sig_len == 0) {
        ESP_LOGW(TAG, NOTE_API_LOG_FMT, "sign", "signature computation failed");
        return 0;
    }
    keys[param_count] = "signature";
    values[param_count] = sig_buf;
    param_count++;

    // Heap-allocate large buffers to avoid stack overflow
    ScopedHeapBuffer<char> query_heap(kUrlBufSize);
    ScopedHeapBuffer<char> cookie_heap(kCookieBufSize);
    ScopedHeapBuffer<char> req_heap(8192);
    if (!query_heap || !cookie_heap || !req_heap) {
        ESP_LOGW(TAG, NOTE_API_LOG_FMT, "alloc", "heap buffer alloc failed");
        return 0;
    }
    char *query_buf = query_heap.get();
    char *cookie_buf = cookie_heap.get();
    char *req_buf = req_heap.get();

    // Build form string (query for GET, body for POST)
    const size_t form_len =
        build_encoded_form(keys, values, param_count, query_buf, kUrlBufSize);

    // Build cookies
    build_cookies(cred, cookie_buf, kCookieBufSize);
    ESP_LOGI(TAG, "noteapi cookie: token_len=%d cuserId_len=%d cookie_len=%d",
             (int)strlen(cred->service_token), (int)strlen(cred->cuser_id),
             (int)strlen(cookie_buf));

    // Build the raw HTTP request — exactly matching PC tool format.
    int req_len = 0;
    if (is_post) {
        // POST: params in body. Content-Length must be the byte length of the
        // form string (already URL-encoded, so it is pure ASCII bytes).
        req_len = snprintf(req_buf, 8192,
            "POST %s HTTP/1.1\r\n"
            "Host: %s\r\n"
            "Cookie: %s\r\n"
            "User-Agent: %s\r\n"
            "X-XIAOMI-SUPPORT-REDIRECT: true\r\n"
            "Accept: */*\r\n"
            "Content-Type: application/x-www-form-urlencoded\r\n"
            "Content-Length: %u\r\n"
            "Connection: close\r\n"
            "\r\n"
            "%s",
            path, kNoteApiHost, cookie_buf, kUserAgent,
            (unsigned)form_len, query_buf);
    } else {
        req_len = snprintf(req_buf, 8192,
            "GET %s?%s HTTP/1.1\r\n"
            "Host: %s\r\n"
            "Cookie: %s\r\n"
            "User-Agent: %s\r\n"
            "X-XIAOMI-SUPPORT-REDIRECT: true\r\n"
            "Accept: */*\r\n"
            "Connection: close\r\n"
            "\r\n",
            path, query_buf, kNoteApiHost, cookie_buf, kUserAgent);
    }

    // 诊断日志：★ 不打完整请求 —— req_buf 含 `Cookie: serviceToken=<429 字节凭据>`，
    // 落盘串口日志等于泄漏账号会话。只留请求行与体长/头部形状，
    // 足以判断 "POST + Content-Length 是否吻合"，无法据此重建凭据。
    ESP_LOGI(TAG, "noteapi %s req: path=%s form_len=%u", is_post ? "POST" : "GET",
             path, (unsigned)form_len);

    if (req_len <= 0 || static_cast<size_t>(req_len) >= 8192) {
        ESP_LOGW(TAG, NOTE_API_LOG_FMT, "build", "request too large");
        return 0;
    }

    // Establish TLS connection with proper SNI.
    // esp_tls_conn_http_new() uses the hostname for both DNS and SNI.
    // If DNS fails, fall back to IP with manual SNI via common_name.
    esp_tls_cfg_t tls_cfg = {};
    tls_cfg.crt_bundle_attach = esp_crt_bundle_attach;
    tls_cfg.timeout_ms = 25000;

    char host_url[256];
    snprintf(host_url, sizeof(host_url), "https://%s", kNoteApiHost);

    esp_tls_t *tls = esp_tls_conn_http_new(host_url, &tls_cfg);
    if (!tls) {
        // Fallback: connect via IP with common_name for SNI
        ESP_LOGW(TAG, "noteapi tls: hostname connect failed, trying IP fallback");
        char ip_url[128];
        snprintf(ip_url, sizeof(ip_url), "https://%s", kNoteApiIp);
        tls_cfg.common_name = kNoteApiHost;
        tls_cfg.skip_common_name = false;
        tls = esp_tls_conn_http_new(ip_url, &tls_cfg);
        if (!tls) {
            ESP_LOGW(TAG, NOTE_API_LOG_FMT, "tls", "connection failed");
            return 0;
        }
    }

    // Send the raw HTTP request
    int written = 0;
    while (written < req_len) {
        int w = esp_tls_conn_write(tls, req_buf + written, req_len - written);
        if (w <= 0) {
            ESP_LOGW(TAG, NOTE_API_LOG_FMT, "write", "send failed");
            esp_tls_conn_destroy(tls);
            return 0;
        }
        written += w;
    }

    // Read the response
    size_t total_read = 0;
    while (total_read < resp_buf_size - 1) {
        int r = esp_tls_conn_read(tls, resp_buf + total_read,
                                   resp_buf_size - 1 - total_read);
        if (r < 0) {
            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
                continue;
            }
            break;
        }
        if (r == 0) break;
        total_read += r;
    }
    resp_buf[total_read] = '\0';
    esp_tls_conn_destroy(tls);

    if (total_read == 0) {
        ESP_LOGW(TAG, NOTE_API_LOG_FMT, "read", "no response data");
        return 0;
    }

    // Parse HTTP response: skip headers, return body only
    const char *body = strstr(resp_buf, "\r\n\r\n");
    if (!body) {
        ESP_LOGW(TAG, NOTE_API_LOG_FMT, "parse", "no header/body separator");
        return 0;
    }
    body += 4;
    size_t body_len = total_read - static_cast<size_t>(body - resp_buf);

    // Check for Transfer-Encoding: chunked and decode if present.
    // Chunked format: <hex_size>\r\n<data>\r\n ... 0\r\n\r\n
    // Also detect by body pattern: starts with hex digits + CRLF
    bool is_chunked = strstr(resp_buf, "Transfer-Encoding: chunked") != nullptr ||
                      strstr(resp_buf, "transfer-encoding: chunked") != nullptr;
    if (is_chunked) {
        // Decode chunked in-place
        const char *src = body;
        char *dst = const_cast<char *>(body);
        size_t decoded_len = 0;
        while (*src) {
            // Skip whitespace
            while (*src == '\r' || *src == '\n') src++;
            if (!*src) break;
            // Parse chunk size
            size_t chunk_size = 0;
            bool valid = false;
            while (*src && *src != '\r' && *src != '\n') {
                char c = *src;
                if (c >= '0' && c <= '9') chunk_size = chunk_size * 16 + (c - '0');
                else if (c >= 'a' && c <= 'f') chunk_size = chunk_size * 16 + (c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') chunk_size = chunk_size * 16 + (c - 'A' + 10);
                else break;
                valid = true;
                src++;
            }
            // Skip CRLF after size
            while (*src == '\r' || *src == '\n') src++;
            if (!valid || chunk_size == 0) break;
            // Bounds check: don't read past actual received data
            size_t src_offset = static_cast<size_t>(src - resp_buf);
            if (src_offset + chunk_size > total_read) {
                ESP_LOGW(TAG, "noteapi chunked: chunk_size=%d exceeds buffer at offset %d (total %d)",
                         (int)chunk_size, (int)src_offset, (int)total_read);
                break;
            }
            // Copy chunk data (in-place decode is safe since dst <= src)
            memcpy(dst + decoded_len, src, chunk_size);
            decoded_len += chunk_size;
            src += chunk_size;
            // Skip CRLF after data
            while (*src == '\r' || *src == '\n') src++;
        }
        body = dst;
        body_len = decoded_len;
        dst[decoded_len] = '\0';
    }

    // Check status code from first line
    int status_code = 0;
    if (sscanf(resp_buf, "HTTP/%*s %d", &status_code) == 1) {
        ESP_LOGI(TAG, "noteapi response: status=%d body_len=%d", status_code, body_len);
    }
    if (status_code != 200) {
        ESP_LOGW(TAG, "noteapi status: non-200 (%d) body=%.*s",
                 status_code, (int)body_len, body);
        // Move body to start of resp_buf for error inspection
        memmove(resp_buf, body, body_len);
        resp_buf[body_len] = '\0';
        return 0;
    }

    // Move body to start of resp_buf
    memmove(resp_buf, body, body_len);
    resp_buf[body_len] = '\0';
    return body_len;
}

// Thin wrappers so call sites read as the verb they mean.
// 401 自动刷新：serviceToken ~24h 过期，检测到 401 后用 passToken 走
// Phase1/Phase2 换新 serviceToken（参考 Do1e/mijia-api 的 _refresh_token），
// 重载凭据后重试一次。失败则返回 0 交给上层处理。
static bool noteapi_try_auth_refresh(NoteApiCredentials *cred)
{
    ESP_LOGI(TAG, "noteapi 401: attempting passToken refresh");
    if (!xiaomi_auth_refresh()) {
        ESP_LOGW(TAG, "noteapi 401: passToken refresh failed, need QR re-login");
        return false;
    }
    // 刷新后从 NVS 重载新凭据
    return load_credentials(cred);
}

size_t noteapi_get(const NoteApiCredentials *cred_in,
                   const char *path,
                   const char **extra_keys, const char **extra_values,
                   size_t extra_count,
                   uint32_t request_count,
                   char *resp_buf, size_t resp_buf_size)
{
    NoteApiCredentials cred = *cred_in;
    size_t len = noteapi_request("GET", &cred, path, extra_keys, extra_values,
                                 extra_count, request_count, resp_buf, resp_buf_size);
    if (len == 0 && noteapi_try_auth_refresh(&cred)) {
        len = noteapi_request("GET", &cred, path, extra_keys, extra_values,
                              extra_count, request_count, resp_buf, resp_buf_size);
    }
    return len;
}

size_t noteapi_post(const NoteApiCredentials *cred_in,
                    const char *path,
                    const char **extra_keys, const char **extra_values,
                    size_t extra_count,
                    uint32_t request_count,
                    char *resp_buf, size_t resp_buf_size)
{
    NoteApiCredentials cred = *cred_in;
    size_t len = noteapi_request("POST", &cred, path, extra_keys, extra_values,
                                 extra_count, request_count, resp_buf, resp_buf_size);
    if (len == 0 && noteapi_try_auth_refresh(&cred)) {
        len = noteapi_request("POST", &cred, path, extra_keys, extra_values,
                              extra_count, request_count, resp_buf, resp_buf_size);
    }
    return len;
}

// Streaming variant: reads response into a PSRAM buffer that grows on demand.
// Starts at 32KB, doubles when remaining space < 4KB, caps at 512KB.
// Returns a heap-allocated buffer containing the HTTP body (caller must free).
// *out_body_len receives the body length. Returns nullptr on failure.
char *noteapi_get_streaming(const NoteApiCredentials *cred,
                            const char *path,
                            const char **extra_keys, const char **extra_values,
                            size_t extra_count,
                            uint32_t request_count,
                            size_t *out_body_len)
{
    if (out_body_len) *out_body_len = 0;

    // Prepare param arrays: common + extra + signature
    constexpr size_t kMaxParams = 32;
    const char *keys[kMaxParams];
    const char *values[kMaxParams];
    size_t param_count = build_common_params(keys, values, kMaxParams - extra_count - 1, request_count);

    for (size_t i = 0; i < extra_count && param_count < kMaxParams - 1; i++) {
        keys[param_count] = extra_keys[i];
        values[param_count] = extra_values[i];
        param_count++;
    }

    char sig_buf[kSignatureBufSize];
    size_t sig_len = sign_request("GET", path, keys, values, param_count,
                                  cred->ssecurity, sig_buf, sizeof(sig_buf));
    if (sig_len == 0) return nullptr;
    keys[param_count] = "signature";
    values[param_count] = sig_buf;
    param_count++;

    ScopedHeapBuffer<char> query_heap(kUrlBufSize);
    ScopedHeapBuffer<char> cookie_heap(kCookieBufSize);
    ScopedHeapBuffer<char> req_heap(8192);
    if (!query_heap || !cookie_heap || !req_heap) return nullptr;
    char *query_buf = query_heap.get();
    char *cookie_buf = cookie_heap.get();
    char *req_buf = req_heap.get();

    // Build query string
    build_encoded_form(keys, values, param_count, query_buf, kUrlBufSize);

    build_cookies(cred, cookie_buf, kCookieBufSize);

    int req_len = snprintf(req_buf, 8192,
        "GET %s?%s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Cookie: %s\r\n"
        "User-Agent: %s\r\n"
        "X-XIAOMI-SUPPORT-REDIRECT: true\r\n"
        "Accept: */*\r\n"
        "Connection: close\r\n"
        "\r\n",
        path, query_buf, kNoteApiHost, cookie_buf, kUserAgent);

    if (req_len <= 0 || static_cast<size_t>(req_len) >= 8192) return nullptr;

    // TLS connect
    esp_tls_cfg_t tls_cfg = {};
    tls_cfg.crt_bundle_attach = esp_crt_bundle_attach;
    tls_cfg.timeout_ms = 25000;

    char host_url[256];
    snprintf(host_url, sizeof(host_url), "https://%s", kNoteApiHost);

    esp_tls_t *tls = esp_tls_conn_http_new(host_url, &tls_cfg);
    if (!tls) {
        ESP_LOGW(TAG, "noteapi streaming: hostname TLS failed, trying IP fallback");
        char ip_url[128];
        snprintf(ip_url, sizeof(ip_url), "https://%s", kNoteApiIp);
        tls_cfg.common_name = kNoteApiHost;
        tls_cfg.skip_common_name = false;
        tls = esp_tls_conn_http_new(ip_url, &tls_cfg);
        if (!tls) {
            ESP_LOGW(TAG, "noteapi streaming: TLS connection failed (both host & IP)");
            return nullptr;
        }
    }
    ESP_LOGI(TAG, "noteapi streaming: TLS connected, sending request (%d bytes)", req_len);

    // Send request
    int written = 0;
    while (written < req_len) {
        int w = esp_tls_conn_write(tls, req_buf + written, req_len - written);
        if (w <= 0) {
            ESP_LOGW(TAG, "noteapi streaming: write failed at %d/%d (w=%d)",
                     written, req_len, w);
            esp_tls_conn_destroy(tls);
            return nullptr;
        }
        written += w;
    }
    ESP_LOGI(TAG, "noteapi streaming: request sent (%d bytes)", written);

    // Streaming read: start at 32KB, grow as needed
    constexpr size_t kInitialBufSize = 32768;   // 32KB
    constexpr size_t kGrowThreshold = 4096;     // grow when < 4KB free
    constexpr size_t kMaxBufSize = 524288;      // 512KB cap

    size_t buf_cap = kInitialBufSize;
    char *buf = static_cast<char *>(heap_caps_malloc(buf_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) {
        ESP_LOGW(TAG, "noteapi streaming: initial alloc failed");
        esp_tls_conn_destroy(tls);
        return nullptr;
    }

    size_t total_read = 0;
    int idle_rounds = 0;  // 连续无数据轮数，防死循环
    while (true) {
        // 保证至少有 kGrowThreshold+1 字节可写空间，否则扩容
        if (buf_cap - total_read < kGrowThreshold + 1) {
            if (buf_cap >= kMaxBufSize) {
                ESP_LOGW(TAG, "noteapi streaming: hit max buffer %d, stopping read", (int)buf_cap);
                break;
            }
            size_t new_cap = buf_cap * 2;
            if (new_cap > kMaxBufSize) new_cap = kMaxBufSize;
            char *new_buf = static_cast<char *>(
                heap_caps_realloc(buf, new_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (!new_buf) {
                ESP_LOGW(TAG, "noteapi streaming: realloc %d->%d failed at %d bytes",
                         (int)buf_cap, (int)new_cap, (int)total_read);
                break;
            }
            buf = new_buf;
            buf_cap = new_cap;
            ESP_LOGI(TAG, "noteapi streaming: buffer grown to %d (read %d)",
                     (int)buf_cap, (int)total_read);
        }

        int r = esp_tls_conn_read(tls, buf + total_read, buf_cap - 1 - total_read);
        if (r < 0) {
            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
                // 非阻塞"稍后重试"：让出 CPU，给 TLS 握手/解密时间再读。
                vTaskDelay(pdMS_TO_TICKS(10));
                idle_rounds++;
                if (idle_rounds > 500) {  // ~5s 无数据，放弃
                    ESP_LOGW(TAG, "noteapi streaming: read stalled after %d bytes", (int)total_read);
                    break;
                }
                continue;
            }
            // 其它错误：如果已经读到数据，先保留（可能只是对端提前关连接），
            // 只有在零字节时才判定失败 —— 避免丢弃可用的部分响应。
            if (total_read > 0) {
                ESP_LOGW(TAG, "noteapi streaming: read error r=%d after %d bytes, keeping partial",
                         r, (int)total_read);
            } else {
                ESP_LOGW(TAG, "noteapi streaming: read error r=%d, no data", r);
            }
            break;
        }
        if (r == 0) break;
        total_read += r;
        idle_rounds = 0;  // 有数据，重置空闲计数
    }
    buf[total_read] = '\0';
    esp_tls_conn_destroy(tls);
    ESP_LOGI(TAG, "noteapi streaming: read loop done total_read=%d", (int)total_read);

    if (total_read == 0) {
        ESP_LOGW(TAG, "noteapi streaming: no data received");
        free(buf);
        return nullptr;
    }

    // Parse HTTP response: skip headers
    const char *body = strstr(buf, "\r\n\r\n");
    if (!body) {
        ESP_LOGW(TAG, "noteapi streaming: no header/body separator, total_read=%d", (int)total_read);
        free(buf);
        return nullptr;
    }
    body += 4;
    size_t body_len = total_read - static_cast<size_t>(body - buf);
    ESP_LOGI(TAG, "noteapi streaming: header_end at %d, raw_body_len=%d first_body_char=0x%02x",
             (int)(body - buf), (int)body_len, (unsigned char)(body_len > 0 ? body[0] : 0));

    // Chunked decoding
    bool is_chunked = strstr(buf, "Transfer-Encoding: chunked") != nullptr ||
                      strstr(buf, "transfer-encoding: chunked") != nullptr;
    ESP_LOGI(TAG, "noteapi streaming: is_chunked=%d", is_chunked);
    if (is_chunked) {
        const char *src = body;
        char *dst = const_cast<char *>(body);
        size_t decoded_len = 0;
        while (*src) {
            while (*src == '\r' || *src == '\n') src++;
            if (!*src) break;
            size_t chunk_size = 0;
            bool valid = false;
            while (*src && *src != '\r' && *src != '\n') {
                char c = *src;
                if (c >= '0' && c <= '9') chunk_size = chunk_size * 16 + (c - '0');
                else if (c >= 'a' && c <= 'f') chunk_size = chunk_size * 16 + (c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') chunk_size = chunk_size * 16 + (c - 'A' + 10);
                else break;
                valid = true;
                src++;
            }
            while (*src == '\r' || *src == '\n') src++;
            if (!valid || chunk_size == 0) break;
            size_t src_offset = static_cast<size_t>(src - buf);
            // 块不完整（响应被截断）：保留已解出的部分，不整个丢弃。
            size_t avail = (total_read > src_offset) ? (total_read - src_offset) : 0;
            if (chunk_size > avail) {
                ESP_LOGW(TAG, "noteapi streaming: truncated chunk need=%d avail=%d, keeping %d decoded",
                         (int)chunk_size, (int)avail, (int)decoded_len);
                if (avail > 0) {
                    memcpy(dst + decoded_len, src, avail);
                    decoded_len += avail;
                }
                break;
            }
            memcpy(dst + decoded_len, src, chunk_size);
            decoded_len += chunk_size;
            src += chunk_size;
            while (*src == '\r' || *src == '\n') src++;
        }
        body = dst;
        body_len = decoded_len;
        dst[decoded_len] = '\0';
    }

    // Check status code
    int status_code = 0;
    if (sscanf(buf, "HTTP/%*s %d", &status_code) == 1) {
        ESP_LOGI(TAG, "noteapi streaming: status=%d body_len=%d buf_cap=%d",
                 status_code, (int)body_len, (int)buf_cap);
    }
    if (status_code != 200) {
        ESP_LOGW(TAG, "noteapi streaming: non-200 (%d)", status_code);
        free(buf);
        return nullptr;
    }

    // Move body to start and shrink buffer
    memmove(buf, body, body_len);
    buf[body_len] = '\0';

    // Shrink to actual size (frees unused PSRAM)
    char *shrunk = static_cast<char *>(heap_caps_realloc(buf, body_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (shrunk) buf = shrunk;

    if (out_body_len) *out_body_len = body_len;
    return buf;
}

// Deframe the hex-length framed response body.
// Format: <hexlen>\r\n<data of hexlen bytes>\r\n — repeated per frame.
// Returns total bytes written to out_buf, 0 on failure.
size_t deframe_response(const char *body, char *out_buf, size_t out_size)
{
    if (!body || !out_buf) return 0;

    size_t out_pos = 0;
    const char *p = body;

    while (*p) {
        while (*p == '\r' || *p == '\n' || *p == ' ') p++;
        if (!*p) break;

        if (*p == '0' && (p[1] == '\r' || p[1] == '\n' || p[1] == '\0')) {
            p++;
            continue;
        }

        const char *hex_start = p;
        size_t hex_len = 0;
        bool is_hex = true;
        while (*p && *p != '\r' && *p != '\n') {
            char c = *p;
            if (c >= '0' && c <= '9') hex_len = hex_len * 16 + (c - '0');
            else if (c >= 'a' && c <= 'f') hex_len = hex_len * 16 + (c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') hex_len = hex_len * 16 + (c - 'A' + 10);
            else { is_hex = false; break; }
            p++;
        }
        while (*p == '\r' || *p == '\n') p++;

        if (is_hex && hex_len > 0 && hex_len < 100000) {
            size_t data_avail = strlen(p);
            if (data_avail >= hex_len) {
                if (out_pos + hex_len < out_size) {
                    memcpy(out_buf + out_pos, p, hex_len);
                    out_pos += hex_len;
                }
                p += hex_len;
                while (*p == '\r' || *p == '\n') p++;
                continue;
            }
        }

        // Not a valid frame — treat entire remaining data as content
        size_t remain = strlen(hex_start);
        if (out_pos + remain < out_size) {
            memcpy(out_buf + out_pos, hex_start, remain);
            out_pos += remain;
        }
        break;
    }

    out_buf[out_pos] = '\0';
    return out_pos;
}

// Parse the noteapi response: deframe → base64 decode → AES decrypt → JSON.
// body_owning: takes ownership of the response buffer (will be freed early
// to reduce peak PSRAM usage from 512KB to ~190KB).
// Returns a cJSON object (caller must free with cJSON_Delete), or nullptr.
cJSON *parse_note_response(char *body_owning, const char *ssecurity)
{
    if (!body_owning || !ssecurity) return nullptr;

    const char *trimmed = body_owning;
    while (*trimmed == ' ' || *trimmed == '\r' || *trimmed == '\n') trimmed++;

    // @json: prefix → plain JSON
    if (strncmp(trimmed, "@json:", 6) == 0) {
        cJSON *result = cJSON_Parse(trimmed + 6);
        free(body_owning);
        return result;
    }

    const size_t body_len = strlen(trimmed);
    ESP_LOGI(TAG, "noteapi parse: body_len=%d", (int)body_len);

    // Deframe into a buffer, then release the original resp_buf
    // to avoid holding both simultaneously (sequential, not simultaneous).
    ScopedHeapBuffer<char> deframe_buf(kResponseBufSize,
                                        HeapBufferInit::kZeroed,
                                        HeapBufferStorage::kPsramRequired);
    if (!deframe_buf) {
        ESP_LOGW(TAG, "noteapi parse: deframe buf alloc failed");
        free(body_owning);
        return nullptr;
    }
    // Copy trimmed portion before freeing the source
    size_t trimmed_len = body_len;
    if (trimmed_len >= kResponseBufSize) trimmed_len = kResponseBufSize - 1;
    memcpy(deframe_buf.get(), trimmed, trimmed_len);
    deframe_buf.get()[trimmed_len] = '\0';
    free(body_owning);  // release resp_buf — peak drops to deframe_buf only

    size_t deframe_len = deframe_response(deframe_buf.get(), deframe_buf.get(), kResponseBufSize);
    // deframe_response works in-place when src == dst: it reads hex frames and
    // compacts data forward. Safe because output is always ≤ input.
    ESP_LOGI(TAG, "noteapi parse: deframe_len=%d first_char=0x%02x('%.1s')",
             (int)deframe_len,
             (unsigned char)(deframe_len > 0 ? deframe_buf.get()[0] : 0),
             deframe_len > 0 ? deframe_buf.get() : "");
    if (deframe_len == 0) return nullptr;

    // Already JSON?
    if (deframe_buf.get()[0] == '{' || deframe_buf.get()[0] == '[') {
        ESP_LOGI(TAG, "noteapi parse: detected JSON, parsing directly");
        return cJSON_Parse(deframe_buf.get());
    }

    // Base64 decode
    ScopedHeapBuffer<uint8_t> cipher_buf(deframe_len);
    if (!cipher_buf) {
        ESP_LOGW(TAG, "noteapi parse: cipher buf alloc failed (%d)", (int)deframe_len);
        return nullptr;
    }
    size_t cipher_len = base64_decode(deframe_buf.get(), deframe_len,
                                      cipher_buf.get(), deframe_len);
    ESP_LOGI(TAG, "noteapi parse: cipher_len=%d", (int)cipher_len);
    if (cipher_len == 0) return nullptr;
    deframe_buf.reset();  // free 128KB before AES

    // AES decrypt
    uint8_t key[16];
    size_t key_len = base64_decode(ssecurity, strlen(ssecurity), key, sizeof(key));
    ESP_LOGI(TAG, "noteapi parse: key_len=%d", (int)key_len);
    if (key_len != 16) return nullptr;

    ScopedHeapBuffer<uint8_t> plain_buf(cipher_len + 1);
    if (!plain_buf) {
        ESP_LOGW(TAG, "noteapi parse: plain buf alloc failed (%d)", (int)(cipher_len + 1));
        return nullptr;
    }
    size_t plain_len = aes_cbc_decrypt(key, sizeof(key), kAesIv,
                                       cipher_buf.get(), cipher_len,
                                       plain_buf.get(), cipher_len);
    ESP_LOGI(TAG, "noteapi parse: plain_len=%d", (int)plain_len);
    if (plain_len == 0) return nullptr;
    cipher_buf.reset();  // free cipher before cJSON allocates
    plain_buf.get()[plain_len] = '\0';

    cJSON *result = cJSON_Parse(reinterpret_cast<const char *>(plain_buf.get()));
    ESP_LOGI(TAG, "noteapi parse: cJSON=%s first40=%.40s",
             result ? "ok" : "null",
             reinterpret_cast<const char *>(plain_buf.get()));
    return result;
}

// Extract note entries from the parsed JSON and write to snapshot.
// Caller must manage snapshot lifecycle (begin_write/set_count/end_write).
size_t extract_notes(const cJSON *root, size_t start_index = 0)
{
    if (!root) return 0;

    // Navigate: root → data → data → entries
    const cJSON *data1 = cJSON_GetObjectItem(root, "data");
    if (!data1) return 0;
    const cJSON *data2 = cJSON_GetObjectItem(data1, "data");
    if (!data2) data2 = data1; // Some responses have flat structure
    const cJSON *entries = cJSON_GetObjectItem(data2, "entries");
    if (!entries || !cJSON_IsArray(entries)) return 0;

    size_t count = cJSON_GetArraySize(entries);
    if (count > kXiaomiNoteMaxEntries - start_index)
        count = kXiaomiNoteMaxEntries - start_index;

    size_t written = 0;  // 实际写入数（跳过云端已删除项）
    for (size_t i = 0; i < count; i++) {
        const cJSON *item = cJSON_GetArrayItem(entries, i);
        if (!item) continue;

        XiaomiNoteEntry entry = {};

        // id — must be string (Snowflake > 2^53)
        const cJSON *id = cJSON_GetObjectItem(item, "id");
        if (id) {
            if (cJSON_IsString(id)) {
                strncpy(entry.id, id->valuestring, sizeof(entry.id) - 1);
            } else if (cJSON_IsNumber(id)) {
                snprintf(entry.id, sizeof(entry.id), "%lld",
                         static_cast<long long>(id->valuedouble));
            }
        }

        // subject
        const cJSON *subject = cJSON_GetObjectItem(item, "subject");
        if (subject && cJSON_IsString(subject)) {
            strncpy(entry.subject, subject->valuestring, sizeof(entry.subject) - 1);
        }

        // snippet
        const cJSON *snippet = cJSON_GetObjectItem(item, "snippet");
        if (snippet && cJSON_IsString(snippet)) {
            strncpy(entry.snippet, snippet->valuestring, sizeof(entry.snippet) - 1);
        } else {
            // Fallback: build snippet from content (first 128 chars, newlines → space)
            const cJSON *content = cJSON_GetObjectItem(item, "content");
            if (content && cJSON_IsString(content)) {
                size_t si = 0;
                for (const char *p = content->valuestring; *p && si < sizeof(entry.snippet) - 1; p++) {
                    entry.snippet[si++] = (*p == '\n' || *p == '\r') ? ' ' : *p;
                }
                entry.snippet[si] = '\0';
            }
        }

        // modifyDate (ms epoch)
        const cJSON *modify = cJSON_GetObjectItem(item, "modifyDate");
        if (modify && cJSON_IsNumber(modify)) {
            entry.modify_date = static_cast<uint32_t>(modify->valuedouble / 1000);
        }

        // createDate (ms epoch)
        const cJSON *create = cJSON_GetObjectItem(item, "createDate");
        if (create && cJSON_IsNumber(create)) {
            entry.create_date = static_cast<uint32_t>(create->valuedouble / 1000);
        }

        // status — 实测是字符串 ("normal" / "deleted" / "trashed")，不是数字。
        // 云端删除的条目必须本地跟着删除，否则会一直残留在列表里。
        bool is_deleted = false;
        const cJSON *status = cJSON_GetObjectItem(item, "status");
        if (status) {
            if (cJSON_IsNumber(status)) {
                entry.status = static_cast<uint8_t>(status->valueint);
                is_deleted = (status->valueint != 0);
            } else if (cJSON_IsString(status)) {
                const char *sv = status->valuestring;
                is_deleted = (strcasecmp(sv, "deleted") == 0) ||
                             (strcasecmp(sv, "trashed") == 0) ||
                             (strcasecmp(sv, "purged") == 0);
                entry.status = is_deleted ? 1 : 0;
            }
        }
        if (is_deleted) {
            continue;  // 跳过云端已删除条目
        }

        // type: 0=note, 1=todo
        const cJSON *type = cJSON_GetObjectItem(item, "type");
        if (type && cJSON_IsNumber(type)) {
            entry.type = static_cast<uint8_t>(type->valueint);
        }

        xiaomi_note_snapshot_write_entry(start_index + written, &entry);
        written++;
    }

    return written;
}

// Extract todo entries from the parsed JSON and append to snapshot.
// Todo response: data.records[].contentJson.entity.{subject,content,plainText,status,...}
size_t extract_todos(const cJSON *root, size_t start_index)
{
    if (!root) return start_index;

    const cJSON *data1 = cJSON_GetObjectItem(root, "data");
    if (!data1) return start_index;
    const cJSON *records = cJSON_GetObjectItem(data1, "records");
    if (!records || !cJSON_IsArray(records)) return start_index;

    size_t count = start_index;
    int array_size = cJSON_GetArraySize(records);
    for (int i = 0; i < array_size && count < kXiaomiNoteMaxEntries; i++) {
        const cJSON *record = cJSON_GetArrayItem(records, i);
        if (!record) continue;

        // Navigate: record.contentJson.entity
        const cJSON *content_json = cJSON_GetObjectItem(record, "contentJson");
        if (!content_json) continue;
        const cJSON *entity = cJSON_GetObjectItem(content_json, "entity");
        if (!entity) entity = content_json;  // Fallback: flat structure

        XiaomiNoteEntry entry = {};
        entry.type = kNoteTypeTodo;  // Mark as todo
        entry.is_finish = 0;

        // 清单待办（checklist）解析。
        // 结构: content 是 JSON → {"title":.., "isExpand":..,
        //        "subTodoEntities":[{"content":"..","isFinish":true/false}, ..]}
        // 与简单待办（content 就是纯文本）不同，必须先探出 subTodoEntities。
        //
        // 同步（非阻塞、非递归）产物:
        //   s_subitem_count / s_subitem_len / s_subitem_done / s_subitem_text
        // 由下面的 snippet 组装逻辑消费。
        static int s_subitem_count = 0;
        static uint8_t s_subitem_len[kXiaomiTodoMaxSubItems] = {};
        static bool s_subitem_done[kXiaomiTodoMaxSubItems] = {};
        static char s_subitem_text[kXiaomiTodoMaxSubItems * (kXiaomiTodoSubItemMaxLen + 1)] = {};
        s_subitem_count = 0;
        memset(s_subitem_len, 0, sizeof(s_subitem_len));
        memset(s_subitem_done, 0, sizeof(s_subitem_done));
        memset(s_subitem_text, 0, sizeof(s_subitem_text));

        {
            const cJSON *content_field = cJSON_GetObjectItem(entity, "content");
            const char *raw_content =
                (content_field && cJSON_IsString(content_field))
                    ? content_field->valuestring
                    : nullptr;

            if (raw_content && raw_content[0] == '{') {
                // ★ 关键：content 是字符串，不是 JSON 对象，必须 cJSON_Parse
                cJSON *parsed = cJSON_Parse(raw_content);
                if (parsed) {
                    const cJSON *subs = cJSON_GetObjectItem(parsed, "subTodoEntities");
                    if (subs && cJSON_IsArray(subs)) {
                        int n = cJSON_GetArraySize(subs);
                        int out_pos = 0;
                        for (int k = 0; k < n && s_subitem_count < (int)kXiaomiTodoMaxSubItems; k++) {
                            const cJSON *sub = cJSON_GetArrayItem(subs, k);
                            if (!sub) continue;

                            const cJSON *sc = cJSON_GetObjectItem(sub, "content");
                            const char *text = (sc && cJSON_IsString(sc)) ? sc->valuestring : "";
                            if (!text[0]) continue;

                            const cJSON *sf = cJSON_GetObjectItem(sub, "isFinish");
                            bool done = false;
                            if (sf && cJSON_IsBool(sf)) {
                                done = cJSON_IsTrue(sf);
                            } else if (sf && cJSON_IsNumber(sf)) {
                                done = (sf->valueint != 0);
                            }

                            // 截断到 kXiaomiTodoSubItemMaxLen 字节（UTF-8 安全：回退到边界）
                            size_t tl = strlen(text);
                            if (tl > kXiaomiTodoSubItemMaxLen) {
                                tl = kXiaomiTodoSubItemMaxLen;
                                while (tl > 0 && (static_cast<unsigned char>(text[tl]) & 0xC0) == 0x80) {
                                    tl--;  // 不切断多字节序列
                                }
                            }
                            memcpy(&s_subitem_text[out_pos], text, tl);
                            out_pos += tl;
                            s_subitem_text[out_pos++] = '\0';

                            s_subitem_len[s_subitem_count] = static_cast<uint8_t>(tl);
                            s_subitem_done[s_subitem_count] = done;
                            s_subitem_count++;
                        }
                    }

                    // 清单的标题在 content.title，entity.subject 常为空
                    const cJSON *t = cJSON_GetObjectItem(parsed, "title");
                    if (t && cJSON_IsString(t) && t->valuestring[0]) {
                        strncpy(entry.subject, t->valuestring, sizeof(entry.subject) - 1);
                    }
                    cJSON_Delete(parsed);
                }
            }
        }
        if (s_subitem_count > 0) {
            entry.type = kNoteTypeTodoChecklist;
        }

        // id from record level
        const cJSON *id = cJSON_GetObjectItem(record, "id");
        if (id) {
            if (cJSON_IsString(id)) {
                strncpy(entry.id, id->valuestring, sizeof(entry.id) - 1);
            } else if (cJSON_IsNumber(id)) {
                snprintf(entry.id, sizeof(entry.id), "%lld",
                         static_cast<long long>(id->valuedouble));
            }
        }

        // subject
        const cJSON *subject = cJSON_GetObjectItem(entity, "subject");
        if (subject && cJSON_IsString(subject)) {
            strncpy(entry.subject, subject->valuestring, sizeof(entry.subject) - 1);
        }

        // snippet 组装：清单待办走子项视图，简单待办沿用 plainText/content。
        // 布局: snippet[0] = 子项数量 (1..kXiaomiTodoMaxSubItems)
        //       snippet[1..N] = 每个子项的字节长度
        //       snippet[1+N ..] = 完成位图（每子项 1 字节: 0/1）
        //       其余 = 一段段子项文本（各以 '\0' 结尾）
        if (s_subitem_count > 0) {
            size_t si = 0;
            entry.snippet[si++] = static_cast<char>(s_subitem_count);
            for (int k = 0; k < s_subitem_count; k++) {
                entry.snippet[si++] = static_cast<char>(s_subitem_len[k]);
            }
            for (int k = 0; k < s_subitem_count; k++) {
                entry.snippet[si++] = s_subitem_done[k] ? 1 : 0;
            }
            // 逐段复制文本（含各自结尾 '\0'），留 1 字节给整体结尾
            size_t src = 0;
            for (int k = 0; k < s_subitem_count && si < sizeof(entry.snippet) - 1; k++) {
                size_t n = s_subitem_len[k];
                if (si + n + 1 >= sizeof(entry.snippet)) break;
                memcpy(&entry.snippet[si], &s_subitem_text[src], n);
                si += n;
                entry.snippet[si++] = '\0';  // 段间分隔
                src += s_subitem_len[k] + 1;
            }
            entry.snippet[si] = '\0';
        } else {
            const cJSON *plain = cJSON_GetObjectItem(entity, "plainText");
            if (plain && cJSON_IsString(plain) && plain->valuestring[0]) {
                size_t si = 0;
                for (const char *p = plain->valuestring; *p && si < sizeof(entry.snippet) - 1; p++) {
                    entry.snippet[si++] = (*p == '\n' || *p == '\r') ? ' ' : *p;
                }
                entry.snippet[si] = '\0';
            } else {
                const cJSON *content = cJSON_GetObjectItem(entity, "content");
                if (content && cJSON_IsString(content)) {
                    size_t si = 0;
                    for (const char *p = content->valuestring; *p && si < sizeof(entry.snippet) - 1; p++) {
                        entry.snippet[si++] = (*p == '\n' || *p == '\r') ? ' ' : *p;
                    }
                    entry.snippet[si] = '\0';
                }
            }
        }

        // modifyDate
        const cJSON *modify = cJSON_GetObjectItem(entity, "modifyDate");
        if (modify && cJSON_IsNumber(modify)) {
            entry.modify_date = static_cast<uint32_t>(modify->valuedouble / 1000);
        }

        // createDate
        const cJSON *create = cJSON_GetObjectItem(entity, "createTime");
        if (create && cJSON_IsNumber(create)) {
            entry.create_date = static_cast<uint32_t>(create->valuedouble / 1000);
        }

        // ★ status(删除) 与 isFinish(完成) 是两个正交字段，绝不能混用：
        //   status  : "normal" / "deleted"  —— 决定这条是否还存在
        //   isFinish: 0/1 或 true/false     —— 决定待办是否已完成
        // 早期代码把 isFinish 写进 status，导致已完成待办被当成已删除。
        bool todo_deleted = false;

        // 删除状态优先取 record 级（服务端权威），再回退 entity 级
        const cJSON *status = cJSON_GetObjectItem(record, "status");
        if (!status) status = cJSON_GetObjectItem(entity, "status");
        if (status) {
            if (cJSON_IsNumber(status)) {
                todo_deleted = (status->valueint != 0);
            } else if (cJSON_IsString(status)) {
                const char *sv = status->valuestring;
                todo_deleted = (strcasecmp(sv, "deleted") == 0) ||
                               (strcasecmp(sv, "trashed") == 0) ||
                               (strcasecmp(sv, "purged") == 0);
            }
        }
        entry.status = todo_deleted ? 1 : 0;

        // 完成状态：entity.isFinish（注意不是恒 false 的 is_finish）
        const cJSON *finish = cJSON_GetObjectItem(entity, "isFinish");
        if (finish) {
            if (cJSON_IsNumber(finish)) {
                entry.is_finish = (finish->valueint != 0) ? 1 : 0;
            } else if (cJSON_IsBool(finish)) {
                entry.is_finish = cJSON_IsTrue(finish) ? 1 : 0;
            }
        }
        // 清单：全部子项完成才算完成（与手机端一致）
        if (s_subitem_count > 0) {
            bool all_done = true;
            for (int k = 0; k < s_subitem_count; k++) {
                if (!s_subitem_done[k]) { all_done = false; break; }
            }
            entry.is_finish = all_done ? 1 : 0;
        }

        // ★ 提醒时间（2026-09-27）：entity.remindTime (epoch ms) → reserved[0..3]
        //   判据：remindTime > 0 且 remindType != 0 表示有提醒。
        //   存 epoch 秒（uint32 LE）到 reserved[0..3]，reserved[4] 存 remindType。
        {
            entry.reserved[0] = entry.reserved[1] =
                entry.reserved[2] = entry.reserved[3] = 0;
            entry.reserved[4] = 0;
            const cJSON *rt = cJSON_GetObjectItem(entity, "remindTime");
            const cJSON *rtt = cJSON_GetObjectItem(entity, "remindType");
            if (rt && cJSON_IsNumber(rt) && rt->valuedouble > 0) {
                const uint32_t remind_sec =
                    static_cast<uint32_t>(rt->valuedouble / 1000.0);
                entry.reserved[0] = (uint8_t)(remind_sec & 0xFF);
                entry.reserved[1] = (uint8_t)((remind_sec >> 8) & 0xFF);
                entry.reserved[2] = (uint8_t)((remind_sec >> 16) & 0xFF);
                entry.reserved[3] = (uint8_t)((remind_sec >> 24) & 0xFF);
                entry.reserved[4] = (rtt && cJSON_IsNumber(rtt))
                                       ? (uint8_t)rtt->valueint : 2;
            }
        }
        if (todo_deleted) continue;

        // ★ 写回素材登记（阶段B）：把 entity 原文 + 顶层 eTag + 清单 content 原文
        //   存进 PSRAM 旁路表。快照（entry）是有损的，写回靠这份原文。
        //   必须在 continue 之后调用 —— 已删除条目无需写回能力。
        {
            const cJSON *etag_json = cJSON_GetObjectItem(record, "eTag");
            char etag_buf[24] = {};
            if (etag_json && cJSON_IsString(etag_json)) {
                snprintf(etag_buf, sizeof(etag_buf), "%s", etag_json->valuestring);
            } else if (etag_json && cJSON_IsNumber(etag_json)) {
                snprintf(etag_buf, sizeof(etag_buf), "%lld",
                         static_cast<long long>(etag_json->valuedouble));
            }

            // entity 原文：直接序列化收到的节点，零字段丢失。
            // cJSON_PrintUnformatted 展开 compact JSON，与 Python 侧
            // separators=(",",":") 的形状一致。
            char *entity_raw = cJSON_PrintUnformatted(entity);
            if (entity_raw) {
                const cJSON *content_field2 = cJSON_GetObjectItem(entity, "content");
                const char *content_raw =
                    (content_field2 && cJSON_IsString(content_field2) &&
                     content_field2->valuestring[0] == '{')
                        ? content_field2->valuestring
                        : nullptr;
                if (!xiaomi_todo_xfer_store(entry.id, etag_buf, entity_raw,
                                            content_raw)) {
                    ESP_LOGW(TAG, "todo xfer store failed: id=%s", entry.id);
                }
                cJSON_free(entity_raw);
            }
        }

        xiaomi_note_snapshot_write_entry(count, &entry);
        count++;
    }
    return count;
}

// Extract and save syncTag from response.
void save_sync_tag_from_response(const cJSON *root)
{
    if (!root) return;
    const cJSON *data1 = cJSON_GetObjectItem(root, "data");
    if (!data1) return;
    const cJSON *data2 = cJSON_GetObjectItem(data1, "data");
    if (!data2) data2 = data1;
    const cJSON *sync_tag = cJSON_GetObjectItem(data2, "syncTag");
    if (sync_tag && cJSON_IsString(sync_tag)) {
        xiaomi_note_save_sync_tag(sync_tag->valuestring);
    } else if (sync_tag && cJSON_IsNumber(sync_tag)) {
        char buf[24];
        snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(sync_tag->valuedouble));
        xiaomi_note_save_sync_tag(buf);
    }
}

} // namespace

// 供 xiaomi_note_mcp.cpp 使用的公开包装（内部实现在匿名 namespace 中）
size_t noteapi_post_public(const XiaomiNoteContentCredential *cred,
                           const char *path,
                           const char **extra_keys, const char **extra_values,
                           size_t extra_count,
                           uint32_t request_count,
                           char *resp_buf, size_t resp_buf_size)
{
    return noteapi_post(cred, path, extra_keys, extra_values,
                        extra_count, request_count, resp_buf, resp_buf_size);
}

size_t xiaomi_note_fetch_entries()
{
    NoteApiCredentials cred;
    if (!load_credentials(&cred)) {
        ESP_LOGW(TAG, NOTE_API_LOG_FMT, "fetch", "credentials not configured");
        xiaomi_note_sync_status_store(XiaomiNoteSyncStatus::kNoCredentials);
        return 0;
    }

    xiaomi_note_sync_status_store(XiaomiNoteSyncStatus::kSyncing);

    // syncTag 语义二义：既是"增量起点"（首轮传 0 = 全量），又是"分页游标"
    // （翻页时必须回传上一页服务器给的 syncTag，否则服务器重复返回同一批）。
    // ★ 注意：调用方（network_services）在拉取前会 snapshot_clear() 清空快照，
    //   所以这里必须走全量（syncTag=0）重建，不能用增量——增量只返回变更条目，
    //   直接替换快照会导致数据丢失（实测只剩 3 条变更而非 100+ 全量）。
    //   增量合并是后续优化，需要配套的 merge 逻辑。
    char sync_tag[32] = "0";
    ESP_LOGI(TAG, "noteapi fetch: full sync (syncTag=0)");

    size_t total_count = 0;

    // Pagination loop: 每页 30 条，kXiaomiNoteMaxEntries=500 → 最多约 17 页。
    // 留 2 页余量，但主要靠 lastPage / 重复检测终止。
    constexpr int kMaxPages = (kXiaomiNoteMaxEntries / 30) + 3;
    char first_id_of_page[24] = {};
    for (int page = 0; page < kMaxPages && total_count < kXiaomiNoteMaxEntries; page++) {
        // Allocate response buffer for this page.
        ScopedHeapBuffer<char> page_buf(kResponseBufSize,
                                        HeapBufferInit::kZeroed,
                                        HeapBufferStorage::kPsramRequired);
        if (!page_buf) {
            ESP_LOGW(TAG, NOTE_API_LOG_FMT, "fetch", "page buffer alloc failed");
            break;
        }

        // Encrypt parameters
        char enc_sync_tag[kHexBufSize] = {};
        char enc_limit[kHexBufSize] = {};
        encrypt_param_b64(sync_tag, cred.ssecurity, enc_sync_tag, sizeof(enc_sync_tag));
        encrypt_param_b64("30", cred.ssecurity, enc_limit, sizeof(enc_limit));

        // Build path
        char path[128];
        snprintf(path, sizeof(path), "%s/full", kNoteApiBasePath);

        // Extra params (encrypted)
        const char *extra_keys[] = {"syncTag", "limit"};
        const char *extra_values[] = {enc_sync_tag, enc_limit};

        size_t resp_len = noteapi_get(&cred, path, extra_keys, extra_values, 2,
                                      noteapi_next_request_seq(), page_buf.get(),
                                      kResponseBufSize);
        if (resp_len == 0) {
            ESP_LOGW(TAG, NOTE_API_LOG_FMT, "fetch", "request failed");
            if (page == 0) {
                xiaomi_note_sync_status_store(XiaomiNoteSyncStatus::kFailed);
                return 0;
            }
            break;
        }

        // Parse response — release() transfers ownership; parse frees it.
        cJSON *root = parse_note_response(page_buf.release(), cred.ssecurity);
        if (!root) {
            ESP_LOGW(TAG, NOTE_API_LOG_FMT, "fetch", "response parse failed");
            if (page == 0) {
                xiaomi_note_sync_status_store(XiaomiNoteSyncStatus::kFailed);
                return 0;
            }
            break;
        }

        // Check response code
        const cJSON *code = cJSON_GetObjectItem(root, "code");
        if (code && cJSON_IsNumber(code) && code->valueint != 0) {
            ESP_LOGW(TAG, "noteapi fetch: server returned code %d", code->valueint);
            cJSON_Delete(root);
            if (page == 0) {
                xiaomi_note_sync_status_store(XiaomiNoteSyncStatus::kFailed);
                return 0;
            }
            break;
        }

        // Extract notes (appends to snapshot starting at total_count)
        size_t page_count = extract_notes(root, total_count);

        // Save syncTag for next page or for persistence
        const cJSON *data1 = cJSON_GetObjectItem(root, "data");
        const cJSON *data2 = data1 ? cJSON_GetObjectItem(data1, "data") : nullptr;
        if (!data2) data2 = data1;

        // 翻页更新：syncTag 是分页游标，必须回传服务器给的上一个值，
        // 否则服务器会从头重复返回同一批条目（实测：每页 body_len 完全相同）。
        const cJSON *sync_tag_json = data2 ? cJSON_GetObjectItem(data2, "syncTag") : nullptr;
        if (sync_tag_json && cJSON_IsString(sync_tag_json)) {
            strncpy(sync_tag, sync_tag_json->valuestring, sizeof(sync_tag) - 1);
            sync_tag[sizeof(sync_tag) - 1] = '\0';
            xiaomi_note_save_sync_tag(sync_tag);
        } else if (sync_tag_json && cJSON_IsNumber(sync_tag_json)) {
            snprintf(sync_tag, sizeof(sync_tag), "%lld",
                     static_cast<long long>(sync_tag_json->valuedouble));
            xiaomi_note_save_sync_tag(sync_tag);
        }

        // Check pagination: lastPage=true/1 means this is the last page.
        // Also treat missing lastPage as "last" to avoid infinite loops.
        const cJSON *last_page = data2 ? cJSON_GetObjectItem(data2, "lastPage") : nullptr;
        bool is_last = true;  // default: stop unless explicitly told there are more pages
        if (last_page) {
            if (cJSON_IsBool(last_page)) {
                is_last = cJSON_IsTrue(last_page);
            } else if (cJSON_IsNumber(last_page)) {
                is_last = (last_page->valueint != 0);
            } else if (cJSON_IsString(last_page)) {
                is_last = !(strcasecmp(last_page->valuestring, "false") == 0 ||
                            strcmp(last_page->valuestring, "0") == 0);
            }
        }
        // 整页都被删除过滤掉（page_count==0）说明没有更多有效数据，停止翻页。
        if (page_count == 0) is_last = true;

        // 重复检测：从本页 JSON 直接取首条 ID，与上一页比对。
        // 若相同说明 syncTag 游标没推进、服务器在重复返回同一批 —— 立即停止。
        // （此时快照处于 writing 状态，snapshot_read() 返回空，不能用来取 ID。）
        char cur_first_id[24] = {};
        const cJSON *page_entries = data2 ? cJSON_GetObjectItem(data2, "entries") : nullptr;
        if (page_count > 0 && page_entries && cJSON_IsArray(page_entries)) {
            const cJSON *first_item = cJSON_GetArrayItem(page_entries, 0);
            if (first_item) {
                const cJSON *id_json = cJSON_GetObjectItem(first_item, "id");
                if (id_json && cJSON_IsString(id_json)) {
                    strncpy(cur_first_id, id_json->valuestring, sizeof(cur_first_id) - 1);
                    cur_first_id[sizeof(cur_first_id) - 1] = '\0';
                }
            }
        }
        if (page > 0 && cur_first_id[0] &&
            strncmp(cur_first_id, first_id_of_page, sizeof(first_id_of_page)) == 0) {
            ESP_LOGW(TAG, "noteapi fetch: duplicate page (id=%s), stopping", cur_first_id);
            cJSON_Delete(root);
            break;
        }
        if (cur_first_id[0]) {
            memcpy(first_id_of_page, cur_first_id, sizeof(first_id_of_page));
        }

        cJSON_Delete(root);

        total_count += page_count;
        ESP_LOGI(TAG, "noteapi fetch page %d: %d entries (total=%d, lastPage=%s, syncTag=%s) %s",
                 page + 1, (int)page_count, (int)total_count,
                 last_page ? (cJSON_IsNumber(last_page) ? "num" : (cJSON_IsBool(last_page) ? "bool" : "other")) : "null",
                 sync_tag,
                 is_last ? "LAST" : "more");

        if (is_last || page_count == 0) break;
    }

    ESP_LOGI(TAG, "noteapi fetch complete: %d total entries", (int)total_count);
    xiaomi_note_sync_status_store(total_count > 0 ? XiaomiNoteSyncStatus::kSuccess
                                                   : XiaomiNoteSyncStatus::kIdle);
    return total_count;
}

bool xiaomi_note_todo_fetch_succeeded()
{
    return s_todo_fetch_succeeded.load(std::memory_order_acquire);
}

size_t xiaomi_note_fetch_todo_entries(size_t start_index)
{
    s_todo_fetch_succeeded.store(false, std::memory_order_release);
    NoteApiCredentials cred;
    if (!load_credentials(&cred)) {
        return start_index;
    }

    // Encrypt limit parameter
    char enc_limit[kHexBufSize] = {};
    encrypt_param_b64("100", cred.ssecurity, enc_limit, sizeof(enc_limit));

    const char *extra_keys[] = {"limit"};
    const char *extra_values[] = {enc_limit};

    ScopedHeapBuffer<char> resp_buf(kResponseBufSize,
                                    HeapBufferInit::kZeroed,
                                    HeapBufferStorage::kPsramRequired);
    if (!resp_buf) {
        ESP_LOGW(TAG, "todo fetch: response buffer alloc failed");
        return start_index;
    }

    size_t resp_len = noteapi_get(&cred, kTodoApiPath, extra_keys, extra_values, 1,
                                  noteapi_next_request_seq(), resp_buf.get(),
                                  kResponseBufSize);
    if (resp_len == 0) {
        ESP_LOGW(TAG, "todo fetch: request failed");
        return start_index;
    }

    cJSON *root = parse_note_response(resp_buf.release(), cred.ssecurity);
    if (!root) {
        ESP_LOGW(TAG, "todo fetch: response parse failed");
        return start_index;
    }

    const cJSON *code = cJSON_GetObjectItem(root, "code");
    if (code && cJSON_IsNumber(code) && code->valueint != 0) {
        ESP_LOGW(TAG, "todo fetch: server returned code %d", code->valueint);
        cJSON_Delete(root);
        return start_index;
    }

    size_t count = extract_todos(root, start_index);
    cJSON_Delete(root);

    s_todo_fetch_succeeded.store(true, std::memory_order_release);
    ESP_LOGI(TAG, "todo fetch: %d entries loaded (start=%d)",
             (int)(count - start_index), (int)start_index);
    return count;
}

bool xiaomi_note_probe()
{
    NoteApiCredentials cred;
    if (!load_credentials(&cred)) {
        return false;
    }

    char path[128];
    snprintf(path, sizeof(path), "%s/guide/status", kNoteApiBasePath);

    ScopedHeapBuffer<char> resp_buf(kResponseBufSize,
                                    HeapBufferInit::kZeroed,
                                    HeapBufferStorage::kPsramRequired);
    if (!resp_buf) return false;

    size_t resp_len = noteapi_get(&cred, path, nullptr, nullptr, 0,
                                  noteapi_next_request_seq(), resp_buf.get(),
                                  kResponseBufSize);
    if (resp_len == 0) return false;

    cJSON *root = parse_note_response(resp_buf.release(), cred.ssecurity);
    if (!root) return false;

    const cJSON *code = cJSON_GetObjectItem(root, "code");
    bool ok = code && cJSON_IsNumber(code) && code->valueint == 0;
    cJSON_Delete(root);
    return ok;
}

bool xiaomi_note_fetch_content(const char *note_id,
                               char *content_buf, size_t buf_size,
                               const XiaomiNoteContentCredential *cred)
{
    if (!note_id || !note_id[0] || !content_buf || buf_size < 64) return false;

    // ★ 凭据由调用方在任务外预载传入，本函数【绝不读 NVS】。
    //
    // 历史教训（2026-09-15 与 2026-09-16 两次 coredump）：
    //   原先这里调 load_credentials() 直接读 NVS。而本函数跑在 content_fetch_task，
    //   该任务在内部 RAM 碎片化时会降级到 PSRAM 栈（WithCaps(MALLOC_CAP_SPIRAM)）。
    //   PSRAM 栈 + NVS 读 = spi_flash_disable_interrupts_caches_and_other_cpu
    //   断言失败 (cache_utils.c:127) → 点开二级界面即重启。
    //   把读取挪到调用方后，任务内不再有任何 flash 访问，栈降级也就无害了。
    if (!cred || !cred->loaded()) {
        ESP_LOGW(TAG, "noteapi fetch_content: credentials not preloaded");
        return false;
    }

    // Build path: /mic/note/pc/v3.1/user/full/{id}
    char path[256];
    snprintf(path, sizeof(path), "%s/full/%s", kNoteApiBasePath, note_id);

    // Streaming read: starts at 32KB, grows as needed for long notes
    size_t resp_len = 0;
    char *resp_buf = noteapi_get_streaming(cred, path, nullptr, nullptr, 0,
                                           noteapi_next_request_seq(), &resp_len);
    if (!resp_buf || resp_len == 0) {
        ESP_LOGW(TAG, "noteapi fetch_content: request failed");
        return false;
    }

    // parse_note_response takes ownership and frees resp_buf
    cJSON *root = parse_note_response(resp_buf, cred->ssecurity);
    if (!root) {
        ESP_LOGW(TAG, "noteapi fetch_content: parse failed");
        return false;
    }

    // Navigate: root → data → data → entries[0] → content
    // Single-note response wraps in same structure as list
    const cJSON *data1 = cJSON_GetObjectItem(root, "data");
    if (!data1) { cJSON_Delete(root); return false; }
    const cJSON *data2 = cJSON_GetObjectItem(data1, "data");
    if (!data2) data2 = data1;

    // 详情响应结构（实测）: root → data → data → entry → content （单数 entry）
    // 列表响应结构:            root → data → data → entries[0] → content
    // 两种都支持：先试 entry，再回退 entries[0]，最后试直接 content 字段。
    const cJSON *content_json = nullptr;

    const cJSON *entry = cJSON_GetObjectItem(data2, "entry");
    if (entry) content_json = cJSON_GetObjectItem(entry, "content");

    if (!content_json) {
        const cJSON *entries = cJSON_GetObjectItem(data2, "entries");
        if (entries && cJSON_IsArray(entries) && cJSON_GetArraySize(entries) > 0) {
            const cJSON *item = cJSON_GetArrayItem(entries, 0);
            if (item) content_json = cJSON_GetObjectItem(item, "content");
        }
    }
    if (!content_json) content_json = cJSON_GetObjectItem(data2, "content");

    if (!content_json || !cJSON_IsString(content_json)) {
        ESP_LOGW(TAG, "noteapi fetch_content: no content field");
        cJSON_Delete(root);
        return false;
    }

    // Copy content to output buffer, replacing newlines for display
    const char *src = content_json->valuestring;
    size_t di = 0;
    for (const char *p = src; *p && di < buf_size - 1; p++) {
        content_buf[di++] = *p;
    }
    content_buf[di] = '\0';

    cJSON_Delete(root);
    ESP_LOGI(TAG, "noteapi fetch_content: id=%s len=%d", note_id, (int)di);
    return di > 0;
}

// 单次尝试：加密 → POST → 解析响应 code。
int xiaomi_note_update_todo_once(const char *id, const char *etag,
                                 const char *record_json,
                                 char *resp_buf, size_t resp_buf_size)
{
    if (!id || !id[0] || !etag || !etag[0] || !record_json || !record_json[0] ||
        !resp_buf || resp_buf_size < 256) {
        ESP_LOGW(TAG, "todo update: invalid arguments");
        return -1;
    }

    // 凭据放 PSRAM 单例：NoteApiCredentials 是 1536 字节，写回任务栈有限
    // （与 xiaomi_note_fetch_content 同样的栈压力，见该函数的 coredump 注释）。
    static EXT_RAM_BSS_ATTR NoteApiCredentials s_update_cred;
    NoteApiCredentials &cred = s_update_cred;
    if (!load_credentials(&cred)) {
        ESP_LOGW(TAG, "todo update: credentials not configured");
        return -1;
    }

    // Encrypt the two body values. base64 of AES-CBC is ~1.4x of plaintext
    // and both blobs are URL-encoded again on top, so size the buffers from
    // the actual input lengths rather than a fixed constant.
    const size_t etag_len = strlen(etag);
    const size_t record_len = strlen(record_json);
    const size_t etag_b64_size = ((etag_len / 16) + 2) * 16 * 2 + 8;
    const size_t record_b64_size = ((record_len / 16) + 2) * 16 * 2 + 8;

    ScopedHeapBuffer<char> etag_enc(etag_b64_size,
                                    HeapBufferInit::kZeroed,
                                    HeapBufferStorage::kPsramRequired);
    ScopedHeapBuffer<char> record_enc(record_b64_size,
                                      HeapBufferInit::kZeroed,
                                      HeapBufferStorage::kPsramRequired);
    ScopedHeapBuffer<char> resp(resp_buf_size,
                                HeapBufferInit::kZeroed,
                                HeapBufferStorage::kPsramRequired);
    if (!etag_enc || !record_enc || !resp) {
        ESP_LOGW(TAG, "todo update: buffer alloc failed (etag_b64=%u record_b64=%u resp=%u)",
                 (unsigned)etag_b64_size, (unsigned)record_b64_size,
                 (unsigned)resp_buf_size);
        return -1;
    }

    if (encrypt_param_b64(etag, cred.ssecurity, etag_enc.get(), etag_b64_size) == 0) {
        ESP_LOGW(TAG, "todo update: etag encrypt failed");
        return -1;
    }
    if (encrypt_param_b64(record_json, cred.ssecurity, record_enc.get(),
                          record_b64_size) == 0) {
        ESP_LOGW(TAG, "todo update: record encrypt failed");
        return -1;
    }

    // Path: /mic/todo/pc/v1/user/records/{id}/update
    char path[256];
    snprintf(path, sizeof(path), "%s/%s/update", kTodoApiPath, id);

    // ★ 发送【扁平】record：contentJson 内直接是 entity 字段，不是嵌套 entity。
    //   嵌套发送服务端恒返回 10008 "entity content is empty"。
    const char *extra_keys[] = {"eTag", "record"};
    const char *extra_values[] = {etag_enc.get(), record_enc.get()};

    const size_t resp_len = noteapi_post(&cred, path, extra_keys, extra_values, 2,
                                         noteapi_next_request_seq(), resp.get(),
                                         resp_buf_size);
    if (resp_len == 0) {
        ESP_LOGW(TAG, "todo update: HTTP request failed");
        return -1;
    }

    // 复用同一套解密管线：deframe → base64 → AES → JSON
    cJSON *root = parse_note_response(resp.release(), cred.ssecurity);
    if (!root) {
        ESP_LOGW(TAG, "todo update: response parse failed");
        return -1;
    }

    int code = -1;
    const cJSON *code_json = cJSON_GetObjectItem(root, "code");
    if (code_json && cJSON_IsNumber(code_json)) {
        code = code_json->valueint;
    }
    // ★★ 必须检查 conflictType —— 这是"设备报成功、云端没变"的根因。
    //
    // 实测 2026-09-16：勾选子项后服务端返回
    //   {"result":"ok","code":0,"data":{"conflictType":"eTag",
    //    "conflictRecord":{...}}}
    // code 仍然是 0，但 conflictType="eTag" 表示【乐观锁冲突，写入被拒绝】。
    // 固件此前只看 code==0 就判定成功 → UI 显示"已同步"、pending 被清除，
    // 下一轮同步又把云端旧值拉回来覆盖本地 —— 正是用户报告的
    // "勾选了不同步 / 显示已同步其实没同步"。
    //
    // 约定返回值：
    //    0  = 真成功（conflictType=="none" 或字段缺失的历史响应）
    //   -1  = 传输/协议/解析失败
    //   -2  = eTag 冲突（可恢复：作废 eTag → 重新同步 → 重试）
    int conflict = 0;
    const cJSON *data = cJSON_GetObjectItem(root, "data");
    if (data && cJSON_IsObject(data)) {
        const cJSON *ct = cJSON_GetObjectItem(data, "conflictType");
        if (ct && cJSON_IsString(ct) && ct->valuestring &&
            ct->valuestring[0] && strcmp(ct->valuestring, "none") != 0) {
            conflict = -2;
            ESP_LOGW(TAG, "todo update: id=%s eTag 冲突 conflictType=%s —— 拒绝写入",
                     id, ct->valuestring);
        }
    }

    const cJSON *msg = cJSON_GetObjectItem(root, "message");
    if (!msg) msg = cJSON_GetObjectItem(root, "description");
    // 打印完整响应，便于诊断 code 缺失原因（顶层结构可能与 GET 不同）。
    char *dump = cJSON_PrintUnformatted(root);
    ESP_LOGI(TAG, "todo update: id=%s code=%d msg=%s resp=%s", id, code,
             (msg && cJSON_IsString(msg)) ? msg->valuestring : "-",
             dump ? dump : "(null)");
    if (dump) cJSON_free(dump);

    cJSON_Delete(root);
    if (conflict != 0) return conflict;   // 冲突优先于 code 返回
    return code;
}

// 更新一条待办（POST records/{id}/update）。
//
// ★ 契约（实测，见 noteapi_pc.py）：
//   - etag 与 record_json 都以【明文】传入，本函数内部负责 AES 加密 + url_encode；
//     签名覆盖的是加密后的原值 —— 调用方不要预先加密。
//   - record_json 必须是 `{"type":"entity","contentJson":{...扁平 entity...,"assets":[]}}`
//     —— 发送是【扁平】的，接收才是嵌套 contentJson.entity（非对称）。
//   - id / eTag 是雪花 ID，必须按字符串处理（> 2^53）。
//
// 返回 0 表示传输成功且响应 code==0；非 0 为失败。
// 注意：code==0 不等于云端真的改了 —— 必须读回验证（本函数只做传输层判定）。
int xiaomi_note_update_todo(const char *id, const char *etag,
                            const char *record_json,
                            char *resp_buf, size_t resp_buf_size)
{
    // 服务端在并发压力下会返回 {"reason":"服务维护中,请等待","retriable":true}，
    // 这是【可重试】限流而非协议错误（实测 2026-09-15：固件网络调度器正在
    // 处理其它请求时硬发 POST 会命中）。退避重试即可，无需耦合调度器。
    constexpr int kMaxAttempts = 3;
    constexpr uint32_t kRetryDelayMs = 3000;

    int last_code = -1;
    for (int attempt = 1; attempt <= kMaxAttempts; attempt++) {
        const int code = xiaomi_note_update_todo_once(
            id, etag, record_json, resp_buf, resp_buf_size);
        // ★ eTag 冲突(-2)【不重试】—— 拿同一个旧 eTag 再发只会再冲突一次。
        //   立刻返回，让上层作废 eTag；等下轮同步取到新 eTag 后，
        //   UI 的 pending 意图会自动重新提交（见 ui_todo_page.cpp）。
        if (code == -2) {
            ESP_LOGW(TAG, "todo update: id=%s eTag 冲突，停止重试，等重新同步补 eTag",
                     id);
            return -2;
        }
        if (code == 0) return 0;
        last_code = code;
        if (attempt < kMaxAttempts) {
            ESP_LOGW(TAG, "todo update: id=%s 第 %d 次失败 code=%d，%ums 后重试",
                     id, attempt, code, (unsigned)kRetryDelayMs);
            vTaskDelay(pdMS_TO_TICKS(kRetryDelayMs));
        }
    }
    ESP_LOGW(TAG, "todo update: id=%s 重试 %d 次仍失败，末次 code=%d", id,
             kMaxAttempts, last_code);
    return last_code;
}

// ★ XiaomiNoteContentCredential 的成员实现（2026-09-16）。
//
// 放在文件最末、匿名 namespace 之外：该类型的定义在头文件里（全局命名空间），
// 成员函数必须在同一命名空间内定义。而它依赖的 load_credentials() 在匿名
// namespace 内 —— 匿名 namespace 成员在【本翻译单元】内仍可见，故此处可直接调用。
bool XiaomiNoteContentCredential::preload()
{
    service_token[0] = '\0';
    ssecurity[0] = '\0';
    cuser_id[0] = '\0';

    NoteApiCredentials fresh;
    if (!load_credentials(&fresh)) {
        return false;
    }
    *this = fresh;
    return loaded();
}

bool XiaomiNoteContentCredential::loaded() const
{
    return service_token[0] != '\0' && ssecurity[0] != '\0' && cuser_id[0] != '\0';
}
