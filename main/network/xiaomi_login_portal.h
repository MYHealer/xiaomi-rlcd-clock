// 小米账号登录门户 — 独立 AP + HTTP + DNS 劫持，用于小米 Passport 认证。
#pragma once

enum class XiaomiLoginPortalStatus {
    kIdle = 0,
    kStarting,
    kRunning,
    kStopping,
    kSuccess,
    kFailed,
};

// 开启小米登录门户（APSTA 模式，AP SSID=XiaomiNotes-XXYY）。
// 会临时停止现有配网门户（如正在运行），完成后可恢复。
// 线程安全，可从任意任务调用。
bool xiaomi_login_portal_start();

// 停止小米登录门户，恢复原 AP SSID。
bool xiaomi_login_portal_stop();

// 当前门户状态。
XiaomiLoginPortalStatus xiaomi_login_portal_status();

// 门户是否正在运行。
bool xiaomi_login_portal_active();

// 获取门户 AP SSID（用于 UI 展示）。
const char *xiaomi_login_portal_ssid();
