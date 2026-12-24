/*
 * 多设备音频对齐控制器 — 移植自小米 MiPlay 官方实现
 * 详见 espnow_audio_sync.cpp 头部说明与逆向证据。
 */

#ifndef ESPNOW_AUDIO_SYNC_H
#define ESPNOW_AUDIO_SYNC_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 设置当前音频帧时长（ms），用于档位对齐
 */
void audio_sync_set_frame_ms(int32_t frame_ms);

/**
 * @brief 更新与对端的播放位置偏差
 *
 * @param drift_ms  正 = 本机超前（需减速等待对端）
 *                  负 = 本机落后（需加速追赶）
 */
void audio_sync_update_drift(int32_t drift_ms);

/**
 * @brief 计算应施加的 Sonic 速度（变速不变调）
 *
 * 实现小米 fixAudioBufParam 的四档状态机：
 *   restore(<30ms) / normal(≤120ms) / fast(≤400ms) / discard(>400ms)
 *
 * @param[out] need_discard  为 true 时表示偏差过大，调用方应丢弃缓冲区重建
 * @return Sonic 速度，1.0 = 常速，>1 加速，<1 减速
 */
float audio_sync_calc_speed(bool *need_discard);

/** 复位控制器状态（切歌/断连时调用） */
void audio_sync_reset(void);

/** 打印统计（调试用） */
void audio_sync_dump_stats(void);

#ifdef __cplusplus
}
#endif

#endif /* ESPNOW_AUDIO_SYNC_H */
