// 小聆 AI 后端：WebSocket 连接、全双工会话启动与打断控制。
#pragma once

#include "xiaozhi_websocket_session.h"

#include <stddef.h>

// 打开小聆交互长连接并等待 action=connected。
bool xiaoling_ws_open(xiaozhi_websocket::WebsocketSession *session,
                      const char *token);
// 发送 action=start 并等待匹配的 action=started，成功后写入 session->session_id。
bool xiaoling_start_voice_session(xiaozhi_websocket::WebsocketSession *session,
                                  char *buffer,
                                  size_t buffer_capacity);
// 唤醒打断：上报 reply_interrupted，取消旧会话并开启新会话。
bool xiaoling_send_abort_and_restart(xiaozhi_websocket::WebsocketSession *session,
                                     char *buffer,
                                     size_t buffer_capacity);
// 仅发送新的全双工 start（会话回归聆听时使用）。
bool xiaoling_send_start_session(xiaozhi_websocket::WebsocketSession *session);
