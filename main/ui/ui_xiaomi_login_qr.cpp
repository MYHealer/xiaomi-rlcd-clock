// 小米账号 QR 码登录页面 — 显示 QR 码 + 文字 + 状态。
#include "ui_xiaomi_login_qr.h"

#include "xiaomi_login_qr.h"

#include "ui_fonts.h"
#include "ui_page_state.h"
#include "ui_settings_activity_state.h"
#include "ui_widgets.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "extra/libs/qrcode/lv_qrcode.h"

#include <atomic>
#include <cstring>

namespace {
constexpr char kTag[] = "ui_qr";

constexpr int kScreenW = 400;
constexpr int kScreenH = 300;

// QR 码区域
constexpr int kQrSize = 200;
constexpr int kQrX = (kScreenW - kQrSize) / 2;
constexpr int kQrY = 30;

// 文字区域
constexpr int kTextY = kQrY + kQrSize + 16;
constexpr int kTextW = 360;
constexpr int kTextX = (kScreenW - kTextW) / 2;

// 状态区域
constexpr int kStatusY = kTextY + 40;
constexpr int kStatusW = 300;
constexpr int kStatusX = (kScreenW - kStatusW) / 2;

// 提示区域
constexpr int kHintY = kStatusY + 36;
constexpr int kHintW = 300;
constexpr int kHintX = (kScreenW - kHintW) / 2;

constexpr size_t kDrawnUrlMax = 512;

lv_obj_t *s_qr_obj = nullptr;
lv_obj_t *s_text_label = nullptr;
lv_obj_t *s_status_label = nullptr;
lv_obj_t *s_hint_label = nullptr;
lv_timer_t *s_poll_timer = nullptr;

XiaomiLoginQrStatus s_last_status = XiaomiLoginQrStatus::kIdle;
TickType_t s_success_tick = 0;  // 登录成功时的时间戳，用于 3s 后自动返回
bool s_pending_hide = false;     // 延迟隐藏标志，避免在定时器回调内删除自身

// ★ 跨任务「请求隐藏」标志（2026-09-17）。
//   输入任务长按返回键时只置此标志，真正的 hide() 由上面的 poll_timer_cb 消费。
//   病根：input_tasks.cpp 原先直接同步调 xiaomi_login_qr_hide()，而该函数内部
//     lv_timer_del + lv_obj_del + show_page 全部无锁操作 LVGL → 与 LVGL 任务
//     并发写坏 TLSF 池 free-list → StoreProhibited（与待办页那处同一机制）。
//   用 atomic（而非裸 bool）：跨核读写，且编译器不得把它缓存在寄存器里。
//   memory_order 用法与同文件的 s_qr_page_active 保持一致。
//   注：flag 定义在匿名 namespace 内仍可被 namespace 外的函数访问（同 TU）。
std::atomic<bool> s_hide_requested{false};

void update_status_text(XiaomiLoginQrStatus status)
{
    if (!s_status_label) return;
    const char *text = "";
    switch (status) {
    case XiaomiLoginQrStatus::kGettingUrl:
        text = "正在获取登录链接...";
        break;
    case XiaomiLoginQrStatus::kWaitingScan:
        text = "等待扫码...";
        break;
    case XiaomiLoginQrStatus::kExchanging:
        text = "扫码成功，正在登录...";
        break;
    case XiaomiLoginQrStatus::kCredentialsReady:
        text = "正在保存凭据...";
        break;
    case XiaomiLoginQrStatus::kSuccess:
        text = "登录成功！";
        break;
    case XiaomiLoginQrStatus::kFailed:
        text = xiaomi_login_qr_error();
        if (!text[0]) text = "登录失败";
        break;
    default:
        text = "";
        break;
    }
    lv_label_set_text(s_status_label, text);
}

// 已绘制到屏幕上的 URL —— 用于检测"换了新码"而不依赖状态变化。
// ★ 为什么不能只靠 status：URL 刷新时状态走 kWaitingScan→kGettingUrl→kWaitingScan，
//   回到 kWaitingScan 时与上次相同，状态守卫会早退 → QR 永远不更新（只有第一个码）。
char s_drawn_url[kDrawnUrlMax] = {};

void poll_timer_cb(lv_timer_t *timer)
{
    // ★ 跨任务请求隐藏（输入任务长按返回键）→ 在此消费。
    //   本回调运行在 lv_timer_handler() 内，即 LVGL 上下文/持锁，故可直接删对象。
    //   与下面的 s_pending_hide 分开处理：那条是"登录成功 3 秒后自动返回"，
    //   有一条额外约束（必须在状态机走完后才执行），语义不同不可混用。
    if (s_hide_requested.load(std::memory_order_acquire)) {
        s_hide_requested.store(false, std::memory_order_release);
        ESP_LOGI(kTag, "hide requested by external task, hiding now");
        xiaomi_login_qr_hide();
        return;
    }

    // ★ 延迟隐藏：上一轮设置了 pending_hide，这一轮执行
    //   避免在定时器回调内删除定时器自身（LVGL 内部状态异常）
    if (s_pending_hide) {
        s_pending_hide = false;
        ESP_LOGI(kTag, "deferred hide: returning to settings");
        xiaomi_login_qr_hide();
        return;
    }

    // 刷新活动时间戳，防止设置页超时退出
    settings_activity_record(xTaskGetTickCount());

    XiaomiLoginQrStatus status = xiaomi_login_qr_status();

    // ★ 凭据就绪 → 在 UI 任务（内部 RAM 栈）中保存到 NVS
    //   PSRAM 栈任务写 NVS 会触发 spinlock 断言崩溃，所以由 UI 定时器代劳。
    if (status == XiaomiLoginQrStatus::kCredentialsReady) {
        ESP_LOGI(kTag, "credentials ready, saving from UI task...");
        xiaomi_login_qr_save_credentials();  // sets status → kSuccess
        status = xiaomi_login_qr_status();   // re-read
    }

    // ★ QR 码更新：只要 URL 变了就重绘（不依赖状态变化）
    if (status == XiaomiLoginQrStatus::kWaitingScan && s_qr_obj) {
        const char *url = xiaomi_login_qr_url();
        if (url && url[0] && strcmp(url, s_drawn_url) != 0) {
            snprintf(s_drawn_url, sizeof(s_drawn_url), "%s", url);
            lv_qrcode_update(s_qr_obj, url, strlen(url));
            // 反射屏：内容变了必须显式推送，否则屏幕不刷新
            lv_refr_now(nullptr);
            ESP_LOGI(kTag, "QR code redrawn (new url): %.60s...", url);
        }
    }

    // ★ 成功 3 秒倒计时 —— 必须在状态守卫之前！
    //   kSuccess 状态不再变化，守卫会一直 return，倒计时永远无法推进。
    if (status == XiaomiLoginQrStatus::kSuccess) {
        if (s_success_tick == 0) {
            s_success_tick = xTaskGetTickCount();
            ESP_LOGI(kTag, "login success, start 3s countdown");
        } else if ((xTaskGetTickCount() - s_success_tick) >= pdMS_TO_TICKS(3000)) {
            ESP_LOGI(kTag, "login success 3s, deferring hide to next tick");
            s_pending_hide = true;
            s_success_tick = 0;
            return;
        }
    }

    if (status == s_last_status) return;
    s_last_status = status;

    update_status_text(status);

    // 成功后显示提示
    if (status == XiaomiLoginQrStatus::kSuccess) {
        if (s_hint_label) {
            lv_label_set_text(s_hint_label, "按返回键退出");
        }
    }

    // 失败时显示返回提示
    if (status == XiaomiLoginQrStatus::kFailed) {
        if (s_hint_label) {
            lv_label_set_text(s_hint_label, "按返回键重试");
        }
    }

    // ★ 反射屏：状态文字变了必须显式推送，否则屏幕不刷新
    lv_refr_now(nullptr);
}

}  // namespace

