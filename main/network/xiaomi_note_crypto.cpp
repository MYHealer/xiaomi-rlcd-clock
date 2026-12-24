// 小米笔记 API 密码学工具实现 — 基于 mbedTLS。
#include "xiaomi_note_crypto.h"

#include <mbedtls/aes.h>
#include <mbedtls/base64.h>
#include <mbedtls/md.h>
#include <mbedtls/sha1.h>

#include <esp_attr.h>

#include <string.h>

namespace xiaomi_note_crypto {
namespace {

const uint8_t kHexLower[] = "0123456789abcdef";

int hex_char_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

} // namespace

size_t aes_cbc_encrypt(const uint8_t *key, size_t key_len,
                       const uint8_t *iv,
                       const uint8_t *in, size_t in_len,
                       uint8_t *out_buf, size_t out_buf_size)
{
    if (!key || !iv || !in || !out_buf) {
        return 0;
    }
    // PKCS7: pad to 16-byte boundary
    size_t padded_len = ((in_len / 16) + 1) * 16;
    if (out_buf_size < padded_len) {
        return 0;
    }

    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);

    uint8_t iv_copy[16];
    memcpy(iv_copy, iv, 16);

    int ret = mbedtls_aes_setkey_enc(&ctx, key, key_len * 8);
    if (ret != 0) {
        mbedtls_aes_free(&ctx);
        return 0;
    }

    // Copy input and apply PKCS7 padding in-place
    memcpy(out_buf, in, in_len);
    uint8_t pad_val = static_cast<uint8_t>(padded_len - in_len);
    memset(out_buf + in_len, pad_val, pad_val);

    ret = mbedtls_aes_crypt_cbc(&ctx, MBEDTLS_AES_ENCRYPT, padded_len,
                                iv_copy, out_buf, out_buf);
    mbedtls_aes_free(&ctx);
    return ret == 0 ? padded_len : 0;
}

size_t aes_cbc_decrypt(const uint8_t *key, size_t key_len,
                       const uint8_t *iv,
                       const uint8_t *in, size_t in_len,
                       uint8_t *out_buf, size_t out_buf_size)
{
    if (!key || !iv || !in || !out_buf || in_len == 0 || in_len % 16 != 0) {
        return 0;
    }
    if (out_buf_size < in_len) {
        return 0;
    }

    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);

    uint8_t iv_copy[16];
    memcpy(iv_copy, iv, 16);

    int ret = mbedtls_aes_setkey_dec(&ctx, key, key_len * 8);
    if (ret != 0) {
        mbedtls_aes_free(&ctx);
        return 0;
    }

    ret = mbedtls_aes_crypt_cbc(&ctx, MBEDTLS_AES_DECRYPT, in_len,
                                iv_copy, in, out_buf);
    mbedtls_aes_free(&ctx);
    if (ret != 0) {
        return 0;
    }

    // Remove PKCS7 padding
    if (in_len == 0) {
        return 0;
    }
    uint8_t pad_val = out_buf[in_len - 1];
    if (pad_val == 0 || pad_val > 16) {
        return in_len; // Not padded or invalid, return as-is
    }
    // Verify all padding bytes
    for (size_t i = in_len - pad_val; i < in_len; i++) {
        if (out_buf[i] != pad_val) {
            return in_len; // Invalid padding, return as-is
        }
    }
    return in_len - pad_val;
}

bool sha1(const uint8_t *in, size_t in_len, uint8_t digest[20])
{
    if (!in || !digest) {
        return false;
    }
    return mbedtls_sha1(in, in_len, digest) == 0;
}

size_t base64_encode(const uint8_t *in, size_t in_len,
                     char *out_buf, size_t out_buf_size)
{
    if (!in || !out_buf) {
        return 0;
    }
    size_t olen = 0;
    int ret = mbedtls_base64_encode(
        reinterpret_cast<unsigned char *>(out_buf), out_buf_size,
        &olen, in, in_len);
    // mbedtls_base64_encode writes NUL terminator but doesn't count it in olen
    return ret == 0 ? olen : 0;
}

