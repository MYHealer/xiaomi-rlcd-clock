// 小米登录页面 HTML 模板实现。
#include <esp_attr.h>
#include "xiaomi_login_html.h"

#include <cstdio>

namespace xiaomi_login_html {

static constexpr const char *kCss = R"(
*{box-sizing:border-box;margin:0;padding:0}
body{font-family:-apple-system,sans-serif;max-width:400px;margin:0 auto;padding:20px;background:#fff;color:#000}
h1{font-size:20px;text-align:center;margin-bottom:20px;padding-bottom:10px;border-bottom:2px solid #000}
.form-group{margin-bottom:16px}
label{display:block;font-size:14px;margin-bottom:4px;font-weight:bold}
input[type=text],input[type=password]{width:100%;padding:10px;font-size:16px;border:2px solid #000;background:#fff;outline:none}
input:focus{border-width:3px}
button{width:100%;padding:12px;font-size:16px;font-weight:bold;background:#000;color:#fff;border:none;cursor:pointer;margin-top:8px}
button:active{background:#333}
.hint{text-align:center;font-size:13px;color:#666;margin-top:12px}
.error{background:#fee;border:2px solid #c00;padding:10px;margin-bottom:16px;text-align:center}
.ok{background:#efe;border:2px solid #0a0;padding:10px;margin-bottom:16px;text-align:center}
)";

const char *login_page()
{
    return R"(
<!DOCTYPE html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>登录小米账号</title><style>)" R"(
*{box-sizing:border-box;margin:0;padding:0}
body{font-family:-apple-system,sans-serif;max-width:400px;margin:0 auto;padding:20px;background:#fff;color:#000}
h1{font-size:20px;text-align:center;margin-bottom:20px;padding-bottom:10px;border-bottom:2px solid #000}
.form-group{margin-bottom:16px}
label{display:block;font-size:14px;margin-bottom:4px;font-weight:bold}
input[type=text],input[type=password]{width:100%;padding:10px;font-size:16px;border:2px solid #000;background:#fff;outline:none}
input:focus{border-width:3px}
button{width:100%;padding:12px;font-size:16px;font-weight:bold;background:#000;color:#fff;border:none;cursor:pointer;margin-top:8px}
button:active{background:#333}
.hint{text-align:center;font-size:13px;color:#666;margin-top:12px}
)" R"(
</style></head><body>
<h1>登录小米账号</h1>
<form method="POST" action="/login">
<div class="form-group">
<label>小米账号（手机号/邮箱）</label>
<input type="text" name="user" placeholder="请输入小米账号" required autofocus>
</div>
<div class="form-group">
<label>密码</label>
<input type="password" name="password" placeholder="请输入密码" required>
</div>
<button type="submit">登录</button>
</form>
<p class="hint">登录后将自动配置小米便签功能<br>此页面仅用于账号验证，不会保存密码</p>
</body></html>)";
}

const char *two_factor_page(const char *hint)
{
    // hint: "短信" or "邮箱"
    static EXT_RAM_BSS_ATTR char buf[2048];
    snprintf(buf, sizeof(buf),
        R"(<!DOCTYPE html><html><head><meta charset="utf-8">)"
        R"(<meta name="viewport" content="width=device-width,initial-scale=1">)"
        R"(<title>验证码</title><style>)"
        R"(*{box-sizing:border-box;margin:0;padding:0})"
        R"(body{font-family:-apple-system,sans-serif;max-width:400px;margin:0 auto;padding:20px;background:#fff;color:#000})"
        R"(h1{font-size:20px;text-align:center;margin-bottom:20px;padding-bottom:10px;border-bottom:2px solid #000})"
        R"(.form-group{margin-bottom:16px})"
        R"(label{display:block;font-size:14px;margin-bottom:4px;font-weight:bold})"
        R"(input[type=text]{width:100%%;padding:10px;font-size:16px;border:2px solid #000;background:#fff;outline:none})"
        R"(button{width:100%%;padding:12px;font-size:16px;font-weight:bold;background:#000;color:#fff;border:none;cursor:pointer;margin-top:8px})"
        R"(button:active{background:#333})"
        R"(.hint{text-align:center;font-size:13px;color:#666;margin-top:12px})"
        R"(</style></head><body>)"
        R"(<h1>验证码</h1>)"
        R"(<p class="hint">已向您的%s发送验证码</p>)"
        R"(<form method="POST" action="/verify2fa">)"
        R"(<div class="form-group">)"
        R"(<label>验证码</label>)"
        R"(<input type="text" name="ticket" placeholder="请输入验证码" required autofocus>)"
        R"(</div>)"
        R"(<button type="submit">验证</button>)"
        R"(</form>)"
        R"(<p class="hint"><a href="/">返回登录</a></p>)"
        R"(</body></html>)",
        hint ? hint : "手机");
    return buf;
}

const char *success_page(const char *nick)
{
    static EXT_RAM_BSS_ATTR char buf[1024];
    snprintf(buf, sizeof(buf),
        R"(<!DOCTYPE html><html><head><meta charset="utf-8">)"
        R"(<meta name="viewport" content="width=device-width,initial-scale=1">)"
        R"(<title>登录成功</title><style>)"
        R"(*{box-sizing:border-box;margin:0;padding:0})"
        R"(body{font-family:-apple-system,sans-serif;max-width:400px;margin:0 auto;padding:20px;background:#fff;color:#000})"
        R"(h1{font-size:20px;text-align:center;margin-bottom:20px;padding-bottom:10px;border-bottom:2px solid #000})"
        R"(.ok{background:#efe;border:2px solid #0a0;padding:16px;text-align:center;font-size:16px})"
        R"(.hint{text-align:center;font-size:13px;color:#666;margin-top:16px})"
        R"(</style></head><body>)"
        R"(<h1>登录成功</h1>)"
        R"(<div class="ok">)"
        R"(<strong>%s</strong><br>小米账号已配置<br>小米便签功能已可用)"
        R"(</div>)"
        R"(<p class="hint">请返回设备查看便签页面<br>可关闭此页面</p>)"
        R"(</body></html>)",
        nick && nick[0] ? nick : "用户");
    return buf;
}

const char *error_page(const char *message)
{
    static EXT_RAM_BSS_ATTR char buf[1024];
    snprintf(buf, sizeof(buf),
        R"(<!DOCTYPE html><html><head><meta charset="utf-8">)"
        R"(<meta name="viewport" content="width=device-width,initial-scale=1">)"
        R"(<title>登录失败</title><style>)"
        R"(*{box-sizing:border-box;margin:0;padding:0})"
        R"(body{font-family:-apple-system,sans-serif;max-width:400px;margin:0 auto;padding:20px;background:#fff;color:#000})"
        R"(h1{font-size:20px;text-align:center;margin-bottom:20px;padding-bottom:10px;border-bottom:2px solid #000})"
        R"(.error{background:#fee;border:2px solid #c00;padding:16px;text-align:center;font-size:14px})"
        R"(.hint{text-align:center;margin-top:16px})"
        R"(a{color:#000;font-weight:bold})"
        R"(</style></head><body>)"
        R"(<h1>登录失败</h1>)"
        R"(<div class="error">%s</div>)"
        R"(<p class="hint"><a href="/">返回重试</a></p>)"
        R"(</body></html>)",
        message && message[0] ? message : "未知错误");
    return buf;
}

const char *loading_page()
{
    return R"(
<!DOCTYPE html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>处理中</title>
<meta http-equiv="refresh" content="3;url=/result">
<style>
*{box-sizing:border-box;margin:0;padding:0}
body{font-family:-apple-system,sans-serif;max-width:400px;margin:0 auto;padding:20px;background:#fff;color:#000;text-align:center}
.spinner{margin:40px auto;width:40px;height:40px;border:4px solid #ccc;border-top:4px solid #000;border-radius:50%%;animation:spin 1s linear infinite}
@keyframes spin{0%%{transform:rotate(0deg)}100%%{transform:rotate(360deg)}}
p{margin-top:20px;font-size:16px}
</style></head><body>
<div class="spinner"></div>
<p>正在登录，请稍候...</p>
</body></html>)";
}

} // namespace xiaomi_login_html
