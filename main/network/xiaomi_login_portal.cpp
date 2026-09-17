// 小米账号登录门户 — 独立 AP + HTTP 服务器 + DNS 劫持。
// APSTA 模式：AP 提供登录页面，STA 连接互联网调用小米 Passport API。
#include "xiaomi_login_portal.h"
#include "xiaomi_login_html.h"
#include "xiaomi_note_state.h"
#include "xiaomi_passport.h"

#include "app_metadata.h"
#include "atomic_ownership_gate.h"
#include "captive_dns_packet.h"
#include "network_form.h"
#include "setup_portal_control.h"

#include "esp_attr.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <atomic>
#include <string.h>

namespace {
constexpr char kTag[] = "xiaomi_portal";

// ── AP 配置 ──────────────────────────────────────────────
constexpr char kPortalSsidPrefix[] = "XiaomiNotes-";
constexpr int kPortalSsidMaxLen = 32;
constexpr char kPortalApPassword[] = "";
constexpr int kPortalMaxConnections = 4;
constexpr char kPortalIp[] = "192.168.5.1";
constexpr char kPortalUrl[] = "http://192.168.5.1/";
constexpr char kPortalGateway[] = "192.168.5.1";
constexpr char kPortalNetmask[] = "255.255.255.0";

// ── HTTP ─────────────────────────────────────────────────
constexpr uint16_t kHttpPort = 80;
constexpr size_t kHttpStackSize = 8192;
constexpr size_t kHttpMaxReqHdrLen = 1024;
constexpr size_t kRequestBodyMaxSize = 1024;

// ── DNS ──────────────────────────────────────────────────
constexpr uint16_t kDnsPort = 53;
constexpr int kDnsSocketTimeoutSec = 1;
constexpr size_t kDnsTaskStack = 2560;
constexpr UBaseType_t kDnsTaskPriority = 3;
constexpr BaseType_t kDnsTaskCore = 0;

// ── Passport 后台任务 ────────────────────────────────────
constexpr size_t kPassportTaskStack = 8192;
constexpr UBaseType_t kPassportTaskPriority = 4;
constexpr BaseType_t kPassportTaskCore = 1;

// ── 状态 ─────────────────────────────────────────────────
AtomicTaskLifecycleGate s_portal_gate;
std::atomic<XiaomiLoginPortalStatus> s_status{XiaomiLoginPortalStatus::kIdle};
std::atomic<bool> s_stop_in_progress{false};
httpd_handle_t s_http_server = nullptr;
TaskHandle_t s_dns_task_handle = nullptr;
TaskHandle_t s_passport_task_handle = nullptr;
EXT_RAM_BSS_ATTR char s_portal_ssid[kPortalSsidMaxLen] = {};
char s_original_ap_ssid[kPortalSsidMaxLen] = {};
bool s_original_ap_ssid_saved = false;
bool s_captive_dhcp_configured = false;

// Passport 操作状态
enum class PassportOp : uint8_t {
    kNone = 0,
    kLoginRunning,
    kLoginDone,
    kVerify2faRunning,
    kVerify2faDone,
};
std::atomic<PassportOp> s_passport_op{PassportOp::kNone};
XiaomiPassportResult s_passport_result = {};
EXT_RAM_BSS_ATTR char s_pending_user[128] = {};
EXT_RAM_BSS_ATTR char s_pending_password[128] = {};
EXT_RAM_BSS_ATTR char s_pending_ticket[64] = {};
int s_pending_2fa_flag = 4;

// POST body 接收缓冲区（httpd handler 栈上太小，放 PSRAM）
EXT_RAM_BSS_ATTR char s_post_body[kRequestBodyMaxSize];

// ── 路由前向声明 ─────────────────────────────────────────
esp_err_t root_get_handler(httpd_req_t *req);
esp_err_t login_post_handler(httpd_req_t *req);
esp_err_t verify2fa_post_handler(httpd_req_t *req);
esp_err_t result_get_handler(httpd_req_t *req);
esp_err_t captive_redirect_handler(httpd_req_t *req);

// ── 工具函数 ─────────────────────────────────────────────
void format_portal_ssid(uint8_t mac4, uint8_t mac5)
{
    snprintf(s_portal_ssid, sizeof(s_portal_ssid),
             "%s%02X%02X", kPortalSsidPrefix, mac4, mac5);
}

void send_html(httpd_req_t *req, const char *html)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
}

