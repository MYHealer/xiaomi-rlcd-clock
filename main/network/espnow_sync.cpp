// ESP-NOW 多设备播放对齐实现。
#include "espnow_sync.h"

#include <esp_log.h>
#include <esp_mac.h>
#include <esp_now.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <string.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

static const char *TAG = "espnow_sync";

static constexpr uint8_t kMagic[2] = {0xAE, 0x53};
static constexpr uint8_t kVersion = 1;
static constexpr uint32_t kPeerTimeoutMs = 5000;
static constexpr uint32_t kMinSendIntervalMs = 200;

static SemaphoreHandle_t s_mutex = nullptr;
static uint8_t s_peer_mac[ESP_NOW_ETH_ALEN];
static bool s_peer_known = false;
static uint32_t s_last_send_tick = 0;

// 对端快照（recv 回调写入，UI 任务读取计算 drift）
static int64_t s_remote_position_ms = 0;
static int64_t s_remote_timestamp_us = 0;
static uint32_t s_remote_song_hash = 0;
static uint32_t s_remote_recv_tick = 0;  // 收到包时的本机 tick
static uint32_t s_last_recv_tick = 0;
static bool s_remote_paused = false;     // 对端是否暂停（暂停时插值冻结）
static bool s_remote_valid = false;

static int32_t s_drift_ms = 0;
static EspNowSyncRole s_role = kEspNowSyncIdle;
static bool s_initialized = false;

// 本机上次发送的 song_hash（用于判断是否同一首歌）
static uint32_t s_local_song_hash = 0;

// FNV-1a 32-bit hash
static uint32_t fnv1a_hash(const char *str)
{
    uint32_t h = 0x811c9dc5u;
    while (*str) {
        h ^= static_cast<uint8_t>(*str++);
        h *= 0x01000193u;
    }
    return h;
}

static uint32_t compute_song_hash(const char *title, const char *artist)
{
    uint32_t h = fnv1a_hash(title ? title : "");
    const char *a = artist ? artist : "";
    while (*a) {
        h ^= static_cast<uint8_t>(*a++);
        h *= 0x01000193u;
    }
    return h;
}

static void on_espnow_recv(const esp_now_recv_info_t *info,
                           const uint8_t *data, int len)
{
    if (!info || !data || len < static_cast<int>(sizeof(EspNowSyncPacket))) {
        return;
    }
    const auto *pkt = reinterpret_cast<const EspNowSyncPacket *>(data);
    if (pkt->magic[0] != kMagic[0] || pkt->magic[1] != kMagic[1]) {
        return;
    }
    if (pkt->version != kVersion) {
        return;
    }

    if (!s_mutex) return;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(5)) != pdTRUE) return;

    // 学习对端 MAC（首次收到时注册为单播 peer）
    if (!s_peer_known && info->src_addr) {
        memcpy(s_peer_mac, info->src_addr, ESP_NOW_ETH_ALEN);
        esp_now_peer_info_t peer = {};
        memcpy(peer.peer_addr, s_peer_mac, ESP_NOW_ETH_ALEN);
        peer.channel = 0;
        peer.ifidx = WIFI_IF_STA;
        esp_now_add_peer(&peer);
        s_peer_known = true;
        ESP_LOGI(TAG, "learned peer " MACSTR, MAC2STR(s_peer_mac));
    }

    // 忽略非 peer 包
    if (!s_peer_known || memcmp(info->src_addr, s_peer_mac, ESP_NOW_ETH_ALEN) != 0) {
        xSemaphoreGive(s_mutex);
        return;
    }

    // 忽略无效位置（负数 = 对端计数器未就绪）
    if (pkt->position_ms < 0) {
        xSemaphoreGive(s_mutex);
        return;
    }

    // 存储对端快照（drift 计算在 UI 任务中延迟执行）
    s_remote_position_ms = pkt->position_ms;
    s_remote_timestamp_us = pkt->timestamp_us;
    s_remote_song_hash = pkt->song_hash;
    s_remote_paused = (pkt->flags & 2) != 0;  // 对端暂停时插值冻结
    // 记录"收到"时刻的本机 tick：用本机流逝时间插值对端位置
    s_remote_recv_tick = xTaskGetTickCount();
    s_last_recv_tick = s_remote_recv_tick;
    s_remote_valid = true;

    xSemaphoreGive(s_mutex);
}

static void on_espnow_sent(const esp_now_send_info_t *info,
                           esp_now_send_status_t status)
{
    (void)info;
    (void)status;
}

void espnow_sync_init(void)
{
    /* ESP-NOW 只初始化一次，之后常驻。
     * 绝不在 disconnect 时 deinit —— 两端会同时 deinit 导致
     * 谁也发不出去，且 s_initialized 仍为 true 时重连会跳过 init，
     * 但 peer 表已被清空且再也学不到新 peer → 永久失联。 */
    if (s_initialized) {
        // 重连：只重置会话状态，保留 ESP-NOW 与已学 peer
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_drift_ms = 0;
        s_remote_valid = false;
        s_role = kEspNowSyncIdle;
        xSemaphoreGive(s_mutex);
        ESP_LOGI(TAG, "re-armed (peer_known=%d)", (int)s_peer_known);
        return;
    }

    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) {
        ESP_LOGE(TAG, "failed to create mutex");
        return;
    }

    esp_err_t err = esp_now_init();
    if (err != ESP_OK && err != ESP_ERR_ESPNOW_EXIST) {
        ESP_LOGE(TAG, "esp_now_init failed: %s", esp_err_to_name(err));
        return;
    }

    esp_now_register_recv_cb(on_espnow_recv);
    esp_now_register_send_cb(on_espnow_sent);

    // 注册广播 peer（发现阶段用）
    esp_now_peer_info_t broadcast = {};
    memset(broadcast.peer_addr, 0xFF, ESP_NOW_ETH_ALEN);
    broadcast.channel = 0;
    broadcast.ifidx = WIFI_IF_STA;
    err = esp_now_add_peer(&broadcast);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "add broadcast peer failed: %s", esp_err_to_name(err));
    }

    s_initialized = true;
    ESP_LOGI(TAG, "initialized");
}

