// ESP-NOW 多设备播放对齐模块。
//
// 两台 MiPlay 设备通过 ESP-NOW 交换播放位置，自动检测漂移并渐进调整。
// 无需静态配对 —— 广播发现 + 自动学习对端 MAC。
#pragma once

#include <cstdint>

// 同步数据包（20 字节，ESP-NOW max 250）
struct __attribute__((packed)) EspNowSyncPacket {
    uint8_t  magic[2];       // {0xAE, 0x53}
    uint8_t  version;        // 协议版本 = 1
    uint8_t  flags;          // bit0: is_playing, bit1: is_paused
    uint32_t song_hash;      // title+artist FNV-1a hash
    int32_t  position_ms;    // 当前播放位置
    int64_t  timestamp_us;   // 发送方 esp_timer_get_time()
};

static_assert(sizeof(EspNowSyncPacket) == 20, "sync packet must be 20 bytes");

// 同步状态（供 UI 显示）
enum EspNowSyncRole : uint8_t {
    kEspNowSyncIdle = 0,     // 未同步
    kEspNowSyncLeader = 1,   // 本机领先，发送同步包
    kEspNowSyncFollower = 2, // 本机跟随，接收调整
};

struct EspNowSyncStatus {
    EspNowSyncRole role;
    int32_t drift_ms;        // 与对端的偏差（正=本机超前）
    uint32_t last_recv_ms;   // 上次收到对端包的时间（相对 ticks）
};

// 初始化 ESP-NOW 同步（WiFi STA 必须已启动）
void espnow_sync_init(void);

// 关闭 ESP-NOW 同步
void espnow_sync_deinit(void);

// 本地位置更新时调用，广播同步包
void espnow_sync_notify_position(int64_t position_ms, bool playing, bool paused,
                                  const char *title, const char *artist);

// 获取当前同步状态
EspNowSyncStatus espnow_sync_status(void);

// UI 任务调用：用本机插值位置计算 drift（每 500ms 调一次）
void espnow_sync_update_drift(int64_t local_pos_ms);

// 获取本机漂移调整量（ms），用于插值位置修正
// 正值 = 本机应加速，负值 = 本机应减速
// 绝对值 > kHardJumpThreshold 时返回完整 drift（硬跳）
int32_t espnow_sync_drift_adjustment(void);
