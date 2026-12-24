// 小米 Passport 认证 — 登录 + 2FA + Token 交换。
#pragma once

#include <cstddef>
#include <cstdint>

constexpr size_t kXiaomiPassportTokenMaxLen = 1024;
constexpr size_t kXiaomiPassportUserIdMaxLen = 32;
constexpr size_t kXiaomiPassportNickMaxLen = 64;

struct XiaomiPassportResult {
    char service_token[kXiaomiPassportTokenMaxLen];
    char ssecurity[kXiaomiPassportTokenMaxLen];
    char cuser_id[kXiaomiPassportUserIdMaxLen];
    char user_id[kXiaomiPassportUserIdMaxLen];
    char nick[kXiaomiPassportNickMaxLen];
    int error_code;        // 0=success, >0=xiaomi error, -1=network, -2=parse
    bool need_2fa;         // true if 2FA required
    bool has_captcha;      // true if captcha required (unsupported)
    char notification_url[256]; // 2FA URL if needed
    char captcha_url[256];     // captcha URL if needed
};

// 登录小米账号。密码应为明文（内部做 MD5 哈希）。
// 返回结果，成功时 error_code=0 且 service_token 非空。
XiaomiPassportResult xiaomi_passport_login(const char *account,
                                           const char *password);

// 2FA 验证码验证（登录返回 need_2fa 后调用）。
// ticket: 用户输入的验证码
// flag: 4=手机短信, 8=邮箱
XiaomiPassportResult xiaomi_passport_verify_2fa(const char *ticket,
                                                 int flag);

// Token 交换：用 passToken 换取 serviceToken（sid=miclaw）。
// 通常由 login 内部调用，也可单独使用。
XiaomiPassportResult xiaomi_passport_swap_token(const char *pass_token,
                                                 const char *user_id,
                                                 const char *cuser_id);