void send_redirect(httpd_req_t *req, const char *location)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", location);
    httpd_resp_send(req, nullptr, 0);
}

int receive_post_body(httpd_req_t *req, char *buf, size_t buf_size)
{
    if (req->content_len >= (int)buf_size) {
        buf[0] = '\0';
        return -1;
    }
    int total = 0;
    const int capacity = (int)buf_size - 1;
    while (total < req->content_len) {
        int ret = httpd_req_recv(req, buf + total, capacity - total);
        if (ret <= 0) {
            return -1;
        }
        total += ret;
    }
    buf[total] = '\0';
    return total;
}

// ── Passport 后台任务 ────────────────────────────────────
void passport_login_task(void *)
{
    s_passport_op.store(PassportOp::kLoginRunning, std::memory_order_release);

    // xiaomi_passport_login 内部做 MD5，传明文密码即可
    s_passport_result = xiaomi_passport_login(s_pending_user, s_pending_password);

    s_passport_op.store(PassportOp::kLoginDone, std::memory_order_release);
    s_passport_task_handle = nullptr;
    vTaskDelete(nullptr);
}

void passport_verify_task(void *)
{
    s_passport_op.store(PassportOp::kVerify2faRunning, std::memory_order_release);

    s_passport_result = xiaomi_passport_verify_2fa(s_pending_ticket,
                                                   s_pending_2fa_flag);

    s_passport_op.store(PassportOp::kVerify2faDone, std::memory_order_release);
    s_passport_task_handle = nullptr;
    vTaskDelete(nullptr);
}

bool start_passport_login_task(const char *user, const char *password)
{
    if (s_passport_task_handle) {
        return false;
    }
    strlcpy(s_pending_user, user, sizeof(s_pending_user));
    strlcpy(s_pending_password, password, sizeof(s_pending_password));
    s_passport_result = {};
    s_passport_op.store(PassportOp::kNone, std::memory_order_release);

    BaseType_t ok = xTaskCreatePinnedToCore(
        passport_login_task, "xiaomi_pass_login",
        kPassportTaskStack, nullptr,
        kPassportTaskPriority, &s_passport_task_handle, kPassportTaskCore);
    return ok == pdPASS;
}

bool start_passport_verify_task(const char *ticket, int flag)
{
    if (s_passport_task_handle) {
        return false;
    }
    strlcpy(s_pending_ticket, ticket, sizeof(s_pending_ticket));
    s_pending_2fa_flag = flag;
    s_passport_op.store(PassportOp::kNone, std::memory_order_release);

    BaseType_t ok = xTaskCreatePinnedToCore(
        passport_verify_task, "xiaomi_pass_2fa",
        kPassportTaskStack, nullptr,
        kPassportTaskPriority, &s_passport_task_handle, kPassportTaskCore);
    return ok == pdPASS;
}

// ── 自动停止任务（登录成功后延迟关闭门户）────────────────
constexpr uint32_t kAutoStopDelayMs = 30000;    // 成功后 30 秒
constexpr uint32_t kGlobalTimeoutMs = 300000;   // 5 分钟全局超时

void auto_stop_task(void *)
{
    vTaskDelay(pdMS_TO_TICKS(kAutoStopDelayMs));
    xiaomi_login_portal_stop();
    vTaskDelete(nullptr);
}

void global_timeout_task(void *)
{
    vTaskDelay(pdMS_TO_TICKS(kGlobalTimeoutMs));
    if (xiaomi_login_portal_active()) {
        ESP_LOGW(kTag, "portal global timeout, stopping");
        xiaomi_login_portal_stop();
    }
    vTaskDelete(nullptr);
}