void espnow_sync_deinit(void)
{
    if (!s_initialized) return;
    /* 不调用 esp_now_deinit()：ESP-NOW 常驻，否则两端同时断开后
     * 没有任何一方能再发起广播 → peer 永远学不回来。
     * 这里只清会话状态，peer 保留（同一批设备下次可直接单播）。 */
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_role = kEspNowSyncIdle;
    s_drift_ms = 0;
    s_remote_valid = false;
    xSemaphoreGive(s_mutex);
    ESP_LOGI(TAG, "session released (esp-now kept alive)");
}

void espnow_sync_notify_position(int64_t position_ms, bool playing, bool paused,
                                  const char *title, const char *artist)
{
    if (!s_initialized) return;

    // 限速 ESP-NOW 发送
    const uint32_t now = xTaskGetTickCount();
    const uint32_t elapsed_ms = (now - s_last_send_tick) * portTICK_PERIOD_MS;
    if (elapsed_ms < kMinSendIntervalMs) return;

    s_local_song_hash = compute_song_hash(title, artist);

    EspNowSyncPacket pkt = {};
    pkt.magic[0] = kMagic[0];
    pkt.magic[1] = kMagic[1];
    pkt.version = kVersion;
    pkt.flags = (playing ? 1 : 0) | (paused ? 2 : 0);
    pkt.song_hash = s_local_song_hash;
    pkt.position_ms = static_cast<int32_t>(position_ms);
    pkt.timestamp_us = esp_timer_get_time();

    // 优先单播已知 peer，否则广播
    const uint8_t *target = s_peer_known
        ? s_peer_mac
        : (const uint8_t *)"\xff\xff\xff\xff\xff\xff";
    esp_err_t err = esp_now_send(target, reinterpret_cast<const uint8_t*>(&pkt), sizeof(pkt));
    if (err == ESP_OK) {
        s_last_send_tick = now;
    }
}

// UI 任务调用：用本机 I2S 输出量与对端 I2S 输出量的差值计算 drift。
// drift = local_i2s - remote_i2s（正 = 本机超前，需塞静音减速）
// 对端位置通过 ESP-NOW 包插值获得。
void espnow_sync_update_drift(int64_t local_pos_ms)
{
    if (!s_initialized || !s_mutex) return;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(5)) != pdTRUE) return;

    // 检查对端超时
    const uint32_t now = xTaskGetTickCount();
    if (s_peer_known && s_remote_valid) {
        const uint32_t recv_age_ms = (now - s_last_recv_tick) * portTICK_PERIOD_MS;
        if (recv_age_ms > kPeerTimeoutMs) {
            s_remote_valid = false;
            s_role = kEspNowSyncIdle;
            s_drift_ms = 0;
            xSemaphoreGive(s_mutex);
            return;
        }
    }

    if (!s_remote_valid) {
        xSemaphoreGive(s_mutex);
        return;
    }

    // 用本机流逝时间插值对端位置：
    // 两端基准统一为本机 tick，消除 200ms 发送间隔造成的锯齿。
    const uint32_t local_elapsed_ms =
        (xTaskGetTickCount() - s_remote_recv_tick) * portTICK_PERIOD_MS;
    // 对端暂停时 position 不再增长，插值必须冻结，否则会高估 remote
    const int64_t remote_now_ms =
        s_remote_position_ms + (s_remote_paused ? 0 : (int64_t)local_elapsed_ms);

    // drift = 本机 - 对端（正 = 本机超前，需塞静音）
    s_drift_ms = static_cast<int32_t>(local_pos_ms - remote_now_ms);

    ESP_LOGI(TAG, "drift=%ld ms (local=%lld remote=%lld)",
             (long)s_drift_ms, (long long)local_pos_ms, (long long)s_remote_position_ms);

    // 正 drift = 本机超前 → follower（需塞静音）
    // 负 drift = 本机落后 → leader（正常播放）
    if (s_drift_ms > 0) {
        s_role = kEspNowSyncFollower;
    } else {
        s_role = kEspNowSyncLeader;
    }

    xSemaphoreGive(s_mutex);
}

EspNowSyncStatus espnow_sync_status(void)
{
    EspNowSyncStatus status = {};
    if (!s_mutex || xSemaphoreTake(s_mutex, pdMS_TO_TICKS(5)) != pdTRUE) {
        return status;
    }
    status.role = s_role;
    status.drift_ms = s_drift_ms;
    status.last_recv_ms = s_last_recv_tick;
    xSemaphoreGive(s_mutex);
    return status;
}

int32_t espnow_sync_drift_adjustment(void)
{
    if (!s_mutex) return 0;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(5)) != pdTRUE) return 0;

    int32_t drift = s_drift_ms;
    xSemaphoreGive(s_mutex);

    // drift ≤ 0 → 本机落后，不调整（等对端追上）
    if (drift <= 0) return 0;

    // 比例调整：drift 越大减速越多，上限 200ms/s（过大塞静音会爆音）
    int32_t adj = drift / 4;              // 250ms 偏差 → 62ms/s
    if (adj < 20) adj = 20;               // 最小 20ms/s，避免小偏差不收敛
    if (adj > 200) adj = 200;             // 上限，防止爆音
    return adj;
}
