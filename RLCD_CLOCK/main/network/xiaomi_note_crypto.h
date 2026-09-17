// 小米笔记 API 密码学工具 — AES-128-CBC / SHA1 / Base64 / Hex。
#pragma once

#include <cstddef>
#include <cstdint>

namespace xiaomi_note_crypto {

// AES-128-CBC 加密，PKCS7 填充。
// out_buf 长度必须 >= ((in_len / 16) + 1) * 16。
// 返回写入 out_buf 的字节数，失败返回 0。
size_t aes_cbc_encrypt(const uint8_t *key, size_t key_len,
                       const uint8_t *iv,
                       const uint8_t *in, size_t in_len,
                       uint8_t *out_buf, size_t out_buf_size);

// AES-128-CBC 解密，自动去除 PKCS7 填充。
// out_buf 长度必须 >= in_len。
// 返回写入 out_buf 的字节数，失败返回 0。
size_t aes_cbc_decrypt(const uint8_t *key, size_t key_len,
                       const uint8_t *iv,
                       const uint8_t *in, size_t in_len,
                       uint8_t *out_buf, size_t out_buf_size);

// SHA1(in) → digest[20]。
bool sha1(const uint8_t *in, size_t in_len, uint8_t digest[20]);

// Base64 编码。返回写入 out_buf 的字节数（不含 NUL），失败返回 0。
size_t base64_encode(const uint8_t *in, size_t in_len,
                     char *out_buf, size_t out_buf_size);

// Base64 解码。返回写入 out_buf 的字节数，失败返回 0。
size_t base64_decode(const char *in, size_t in_len,
                     uint8_t *out_buf, size_t out_buf_size);

// 十六进制编码（小写）。out_buf 长度 >= in_len * 2。
size_t hex_encode(const uint8_t *in, size_t in_len,
                  char *out_buf, size_t out_buf_size);

// 十六进制解码。out_buf 长度 >= in_len / 2。
size_t hex_decode(const char *in, size_t in_len,
                  uint8_t *out_buf, size_t out_buf_size);

// 小米笔记 API 签名：
//   base64(SHA1(METHOD & path & sorted_k=v & ssecurity))
// 返回写入 out_buf 的字节数（不含 NUL），失败返回 0。
size_t sign_request(const char *method, const char *path,
                    const char **param_keys, const char **param_values,
                    size_t param_count, const char *ssecurity,
                    char *out_buf, size_t out_buf_size);

} // namespace xiaomi_note_crypto
