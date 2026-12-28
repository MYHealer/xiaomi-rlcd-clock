// 小聆 AI 后端：入站文本与二进制音频分发。
#pragma once

#include "xiaozhi_audio_frames.h"
#include "xiaozhi_websocket_session.h"

#include <stddef.h>
#include <stdint.h>

// 处理小聆 JSON 文本帧（connected / started / result / finish / closed / error / mcp）。
bool xiaoling_handle_incoming_text_frame(xiaozhi_websocket::WebsocketSession *session,
                                         char *buffer,
                                         size_t buffer_capacity,
                                         size_t received);
// 处理小聆下行二进制音频帧（裸 Opus 或 2 字节长度前缀 Opus）。
bool xiaoling_decode_incoming_audio(xiaozhi_websocket::WebsocketSession *session,
                                    uint8_t *data,
                                    size_t len,
                                    VoiceCodecRuntime *codec_runtime,
                                    XiaozhiAudioDecodeBuffers *buffers);
// 停止并释放 HTTP TTS / SSE 字幕后台任务。
void xiaoling_tts_url_stop();
// 绑定/解绑当前活跃会话（会话建立时绑定、销毁前解绑），供合成事件回填状态。
void xiaoling_set_conversation_session(xiaozhi_websocket::WebsocketSession *session);
// 调试：注入一条带 TTS URL 的 result 帧，验证下行 MP3 播放链路（仅测试用）。
void xiaoling_tts_inject_test_url(const char *url);
