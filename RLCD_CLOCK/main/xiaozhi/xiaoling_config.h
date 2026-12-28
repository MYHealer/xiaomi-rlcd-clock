// 小聆 AI 后端：设备身份、应用凭据与编解码工具函数声明。
#pragma once

#include <stddef.h>
#include <string>

namespace xiaoling {

constexpr size_t kFieldSize = 192;
constexpr size_t kTokenSize = 512;

// 凭据优先级与上游小聆固件一致：NVS user/pid、user/sid > menuconfig > 全局默认应用。
const char *host();
void product_id(char *out, size_t out_len);
void secret_id(char *out, size_t out_len);
// 云端 Device-Id 为 Wi-Fi MAC 去除冒号后的连续十六进制串，可由 user/device_id 覆盖。
void cloud_device_id(char *out, size_t out_len);
// 复用时钟工程已有的 UUID（NVS xiaozhi/client_id）。
bool client_id(char *out, size_t out_len);
// 序列号来自 eFuse USER_DATA，未烧录时返回空串。
void serial_number(char *out, size_t out_len);
void user_agent(char *out, size_t out_len);

bool base64_encode(const uint8_t *input, size_t input_len, std::string &output);
bool base64_decode(const char *input, std::string &output);
// MD5(secret_id + cloud_device_id + curtime)，用于 /v1/auth/tokens 鉴权。
bool token_checksum(const char *secret,
                    const char *device_id,
                    unsigned long long curtime,
                    char *out,
                    size_t out_len);
// 激活 challenge 的 HMAC-SHA256 十六进制摘要；支持 esp_hmac 与 mbedtls 回退。
bool activation_hmac(const std::string &challenge, std::string &out);

} // namespace xiaoling

