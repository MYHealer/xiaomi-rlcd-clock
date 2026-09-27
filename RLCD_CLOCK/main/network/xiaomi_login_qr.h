// 小米账号 QR 码登录 — 墨水屏显示 QR 码，米家 App 扫码登录。
#pragma once

#include <cstddef>

enum class XiaomiLoginQrStatus {
    kIdle = 0,
    kGettingUrl,     // 正在获取登录 URL
    kWaitingScan,    // 等待扫码（QR 码已显示）
    kExchanging,     // 扫码成功，正在换取 serviceToken
    kCredentialsReady, // 凭据已就绪，等待 UI 任务保存到 NVS
    kSuccess,        // 登录成功
    kFailed,         // 失败
};

// 启动 QR 码登录流程。
// 在 WiFi 任务中执行网络请求，UI 任务中显示 QR 码。
// 返回 true 表示流程已启动。
bool xiaomi_login_qr_start();

// 停止 QR 登录流程（用户取消或页面离开）。
void xiaomi_login_qr_stop();

// 当前状态。
XiaomiLoginQrStatus xiaomi_login_qr_status();

// 登录 URL（用于生成 QR 码）。仅在 kWaitingScan 状态下有效。
const char *xiaomi_login_qr_url();

// 失败原因（仅在 kFailed 状态下有效）。
const char *xiaomi_login_qr_error();

// 保存凭据到 NVS（由 UI 任务在 kCredentialsReady 状态下调用）。
// 必须在内部 RAM 栈任务中执行（PSRAM 栈任务调 NVS 会崩溃）。
void xiaomi_login_qr_save_credentials();

// 用 NVS 中的 passToken 自动刷新 serviceToken（~24h 过期）。
// 内部走 Phase1/Phase2，与 QR 登录同一套换取逻辑。
// 成功后新 serviceToken/ssecurity/cUserId 自动写回 NVS。
// 返回 true = 刷新成功；false = passToken 也失效，需重新扫码。
// ★ 必须在内部 RAM 栈任务中调用（内部走 NVS + TLS）。
bool xiaomi_auth_refresh();