void schedule_auto_stop()
{
    xTaskCreatePinnedToCore(auto_stop_task, "xiaomi_auto_stop",
                            2048, nullptr, 2, nullptr, 0);
}

// ── 凭据保存 ─────────────────────────────────────────────
bool save_passport_credentials(const XiaomiPassportResult &result)
{
    bool ok = true;
    if (result.service_token[0]) {
        ok &= xiaomi_note_save_service_token(result.service_token);
    }
    if (result.ssecurity[0]) {
        ok &= xiaomi_note_save_ssecurity(result.ssecurity);
    }
    if (result.cuser_id[0]) {
        ok &= xiaomi_note_save_cuser_id(result.cuser_id);
    }
    return ok;
}

// ── HTTP 路由实现 ────────────────────────────────────────
esp_err_t root_get_handler(httpd_req_t *req)
{
    // 如果正在执行 passport 操作，显示 loading
    PassportOp op = s_passport_op.load(std::memory_order_acquire);
    if (op == PassportOp::kLoginRunning || op == PassportOp::kVerify2faRunning) {
        send_html(req, xiaomi_login_html::loading_page());
        return ESP_OK;
    }
    send_html(req, xiaomi_login_html::login_page());
    return ESP_OK;
}

esp_err_t login_post_handler(httpd_req_t *req)
{
    memset(s_post_body, 0, sizeof(s_post_body));
    if (receive_post_body(req, s_post_body, sizeof(s_post_body)) < 0) {
        send_html(req, xiaomi_login_html::error_page("请求数据过长。"));
        return ESP_OK;
    }

    char user[128] = {};
    char password[128] = {};
    form_value(s_post_body, "user", user, sizeof(user));
    form_value(s_post_body, "password", password, sizeof(password));

    if (!user[0] || !password[0]) {
        send_html(req, xiaomi_login_html::error_page("请输入账号和密码。"));
        return ESP_OK;
    }

    if (!start_passport_login_task(user, password)) {
        send_html(req, xiaomi_login_html::error_page("登录请求正在处理中，请稍候。"));
        return ESP_OK;
    }

    send_html(req, xiaomi_login_html::loading_page());
    return ESP_OK;
}

esp_err_t verify2fa_post_handler(httpd_req_t *req)
{
    memset(s_post_body, 0, sizeof(s_post_body));
    if (receive_post_body(req, s_post_body, sizeof(s_post_body)) < 0) {
        send_html(req, xiaomi_login_html::error_page("请求数据过长。"));
        return ESP_OK;
    }

    char ticket[64] = {};
    form_value(s_post_body, "ticket", ticket, sizeof(ticket));

    if (!ticket[0]) {
        send_html(req, xiaomi_login_html::error_page("请输入验证码。"));
        return ESP_OK;
    }

    if (!start_passport_verify_task(ticket, s_pending_2fa_flag)) {
        send_html(req, xiaomi_login_html::error_page("验证请求正在处理中，请稍候。"));
        return ESP_OK;
    }

    send_html(req, xiaomi_login_html::loading_page());
    return ESP_OK;
}

