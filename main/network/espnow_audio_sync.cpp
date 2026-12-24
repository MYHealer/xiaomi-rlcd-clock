/*
 * 多设备音频对齐控制器 — 移植自小米 MiPlay 官方实现
 *
 * 逆向来源: libaudiomirror-jni.so
 *   _ZN6mirror8Renderer16fixAudioBufParamEf @ 0x236cac
 *
 * 核心思路（与小米一致）：
 *   1. 用 Sonic 变速不变调（time-stretch）做执行器，不改 I2S 时钟 → 不变调、不爆音
 *   2. 偏差分档处理：微调 / 常速 / 快进 / 丢弃重建
 *   3. 所有档位对齐到帧长整数倍（不整除会撕裂 PCM 帧）
 */

#include "espnow_audio_sync.h"
#include "esp_log.h"
#include <string.h>
#include <stdlib.h>

static const char *TAG = "AUD_SYNC";

/* ── 小米 fixAudioBufParam 的四档（等比 1×/2×/4×）── */
typedef enum {
    SYNC_TIER_RESTORE = 0,  /* 0×    : 已对齐，恢复正常速度 1.0 */
    SYNC_TIER_NORMAL,       /* 1×    : 轻微偏差，Sonic 微调 */
    SYNC_TIER_FAST,         /* 2×    : 偏差较大，加快追赶 */
    SYNC_TIER_DISCARD,      /* 4×    : 偏差过大，丢弃重建缓冲区 */
    SYNC_TIER_MAX
} sync_tier_t;

/* ── 阈值（ms）── */
#define SYNC_DEADZONE_MS      100    /* <100ms 不调（两音箱物理差+网络抖动范围内）*/
#define SYNC_TIER_NORMAL_MS   300    /* ≤300ms : 微调档 */
#define SYNC_TIER_FAST_MS     600    /* ≤600ms : 快进档  */
                                     /* >600ms : 丢弃档  */

/* ── Sonic 速度限幅（esp_ae_sonic 允许 [0.5, 2.0]）── */
#define SYNC_SPEED_MIN        0.90f
#define SYNC_SPEED_MAX        1.10f
#define SYNC_SPEED_NEUTRAL    1.00f

/* 每次调整的最大步进，避免速度突变 */
#define SYNC_SPEED_MAX_STEP   0.01f

typedef struct {
    int32_t      drift_ms;
    int32_t      frame_ms;
    sync_tier_t  tier;
    float        speed;
    uint32_t     tier_counts[SYNC_TIER_MAX];
    uint32_t     updates;
} audio_sync_ctx_t;

static audio_sync_ctx_t s_ctx = {
    .drift_ms   = 0,
    .frame_ms   = 20,
    .tier       = SYNC_TIER_RESTORE,
    .speed      = SYNC_SPEED_NEUTRAL,
};

/* ── 对齐到帧长整数倍（小米: new = (new / frame) * frame）── */
static int32_t align_to_frame(int32_t v, int32_t frame_ms)
{
    if (frame_ms <= 0) return v;
    return (v / frame_ms) * frame_ms;
}

void audio_sync_set_frame_ms(int32_t frame_ms)
{
    if (frame_ms > 0 && frame_ms <= 200) {
        s_ctx.frame_ms = frame_ms;
    }
}

void audio_sync_update_drift(int32_t drift_ms)
{
    s_ctx.drift_ms = drift_ms;
    s_ctx.updates++;
}

float audio_sync_calc_speed(bool *need_discard)
{
    if (need_discard) *need_discard = false;

    int32_t d = s_ctx.drift_ms;
    int32_t ad = d < 0 ? -d : d;

    ad = align_to_frame(ad, s_ctx.frame_ms);

    sync_tier_t tier;
    if (ad < SYNC_DEADZONE_MS) {
        tier = SYNC_TIER_RESTORE;
    } else if (ad <= SYNC_TIER_NORMAL_MS) {
        tier = SYNC_TIER_NORMAL;
    } else if (ad <= SYNC_TIER_FAST_MS) {
        tier = SYNC_TIER_FAST;
    } else {
        tier = SYNC_TIER_DISCARD;
    }

    s_ctx.tier = tier;
    s_ctx.tier_counts[tier]++;

    if (tier == SYNC_TIER_RESTORE) {
        float target = SYNC_SPEED_NEUTRAL;
        float diff = target - s_ctx.speed;
        if (diff > SYNC_SPEED_MAX_STEP) diff = SYNC_SPEED_MAX_STEP;
        if (diff < -SYNC_SPEED_MAX_STEP) diff = -SYNC_SPEED_MAX_STEP;
        s_ctx.speed += diff;
        return s_ctx.speed;
    }

    if (tier == SYNC_TIER_DISCARD) {
        if (need_discard) *need_discard = true;
        s_ctx.speed = SYNC_SPEED_NEUTRAL;
        return s_ctx.speed;
    }

    /* NORMAL / FAST 档：按偏差比例算目标速度 */
    float ratio = (tier == SYNC_TIER_FAST) ? 0.0008f : 0.0003f;
    float target = SYNC_SPEED_NEUTRAL + ((float)(-d)) * ratio;

    if (target > SYNC_SPEED_MAX) target = SYNC_SPEED_MAX;
    if (target < SYNC_SPEED_MIN) target = SYNC_SPEED_MIN;

    float diff = target - s_ctx.speed;
    if (diff > SYNC_SPEED_MAX_STEP) diff = SYNC_SPEED_MAX_STEP;
    if (diff < -SYNC_SPEED_MAX_STEP) diff = -SYNC_SPEED_MAX_STEP;
    s_ctx.speed += diff;

    return s_ctx.speed;
}

void audio_sync_reset(void)
{
    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.frame_ms = 20;
    s_ctx.tier = SYNC_TIER_RESTORE;
    s_ctx.speed = SYNC_SPEED_NEUTRAL;
}

void audio_sync_dump_stats(void)
{
    ESP_LOGI(TAG, "drift=%ld ms tier=%d speed=%.4f frame=%ldms updates=%lu "
                  "[restore:%lu normal:%lu fast:%lu discard:%lu]",
             (long)s_ctx.drift_ms, (int)s_ctx.tier, (double)s_ctx.speed,
             (long)s_ctx.frame_ms, (unsigned long)s_ctx.updates,
             (unsigned long)s_ctx.tier_counts[SYNC_TIER_RESTORE],
             (unsigned long)s_ctx.tier_counts[SYNC_TIER_NORMAL],
             (unsigned long)s_ctx.tier_counts[SYNC_TIER_FAST],
             (unsigned long)s_ctx.tier_counts[SYNC_TIER_DISCARD]);
}
