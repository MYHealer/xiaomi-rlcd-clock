// 定义小智唤醒与实时对话互斥使用的 ESP-SR 语音管线。
#pragma once

enum class XiaozhiVoicePipelineMode {
    kNone,
    kWakeWord,
    kConversation,
};

// 唤醒词 6KB / 对话 10KB 在 AFE feed（AEC+降噪+WakeNet）下不够用，
// 2026-09-27 coredump 实锤 xiaozhi_feed 栈溢出。栈本身已在 PSRAM，
// 容量充裕，提到 16KB/20KB（对话含上行流式，需要更多余量）。
inline constexpr unsigned kXiaozhiWakeFeedTaskStackBytes = 16384;
inline constexpr unsigned kXiaozhiConversationFeedTaskStackBytes = 20480;

constexpr unsigned xiaozhi_voice_feed_task_stack_bytes(
    XiaozhiVoicePipelineMode mode)
{
    return mode == XiaozhiVoicePipelineMode::kConversation
               ? kXiaozhiConversationFeedTaskStackBytes
               : kXiaozhiWakeFeedTaskStackBytes;
}

constexpr bool xiaozhi_voice_pipeline_uses_wakenet(
    XiaozhiVoicePipelineMode mode)
{
    return mode == XiaozhiVoicePipelineMode::kWakeWord;
}

constexpr bool xiaozhi_voice_pipeline_streams_uplink(
    XiaozhiVoicePipelineMode mode)
{
    return mode == XiaozhiVoicePipelineMode::kConversation;
}