std::atomic<bool> s_qr_page_active{false};

bool qr_login_page_active()
{
    return s_qr_page_active.load(std::memory_order_acquire);
}

void xiaomi_login_qr_show()
{
    ESP_LOGI("ui_qr", "xiaomi_login_qr_show called");

    // ★ 每次进入都重新开始：销毁旧页面，停止旧流程，创建全新页面
    //   用户可能上次登录成功后再次进入（换账号），或上次失败后重试。
    //   复用旧页面会残留"登录成功"等旧状态文字。

    // 1. 停止旧的登录流程和定时器
    if (s_poll_timer) {
        lv_timer_del(s_poll_timer);
        s_poll_timer = nullptr;
    }
    xiaomi_login_qr_stop();

    // 2. 删除旧页面
    lv_obj_t *old_root = auxiliary_page_root(AuxiliaryPage::kXiaomiLoginQr);
    if (old_root) {
        lv_obj_del(old_root);
        set_auxiliary_page_root(AuxiliaryPage::kXiaomiLoginQr, nullptr);
    }

    // 3. 清理引用
    s_qr_obj = nullptr;
    s_text_label = nullptr;
    s_status_label = nullptr;
    s_hint_label = nullptr;
    s_drawn_url[0] = '\0';
    s_last_status = XiaomiLoginQrStatus::kIdle;
    s_success_tick = 0;
    s_pending_hide = false;

    // 4. 创建全新页面
    lv_obj_t *screen = create_page_root();
    if (!screen) return;
    set_auxiliary_page_root(AuxiliaryPage::kXiaomiLoginQr, screen);
    lv_obj_add_flag(screen, LV_OBJ_FLAG_HIDDEN);

    // 标题
    make_centered_label(screen, 24, 10, 352, 28,
                        "小米账号登录", "qr title create failed");
    make_black_bar(screen, 24, 42, 352, 3);

    // QR 码（初始为空白，等待 URL 获取后更新）
    lv_color_t bg_color = lv_color_white();
    lv_color_t fg_color = lv_color_black();
    s_qr_obj = lv_qrcode_create(screen, kQrSize, fg_color, bg_color);
    if (s_qr_obj) {
        lv_obj_set_pos(s_qr_obj, kQrX, kQrY);
        // 初始显示空白
        const char *placeholder = "loading";
        lv_qrcode_update(s_qr_obj, placeholder, strlen(placeholder));
    }

    // 说明文字
    s_text_label = make_centered_label(screen, kTextX, kTextY, kTextW, 28,
                                       "请使用小米账号/米家扫一扫登录",
                                       "qr text create failed");

    // 状态文字
    s_status_label = make_centered_label(screen, kStatusX, kStatusY,
                                         kStatusW, 28,
                                         "正在启动...",
                                         "qr status create failed");

    // 提示文字
    s_hint_label = make_centered_label(screen, kHintX, kHintY,
                                       kHintW, 24,
                                       "",
                                       "qr hint create failed");

    // 启动轮询定时器
    s_poll_timer = lv_timer_create(poll_timer_cb, 500, nullptr);

    show_page(screen);
    s_qr_page_active.store(true, std::memory_order_release);

    // 启动登录流程
    if (!xiaomi_login_qr_start()) {
        update_status_text(XiaomiLoginQrStatus::kFailed);
        if (s_status_label) {
            lv_label_set_text(s_status_label, "启动登录流程失败");
        }
    }
}

