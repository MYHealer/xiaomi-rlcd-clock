// 小米登录页面 HTML 模板 — 黑白简洁风格，适配手机浏览器。
#pragma once

namespace xiaomi_login_html {

// 登录页面 — 账号 + 密码表单
const char *login_page();

// 2FA 验证码页面
const char *two_factor_page(const char *hint);

// 登录成功页面
const char *success_page(const char *nick);

// 登录失败页面
const char *error_page(const char *message);

// 正在处理页面
const char *loading_page();

} // namespace xiaomi_login_html
