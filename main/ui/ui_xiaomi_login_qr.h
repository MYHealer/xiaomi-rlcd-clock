// 小米账号 QR 码登录页面 UI。
#pragma once

// 显示 QR 码登录页面（从设置页切换过来）。
void xiaomi_login_qr_show();

// 隐藏 QR 码登录页面（返回设置页）。
// ★ 只能在【LVGL 上下文】（lv_timer_handler 回调 / 持有 Lvgl_lock 的 UI 任务）调用：
//   内部 lv_timer_del + lv_obj_del + show_page（含帧缓冲清屏与 SPI 推屏）全部操作
//   LVGL 内部状态，跨任务裸调会与 LVGL 任务并发写坏 TLSF 池 → StoreProhibited。
//   非 LVGL 上下文请改用下面的 xiaomi_login_qr_request_hide()。
void xiaomi_login_qr_hide();

// ★ 跨任务安全的「请求隐藏」（2026-09-17 新增）。
//   供输入任务等非 LVGL 上下文调用：只置原子标志，真正的 hide() 由本页已有的
//   500ms 轮询定时器（poll_timer_cb，运行在 lv_timer_handler 内、天然持锁）消费。
//   与"登录成功 3 秒后自动返回"共用同一条 s_pending_hide 通路。
void xiaomi_login_qr_request_hide();

// 更新页面状态（由定时器自动调用）。
void xiaomi_login_qr_update();

// 当前 QR 登录页面是否激活（用于按键处理判断）。
bool qr_login_page_active();