esp_err_t result_get_handler(httpd_req_t *req)
{
    PassportOp op = s_passport_op.load(std::memory_order_acquire);

    // 还在处理中 → 继续 loading（页面会自动刷新）
    if (op == PassportOp::kLoginRunning || op == PassportOp::kVerify2faRunning) {
        send_html(req, xiaomi_login_html::loading_page());
        return ESP_OK;
    }

    // 登录完成
    if (op == PassportOp::kLoginDone) {
        if (s_passport_result.error_code == 0 && !s_passport_result.need_2fa) {
            // 登录成功，保存凭据
            if (save_passport_credentials(s_passport_result)) {
                xiaomi_note_sync_status_store(XiaomiNoteSyncStatus::kIdle);
                s_status.store(XiaomiLoginPortalStatus::kSuccess,
                               std::memory_order_release);
                schedule_auto_stop();
                send_html(req, xiaomi_login_html::success_page(
                                   s_passport_result.nick));
                return ESP_OK;
            }
            send_html(req, xiaomi_login_html::error_page("凭据保存失败。"));
            return ESP_OK;
        }
        if (s_passport_result.need_2fa) {
            // 需要 2FA → 保存 flag 并显示验证码页面
            s_pending_2fa_flag = 4; // 默认手机短信
            const char *hint = "手机";
            if (strstr(s_passport_result.notification_url, "email") ||
                strstr(s_passport_result.notification_url, "Email")) {
                s_pending_2fa_flag = 8;
                hint = "邮箱";
            }
            send_html(req, xiaomi_login_html::two_factor_page(hint));
            return ESP_OK;
        }
        // 登录失败
        char err_msg[256];
        snprintf(err_msg, sizeof(err_msg), "登录失败 (code=%d)",
                 s_passport_result.error_code);
        send_html(req, xiaomi_login_html::error_page(err_msg));
        return ESP_OK;
    }

    // 2FA 验证完成
    if (op == PassportOp::kVerify2faDone) {
        if (s_passport_result.error_code == 0 &&
            s_passport_result.service_token[0]) {
            if (save_passport_credentials(s_passport_result)) {
                xiaomi_note_sync_status_store(XiaomiNoteSyncStatus::kIdle);
                s_status.store(XiaomiLoginPortalStatus::kSuccess,
                               std::memory_order_release);
                schedule_auto_stop();
                send_html(req, xiaomi_login_html::success_page(
                                   s_passport_result.nick));
                return ESP_OK;
            }
            send_html(req, xiaomi_login_html::error_page("凭据保存失败。"));
            return ESP_OK;
        }
        char err_msg[256];
        snprintf(err_msg, sizeof(err_msg), "验证失败 (code=%d)",
                 s_passport_result.error_code);
        send_html(req, xiaomi_login_html::error_page(err_msg));
        return ESP_OK;
    }

    // 无操作 → 显示登录页
    send_html(req, xiaomi_login_html::login_page());
    return ESP_OK;
}

esp_err_t captive_redirect_handler(httpd_req_t *req)
{
    send_redirect(req, kPortalUrl);
    return ESP_OK;
}

// ── HTTP 服务器 ──────────────────────────────────────────
struct PortalRoute {
    const char *uri;
    httpd_method_t method;
    esp_err_t (*handler)(httpd_req_t *);
};

constexpr PortalRoute kRoutes[] = {
    {"/", HTTP_GET, root_get_handler},
    {"/login", HTTP_POST, login_post_handler},
    {"/verify2fa", HTTP_POST, verify2fa_post_handler},
    {"/result", HTTP_GET, result_get_handler},
    {"/*", HTTP_GET, captive_redirect_handler},
};

bool start_portal_http_server()
{
    if (s_http_server) {
        return true;
    }
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = kHttpPort;
    config.stack_size = kHttpStackSize;
    config.max_req_hdr_len = kHttpMaxReqHdrLen;
    config.lru_purge_enable = true;
    config.uri_match_fn = httpd_uri_match_wildcard;

    // 重试几次 — 原有配网门户的 httpd 可能还在关闭中
    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 5; ++attempt) {
        err = httpd_start(&s_http_server, &config);
        if (err == ESP_OK) {
            break;
        }
        if (err == ESP_ERR_HTTPD_ALLOC_MEM || err == ESP_FAIL) {
            // 端口占用，等待后重试
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        s_http_server = nullptr;
        ESP_LOGW(kTag, "http server start failed: %s", esp_err_to_name(err));
        return false;
    }
    if (!s_http_server) {
        ESP_LOGW(kTag, "http server start exhausted retries");
        return false;
    }

    for (const PortalRoute &route : kRoutes) {
        httpd_uri_t uri = {};
        uri.uri = route.uri;
        uri.method = route.method;
        uri.handler = route.handler;
        err = httpd_register_uri_handler(s_http_server, &uri);
        if (err != ESP_OK) {
            ESP_LOGW(kTag, "uri register failed: %s", esp_err_to_name(err));
            httpd_stop(s_http_server);
            s_http_server = nullptr;
            return false;
        }
    }
    ESP_LOGI(kTag, "http server started on port %d", kHttpPort);
    return true;
}

