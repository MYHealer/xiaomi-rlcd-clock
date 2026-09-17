// 声明工作页可见时的天气与每日文字补拉及天气状态刷新接口。
#pragma once

#include "app_event_group.h"
#include "ui_visible_sync_retry.h"

#include <stdint.h>
#include <time.h>

struct WeatherCacheStatusSnapshot;
struct DailySayingCacheSnapshot;

struct ActiveWorkPageState {
    bool history = false;
    bool gallery = false;
    bool calendar = false;
    bool weather_board = false;
    bool flip_clock = false;
    bool xiaozhi = false;
    bool weather_clock = false;
    bool aggregate_clock = false;
    bool miplay_player = false;
    bool xiaomi_notes = false;
    bool todo = false;
    bool uses_weather_data = false;
    bool uses_extended_weather_data = false;
    bool uses_daily_saying = false;
};

ActiveWorkPageState active_work_page_state_for_mode(int active_page,
                                                    bool normal_mode);

/* ── 后台联网门控：UI 每帧发布「当前活动页」的联网需求，供 network_sync_task 读取 ──
 *
 * 为什么需要：network_sync_task 的周期路径原先只看【页面是否被启用】
 * （enabled_work_page_data_requirements），而默认掩码启用了除音乐播放外的
 * 所有页面 → 即使在音乐模式，它仍每 60s 跑 NTP + 天气 + 每日一言 + 笔记
 * 共四条 TLS。内部 RAM 只剩数 KB 时这四条 TLS 会抢 DMA 内存，导致
 * AES 描述符分配失败（笔记/歌词 HTTPS 静默失败）、I2S 无声、屏幕残留。
 *
 * 本快照把门控从【页面是否启用】改为【当前正在看哪一页】：音乐模式不再
 * 触发天气/一言/笔记。用紧凑位掩码而非结构体，避免跨任务读到撕裂状态。
 *
 * 边界：只关【周期自动同步】；用户在设置里显式发起的 manual_* 请求和
 * 可见页补拉（kVisible*Bit）不受影响 —— 用户主动要的必须照做。 */
enum ActivePageNetworkNeed : uint32_t {
    kActivePageNeedNone     = 0,
    kActivePageNeedWeather  = 1u << 0,
    kActivePageNeedSaying   = 1u << 1,
    kActivePageNeedNotes    = 1u << 2,
    kActivePageNeedNtp      = 1u << 3,
};

/* UI 帧内调用：发布当前活动页的联网需求掩码（原子写，无锁） */
void publish_active_page_network_need(uint32_t need_mask);
/* 任意任务调用：读取当前活动页的联网需求掩码 */
uint32_t active_page_network_need_load(void);
/* 便捷判定：当前页是否允许跑该类周期 HTTPS（已含投屏硬闸门） */
bool active_page_allows_weather_sync(void);
bool active_page_allows_saying_sync(void);
bool active_page_allows_notes_sync(void);

/* ── 投屏会话硬闸门 ──
 * 由投屏连接的边沿回调调用（MiPlay/airkan 连上→true，断开/流结束→false）。
 * 置位期间无条件停掉天气/一言/笔记三类后台 HTTPS，把内部 RAM 让给
 * I2S DMA 与屏幕 SPI。不依赖 UI 任务是否在跑，比位掩码更可靠。 */
void set_casting_session_active(bool active);
bool casting_session_active(void);

void update_visible_weather_sync(const ActiveWorkPageState &state,
                                 time_t now,
                                 TickType_t tick_now,
                                 const WeatherCacheStatusSnapshot *cache_status,
                                 VisibleSyncRetryState<TickType_t> &retry);
void update_visible_daily_saying_sync(const ActiveWorkPageState &state,
                                      time_t now,
                                      TickType_t tick_now,
                                      const DailySayingCacheSnapshot *cache_status,
                                      VisibleSyncRetryState<TickType_t> &retry);
bool update_weather_clock_network_status(EventBits_t bits);
bool update_xiaomi_notes_network_status(EventBits_t bits);