size_t base64_decode(const char *in, size_t in_len,
                     uint8_t *out_buf, size_t out_buf_size)
{
    if (!in || !out_buf) {
        return 0;
    }
    size_t olen = 0;
    int ret = mbedtls_base64_decode(
        out_buf, out_buf_size, &olen,
        reinterpret_cast<const unsigned char *>(in), in_len);
    return ret == 0 ? olen : 0;
}

size_t hex_encode(const uint8_t *in, size_t in_len,
                  char *out_buf, size_t out_buf_size)
{
    if (!in || !out_buf || out_buf_size < in_len * 2) {
        return 0;
    }
    for (size_t i = 0; i < in_len; i++) {
        out_buf[i * 2] = kHexLower[in[i] >> 4];
        out_buf[i * 2 + 1] = kHexLower[in[i] & 0x0F];
    }
    return in_len * 2;
}

size_t hex_decode(const char *in, size_t in_len,
                  uint8_t *out_buf, size_t out_buf_size)
{
    if (!in || !out_buf || in_len % 2 != 0) {
        return 0;
    }
    size_t out_len = in_len / 2;
    if (out_buf_size < out_len) {
        return 0;
    }
    for (size_t i = 0; i < out_len; i++) {
        int hi = hex_char_value(in[i * 2]);
        int lo = hex_char_value(in[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return 0;
        }
        out_buf[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return out_len;
}

size_t sign_request(const char *method, const char *path,
                    const char **param_keys, const char **param_values,
                    size_t param_count, const char *ssecurity,
                    char *out_buf, size_t out_buf_size)
{
    if (!method || !path || !ssecurity || !out_buf) {
        return 0;
    }

    // Build the signing string: METHOD&path&sorted_k=v&ssecurity
    // ★ 签名串缓冲放 PSRAM，不放栈：本函数跑在 content_fetch_task 里，
    //   那条调用链（TLS 握手 + cJSON 递归）栈深已达 12~16KB，2KB 栈数组
    //   会把它推过 16KB 上限导致栈溢出（现场: coredump 2026-09-15,
    //   LoadProhibited at strlen(NULL), stack used 95440/free 736）。
    constexpr size_t kSignBufSize = 2048;
    static EXT_RAM_BSS_ATTR char s_sign_buf[kSignBufSize];
    char *sign_buf = s_sign_buf;
    size_t pos = 0;

    auto append = [&](const char *s, size_t len) {
        if (pos + len >= kSignBufSize) return false;
        memcpy(sign_buf + pos, s, len);
        pos += len;
        return true;
    };

    // METHOD
    size_t method_len = strlen(method);
    if (!append(method, method_len)) return 0;
    if (!append("&", 1)) return 0;

    // Extract path only (strip query string)
    const char *query_start = strchr(path, '?');
    size_t path_len = query_start ? static_cast<size_t>(query_start - path) : strlen(path);
    if (!append(path, path_len)) return 0;

    // Sorted key=value pairs
    // Simple insertion sort for small param counts
    // Build sorted indices
    size_t indices[64];
    size_t actual_count = param_count < 64 ? param_count : 64;
    for (size_t i = 0; i < actual_count; i++) {
        indices[i] = i;
    }
    for (size_t i = 1; i < actual_count; i++) {
        size_t key_idx = indices[i];
        size_t j = i;
        while (j > 0 && strcmp(param_keys[indices[j - 1]], param_keys[key_idx]) > 0) {
            indices[j] = indices[j - 1];
            j--;
        }
        indices[j] = key_idx;
    }

    for (size_t i = 0; i < actual_count; i++) {
        size_t idx = indices[i];
        if (!append("&", 1)) return 0;
        if (!append(param_keys[idx], strlen(param_keys[idx]))) return 0;
        if (!append("=", 1)) return 0;
        if (!append(param_values[idx], strlen(param_values[idx]))) return 0;
    }

    // &ssecurity
    if (!append("&", 1)) return 0;
    if (!append(ssecurity, strlen(ssecurity))) return 0;

    // SHA1 → base64
    uint8_t digest[20];
    if (!sha1(reinterpret_cast<uint8_t *>(sign_buf), pos, digest)) {
        return 0;
    }
    return base64_encode(digest, 20, out_buf, out_buf_size);
}

} // namespace xiaomi_note_crypto