void stop_portal_http_server()
{
    if (!s_http_server) {
        return;
    }
    httpd_stop(s_http_server);
    s_http_server = nullptr;
    ESP_LOGI(kTag, "http server stopped");
}

// ── DNS 劫持任务 ─────────────────────────────────────────
EXT_RAM_BSS_ATTR uint8_t s_dns_buf[kCaptiveDnsPacketSize];

class ScopedSocketDescriptor {
public:
    explicit ScopedSocketDescriptor(int fd) : fd_(fd) {}
    ~ScopedSocketDescriptor() { if (fd_ >= 0) close(fd_); }
    ScopedSocketDescriptor(const ScopedSocketDescriptor &) = delete;
    ScopedSocketDescriptor &operator=(const ScopedSocketDescriptor &) = delete;
    int get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }
private:
    int fd_ = -1;
};

void captive_dns_task(void *)
{
    ScopedSocketDescriptor sock(socket(AF_INET, SOCK_DGRAM, IPPROTO_IP));
    if (!sock) {
        ESP_LOGW(kTag, "dns socket failed");
        s_dns_task_handle = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    timeval timeout = {};
    timeout.tv_sec = kDnsSocketTimeoutSec;
    setsockopt(sock.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(kDnsPort);
    if (bind(sock.get(), (sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGW(kTag, "dns bind failed");
        s_dns_task_handle = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    ESP_LOGI(kTag, "captive dns started");
    while (s_portal_gate.active()) {
        memset(s_dns_buf, 0, sizeof(s_dns_buf));
        sockaddr_in from = {};
        socklen_t from_len = sizeof(from);
        int len = recvfrom(sock.get(), s_dns_buf, sizeof(s_dns_buf),
                           0, (sockaddr *)&from, &from_len);
        if (len < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                continue;
            }
            break;
        }
        if (len == 0) {
            continue;
        }
        int resp_len = build_captive_dns_response(s_dns_buf, len,
                                                  s_dns_buf, sizeof(s_dns_buf));
        if (resp_len > 0) {
            sendto(sock.get(), s_dns_buf, resp_len, 0,
                   (sockaddr *)&from, from_len);
        }
    }

    ESP_LOGI(kTag, "captive dns stopped");
    s_dns_task_handle = nullptr;
    vTaskDelete(nullptr);
}

bool start_captive_dns()
{
    if (s_dns_task_handle) {
        return true;
    }
    BaseType_t ok = xTaskCreatePinnedToCore(
        captive_dns_task, "xiaomi_dns",
        kDnsTaskStack, nullptr,
        kDnsTaskPriority, &s_dns_task_handle, kDnsTaskCore);
    return ok == pdPASS;
}

void stop_captive_dns()
{
    // AtomicTaskLifecycleGate::request_stop() 会让 DNS 任务退出循环
    // 但这里我们用 portal_gate 的 active() 状态，stop 时 gate 会变为 inactive
    // DNS 任务会在下一次 recvfrom 超时后自行退出
    // 等待一小段时间确保退出
    if (s_dns_task_handle) {
        for (int i = 0; i < 30 && s_dns_task_handle; ++i) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        s_dns_task_handle = nullptr;
    }
}

// ── Captive Portal DHCP 配置 ─────────────────────────────
void configure_portal_dhcp()
{
    esp_netif_t *ap_netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (!ap_netif) {
        ESP_LOGW(kTag, "ap netif not found");
        return;
    }

    esp_err_t err = esp_netif_dhcps_stop(ap_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGW(kTag, "dhcps stop failed: %s", esp_err_to_name(err));
    }

    // 设置 DNS 指向自身
    esp_netif_dns_info_t dns = {};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = ipaddr_addr(kPortalIp);
    esp_netif_set_dns_info(ap_netif, ESP_NETIF_DNS_MAIN, &dns);

    // 设置 captive portal URI
    static char captive_uri[64];
    strlcpy(captive_uri, kPortalUrl, sizeof(captive_uri));
    esp_netif_dhcps_option(ap_netif, ESP_NETIF_OP_SET,
                           ESP_NETIF_CAPTIVEPORTAL_URI,
                           captive_uri, strlen(captive_uri));

    err = esp_netif_dhcps_start(ap_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
        ESP_LOGW(kTag, "dhcps start failed: %s", esp_err_to_name(err));
    }
    s_captive_dhcp_configured = true;
}

// ── AP SSID 管理 ─────────────────────────────────────────
bool save_original_ap_ssid()
{
    wifi_config_t cfg = {};
    esp_err_t err = esp_wifi_get_config(WIFI_IF_AP, &cfg);
    if (err != ESP_OK) {
        return false;
    }
    strlcpy(s_original_ap_ssid, (const char *)cfg.ap.ssid,
            sizeof(s_original_ap_ssid));
    s_original_ap_ssid_saved = true;
    return true;
}

bool apply_portal_ap_ssid()
{
    wifi_config_t cfg = {};
    esp_err_t err = esp_wifi_get_config(WIFI_IF_AP, &cfg);
    if (err != ESP_OK) {
        return false;
    }
    strlcpy((char *)cfg.ap.ssid, s_portal_ssid, sizeof(cfg.ap.ssid));
    cfg.ap.ssid_len = strlen(s_portal_ssid);
    if (kPortalApPassword[0]) {
        cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
        strlcpy((char *)cfg.ap.password, kPortalApPassword,
                sizeof(cfg.ap.password));
    } else {
        cfg.ap.authmode = WIFI_AUTH_OPEN;
    }
    cfg.ap.max_connection = kPortalMaxConnections;
    err = esp_wifi_set_config(WIFI_IF_AP, &cfg);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "set ap config failed: %s", esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(kTag, "ap ssid set to %s", s_portal_ssid);
    return true;
}

bool restore_original_ap_ssid()
{
    if (!s_original_ap_ssid_saved || !s_original_ap_ssid[0]) {
        return false;
    }
    wifi_config_t cfg = {};
    esp_err_t err = esp_wifi_get_config(WIFI_IF_AP, &cfg);
    if (err != ESP_OK) {
        return false;
    }
    strlcpy((char *)cfg.ap.ssid, s_original_ap_ssid, sizeof(cfg.ap.ssid));
    cfg.ap.ssid_len = strlen(s_original_ap_ssid);
    err = esp_wifi_set_config(WIFI_IF_AP, &cfg);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "restore ap ssid failed: %s", esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(kTag, "ap ssid restored to %s", s_original_ap_ssid);
    return true;
}

} // namespace

// ── 公开接口 ─────────────────────────────────────────────
bool xiaomi_login_portal_start()
{
    // 检查是否已在运行
    AtomicTaskStartClaim claim = s_portal_gate.try_begin_start();
    if (claim == AtomicTaskStartClaim::AlreadyActive) {
        ESP_LOGW(kTag, "portal already active");
        return true;
    }
    if (claim == AtomicTaskStartClaim::Stopping) {
        ESP_LOGW(kTag, "portal still stopping");
        return false;
    }

    s_status.store(XiaomiLoginPortalStatus::kStarting,
                   std::memory_order_release);
    ESP_LOGI(kTag, "starting xiaomi login portal");

    // 读取 MAC 生成 SSID
    uint8_t mac[6] = {};
    if (esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP) != ESP_OK) {
        ESP_LOGW(kTag, "read mac failed");
        s_portal_gate.mark_stopped();
        s_status.store(XiaomiLoginPortalStatus::kFailed,
                       std::memory_order_release);
        return false;
    }
    format_portal_ssid(mac[4], mac[5]);

    // 如果现有配网门户正在运行，先停止
    if (setup_portal_start_requested() || setup_portal_stop_requested()) {
        request_setup_portal_stop();
        // 给配网门户一点时间关闭
        for (int i = 0; i < 50; ++i) {
            if (!setup_portal_start_requested()) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

    // 确保 WiFi 处于 APSTA 模式
    wifi_mode_t mode = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&mode) != ESP_OK ||
        (mode != WIFI_MODE_STA && mode != WIFI_MODE_APSTA)) {
        // WiFi 未初始化或不在正确模式，尝试切换
        if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK) {
            ESP_LOGW(kTag, "set APSTA mode failed");
            s_portal_gate.mark_stopped();
            s_status.store(XiaomiLoginPortalStatus::kFailed,
                           std::memory_order_release);
            return false;
        }
    }

    // 保存原 AP SSID 并应用新 SSID
    save_original_ap_ssid();
    if (!apply_portal_ap_ssid()) {
        s_portal_gate.mark_stopped();
        s_status.store(XiaomiLoginPortalStatus::kFailed,
                       std::memory_order_release);
        return false;
    }

    // 配置 captive portal DHCP
    configure_portal_dhcp();

    // 启动 DNS 劫持
    if (!start_captive_dns()) {
        ESP_LOGW(kTag, "captive dns start failed");
        // 非致命，继续
    }

    // 启动 HTTP 服务器
    if (!start_portal_http_server()) {
        stop_captive_dns();
        restore_original_ap_ssid();
        s_portal_gate.mark_stopped();
        s_status.store(XiaomiLoginPortalStatus::kFailed,
                       std::memory_order_release);
        return false;
    }

    // 重置 passport 状态
    s_passport_op.store(PassportOp::kNone, std::memory_order_release);
    s_passport_result = {};

    s_portal_gate.mark_running();
    s_status.store(XiaomiLoginPortalStatus::kRunning,
                   std::memory_order_release);

    // 启动全局超时（5 分钟后自动关闭，防止 AP 常驻）
    xTaskCreatePinnedToCore(global_timeout_task, "xiaomi_timeout",
                            2048, nullptr, 1, nullptr, 0);

    ESP_LOGI(kTag, "portal running: ssid=%s url=%s", s_portal_ssid, kPortalUrl);
    return true;
}

bool xiaomi_login_portal_stop()
{
    if (!s_portal_gate.active()) {
        return true;
    }
    // 防止并发 stop（auto-stop 和 global-timeout 可能同时触发）
    bool expected = false;
    if (!s_stop_in_progress.compare_exchange_strong(expected, true,
                                                    std::memory_order_acq_rel)) {
        return true; // 另一个 stop 正在进行
    }

    s_status.store(XiaomiLoginPortalStatus::kStopping,
                   std::memory_order_release);
    ESP_LOGI(kTag, "stopping xiaomi login portal");

    // 停止 HTTP 服务器
    stop_portal_http_server();

    // 停止 DNS
    s_portal_gate.request_stop();
    stop_captive_dns();

    // 恢复原 AP SSID
    restore_original_ap_ssid();

    s_status.store(XiaomiLoginPortalStatus::kIdle,
                   std::memory_order_release);
    s_portal_gate.mark_stopped();
    s_stop_in_progress.store(false, std::memory_order_release);
    ESP_LOGI(kTag, "portal stopped");
    return true;
}

XiaomiLoginPortalStatus xiaomi_login_portal_status()
{
    return s_status.load(std::memory_order_acquire);
}

bool xiaomi_login_portal_active()
{
    return s_portal_gate.active();
}

const char *xiaomi_login_portal_ssid()
{
    return s_portal_ssid;
}
