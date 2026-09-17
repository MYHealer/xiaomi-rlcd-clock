// 小米账号 QR 码登录页面 UI。
#pragma once

// 显示 QR 码登录页面（从设置页切换过来）。
void xiaomi_login_qr_show();

// 隐藏 QR 码登录页面（返回设置页）。
void xiaomi_login_qr_hide();

// 更新页面状态（由定时器自动调用）。
void xiaomi_login_qr_update();

// 当前 QR 登录页面是否激活（用于按键处理判断）。
bool qr_login_page_active();