void xiaomi_login_qr_hide()
{
    s_qr_page_active.store(false, std::memory_order_release);

    // 停止轮询
    if (s_poll_timer) {
        lv_timer_del(s_poll_timer);
        s_poll_timer = nullptr;
    }

    // 停止登录流程
    xiaomi_login_qr_stop();

    // 清理对象引用
    s_qr_obj = nullptr;
    s_text_label = nullptr;
    s_status_label = nullptr;
    s_hint_label = nullptr;
    s_drawn_url[0] = '\0';
    s_success_tick = 0;
    // ★ 必须清 pending_hide：本函数会被 poll_timer_cb 的两个分支调用。若"成功
    //   倒计时"刚置 true 就被外部 hide 请求抢先消费，残留的 true 会让下一轮
    //   再调一次本函数 → 重复 show_page(设置页)（多一次 SPI 全屏推屏 ~1s）。
    s_pending_hide = false;

    // 删除页面
    lv_obj_t *root = auxiliary_page_root(AuxiliaryPage::kXiaomiLoginQr);
    if (root) {
        lv_obj_del(root);
        set_auxiliary_page_root(AuxiliaryPage::kXiaomiLoginQr, nullptr);
    }

    // 返回设置页
    show_page(auxiliary_page_root(AuxiliaryPage::kSettings));
}

// ★ 跨任务安全的「请求隐藏」（2026-09-17）。
//   只置原子标志，不做任何 LVGL 操作 —— 可在输入任务等非 LVGL 上下文安全调用。
//   实际 hide() 由 poll_timer_cb 在 lv_timer_handler() 内消费（延迟 ≤500ms，
//   即该定时器的周期；用户视角是"按返回键立刻返回"，无感）。
void xiaomi_login_qr_request_hide()
{
    s_hide_requested.store(true, std::memory_order_release);
}

void xiaomi_login_qr_update()
{
    // 由定时器自动处理，此函数可留空或用于手动刷新
}
