// 小聆 AI 后端：入站文本、MCP 适配与 HTTP TTS 播放。
#include "xiaoling_protocol.h"

#include "app_tick_time.h"
#include "network_http_transaction_lock.h"
#include "network_https_resources.h"
#include "network_task_guards.h"
#include "scoped_http_client.h"
#include "xiaoling_activation.h"
#include "xiaoling_config.h"
#include "xiaoling_miniapp_mcp.h"
#include "xiaozhi_conversation_events.h"
#include "xiaozhi_mcp.h"
#include "xiaozhi_tts_playback.h"
#include "xiaozhi_voice.h"

#include <cJSON.h>
#include <esp_attr.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_mp3_dec.h>
#include <esp_ae_rate_cvt.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

constexpr const char *kTag = "Xiaoling";
constexpr const char *kSynthesizedEvent = "{\"type\":\"tts\",\"state\":\"start\"}";
constexpr const char *kSynthesizedStop = "{\"type\":\"tts\",\"state\":\"stop\"}";
constexpr uint32_t kTtsTaskStackBytes = 8192;
constexpr uint32_t kTtsHttpTimeoutMs = 20000;
// 事务锁等待与 HTTP 超时分离：切换到 AI 页前已在跑的一轮笔记同步会
// 继续占锁 ~25s，锁等待必须大于它，否则 TTS 直接放弃（20s 实测不够）。
constexpr uint32_t kTtsLockWaitMs = 45000;
constexpr size_t kInputChunkCapacity = 8192;
constexpr size_t kPcmCapacitySamples = 4096;
constexpr size_t kTtsUrlSize = 1024;

// 当前活跃的小聆语音会话：STT/回复字幕、TTS 开始/停止等合成事件
// 必须回填到该会话的状态机（server_speaking/resume_listening_pending），
// 否则麦克风不会在 TTS 播放期间暂停、字幕也不会更新。
// 仅在小聆语音会话存活期间有效；会话关闭前由 AI 任务置空。
xiaozhi_websocket::WebsocketSession *s_conv_session = nullptr;

// 语音会话期间内部 DMA/DRAM 极紧张，静态缓冲放到 PSRAM，避免挤占
// LCD SPI DMA 与小聆 WebSocket/Opus 所需内部内存。
EXT_RAM_BSS_ATTR StackType_t s_tts_task_stack[kTtsTaskStackBytes / sizeof(StackType_t)];
StaticTask_t s_tts_task_buffer;
TaskHandle_t s_tts_task = nullptr;
std::atomic<bool> s_tts_task_running{false};
std::atomic<bool> s_tts_task_cancel{false};
EXT_RAM_BSS_ATTR char s_tts_url[kTtsUrlSize] = {};

const char *json_string(const cJSON *root, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsString(item) ? item->valuestring : nullptr;
}

bool json_bool(const cJSON *root, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsBool(item) && cJSON_IsTrue(item);
}

void publish_synthesized_event(const char *json)
{
    if (!s_conv_session) {
        return;
    }
    xiaozhi_conversation_events::update_incoming_text(s_conv_session,
                                                      json,
                                                      std::strlen(json));
}

void publish_stt(const char *text)
{
    if (!text || text[0] == '\0' || !s_conv_session) {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return;
    }
    cJSON_AddStringToObject(root, "type", "stt");
    cJSON_AddStringToObject(root, "text", text);
    char *serialized = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (serialized) {
        xiaozhi_conversation_events::update_incoming_text(s_conv_session,
                                                          serialized,
                                                          std::strlen(serialized));
        cJSON_free(serialized);
    }
}

void publish_assistant_text(const char *text)
{
    if (!text || text[0] == '\0' || strncmp(text, "% ", 2) == 0 || !s_conv_session) {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return;
    }
    cJSON_AddStringToObject(root, "type", "tts");
    cJSON_AddStringToObject(root, "state", "sentence_start");
    cJSON_AddStringToObject(root, "text", text);
    char *serialized = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (serialized) {
        xiaozhi_conversation_events::update_incoming_text(s_conv_session,
                                                          serialized,
                                                          std::strlen(serialized));
        cJSON_free(serialized);
    }
}

void publish_emotion(const char *emotion)
{
    if (!emotion || emotion[0] == '\0' || !s_conv_session) {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return;
    }
    cJSON_AddStringToObject(root, "type", "llm");
    cJSON_AddStringToObject(root, "emotion", emotion);
    char *serialized = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (serialized) {
        xiaozhi_conversation_events::update_incoming_text(s_conv_session,
                                                          serialized,
                                                          std::strlen(serialized));
        cJSON_free(serialized);
    }
}

// 将小聆 MCP 报文（JSON-RPC 位于 data 或顶层）转换为时钟工程现有 xiaozhi_mcp 的 payload 封装。
bool translate_mcp_request(const cJSON *mcp_obj,
                           char *out,
                           size_t out_len,
                           std::string *method_out)
{
    if (!mcp_obj || !out || out_len == 0) {
        return false;
    }
    cJSON *envelope = cJSON_CreateObject();
    cJSON *payload = envelope ? cJSON_CreateObject() : nullptr;
    if (!envelope || !payload) {
        cJSON_Delete(envelope);
        return false;
    }
    cJSON_AddStringToObject(envelope, "type", "mcp");
    cJSON_AddStringToObject(envelope, "session_id", "");
    cJSON_AddStringToObject(payload, "jsonrpc", "2.0");

    const char *method = json_string(mcp_obj, "method");
    if (method) {
        *method_out = method;
    }
    cJSON *child = mcp_obj->child;
    while (child) {
        if (strcmp(child->string, "jsonrpc") != 0 &&
            strcmp(child->string, "action") != 0 &&
            strcmp(child->string, "payload") != 0 &&
            strcmp(child->string, "cid") != 0 &&
            strcmp(child->string, "sid") != 0 &&
            strcmp(child->string, "code") != 0 &&
            strcmp(child->string, "desc") != 0) {
            cJSON *copy = cJSON_Duplicate(child, true);
            if (copy && !cJSON_AddItemToObject(payload, child->string, copy)) {
                cJSON_Delete(copy);
            }
        }
        child = child->next;
    }
    if (!cJSON_AddItemToObject(envelope, "payload", payload)) {
        cJSON_Delete(payload);
        cJSON_Delete(envelope);
        return false;
    }
    out[0] = '\0';
    const bool ok = cJSON_PrintPreallocated(envelope, out, static_cast<int>(out_len), false);
    cJSON_Delete(envelope);
    return ok;
}

bool translate_mcp_response(const char *response,
                            const char *method,
                            char *out,
                            size_t out_len)
{
    if (!response || response[0] == '\0' || !out || out_len == 0) {
        return false;
    }
    cJSON *envelope = cJSON_Parse(response);
    if (!envelope) {
        return false;
    }
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(envelope, "payload");
    if (!cJSON_IsObject(payload)) {
        cJSON_Delete(envelope);
        return false;
    }
    cJSON *mcp_data = cJSON_CreateObject();
    cJSON *flat = cJSON_CreateObject();
    if (!mcp_data || !flat) {
        cJSON_Delete(mcp_data);
        cJSON_Delete(flat);
        cJSON_Delete(envelope);
        return false;
    }
    cJSON_AddStringToObject(flat, "action", "mcp");
    cJSON_AddStringToObject(mcp_data, "jsonrpc", "2.0");
    if (method && method[0] != '\0') {
        cJSON_AddStringToObject(mcp_data, "method", method);
    }
    cJSON *child = payload->child;
    while (child) {
        cJSON *copy = cJSON_Duplicate(child, true);
        if (copy && !cJSON_AddItemToObject(mcp_data, child->string, copy)) {
            cJSON_Delete(copy);
        }
        child = child->next;
    }
    if (!cJSON_AddItemToObject(flat, "data", mcp_data)) {
        cJSON_Delete(mcp_data);
        cJSON_Delete(flat);
        cJSON_Delete(envelope);
        return false;
    }
    out[0] = '\0';
    const bool ok = cJSON_PrintPreallocated(flat, out, static_cast<int>(out_len), false);
    cJSON_Delete(flat);
    cJSON_Delete(envelope);
    return ok;
}

bool handle_mcp_frame(xiaozhi_websocket::WebsocketSession *session,
                      const cJSON *root,
                      char *scratch,
                      size_t scratch_len)
{
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    const cJSON *mcp_obj = cJSON_IsObject(data) ? data : root;
    std::string method;
    {
        const char *tool_method = json_string(mcp_obj, "method");
        const cJSON *tool_params = cJSON_GetObjectItemCaseSensitive(mcp_obj, "params");
        const char *tool_name = json_string(tool_params, "name");
        if (tool_method && strcmp(tool_method, "tools/call") == 0 &&
            xiaoling_miniapp::is_builtin_tool(tool_name)) {
            if (!xiaoling_miniapp::handle_tool_call(mcp_obj, scratch, scratch_len)) {
                return false;
            }
            return xiaozhi_websocket::websocket_send_text(session, scratch);
        }
    }
    if (!translate_mcp_request(mcp_obj, scratch, scratch_len, &method)) {
        return false;
    }
    const bool weather_city_call = xiaozhi_mcp_message_calls_weather_city(
        scratch, std::strlen(scratch));
    bool lock_suspended = false;
    if (weather_city_call) {
        xiaozhi_voice_pause_streaming();
        lock_suspended = xiaozhi_websocket::suspend_websocket_transaction_lock(session);
    }
    constexpr size_t kMcpResponseSize = 16384;
    char *response = static_cast<char *>(
        heap_caps_malloc(kMcpResponseSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!response) {
        return false;
    }
    response[0] = '\0';
    const XiaozhiMcpMessageResult result = xiaozhi_mcp_handle_message(
        scratch,
        std::strlen(scratch),
        session->session_id,
        response,
        kMcpResponseSize,
        !session->exit_after_reply_requested);
    if (result == kXiaozhiMcpHandledWithResponse && method == "tools/list") {
        // 把小聆小应用工具（能力查询/安装/退出/描述/动作）并入 tools/list。
        cJSON *envelope = cJSON_Parse(response);
        const cJSON *payload = envelope ? cJSON_GetObjectItemCaseSensitive(envelope, "payload")
                                        : nullptr;
        if (cJSON_IsObject(payload) &&
            xiaoling_miniapp::append_tools_to_tools_list(const_cast<cJSON *>(payload))) {
            response[0] = '\0';
            cJSON_PrintPreallocated(envelope, response, static_cast<int>(kMcpResponseSize), false);
        }
        cJSON_Delete(envelope);
    }
    if (weather_city_call) {
        const bool restored = xiaozhi_websocket::restore_websocket_transaction_lock(
            session, lock_suspended);
        xiaozhi_voice_set_streaming(true);
        if (!restored) {
            free(response);
            return false;
        }
    }
    if (result != kXiaozhiMcpHandledWithResponse) {
        free(response);
        return true;
    }
    bool sent = translate_mcp_response(response, method.c_str(), scratch, scratch_len);
    if (sent) {
        sent = xiaozhi_websocket::websocket_send_text(session, scratch);
    } else {
        sent = xiaozhi_websocket::websocket_send_text(session, response);
    }
    free(response);
    return sent;
}

struct TtsDecodeContext {
    void *decoder = nullptr;
    void *rate_converter = nullptr;
    uint8_t *input = nullptr;
    int16_t *pcm = nullptr;
    size_t input_len = 0;
    int output_sample_rate = 0;
    bool failed = false;
};

void cleanup_tts_context(TtsDecodeContext *ctx)
{
    if (ctx->decoder) {
        esp_mp3_dec_close(ctx->decoder);
        ctx->decoder = nullptr;
    }
    if (ctx->rate_converter) {
        esp_ae_rate_cvt_close(ctx->rate_converter);
        ctx->rate_converter = nullptr;
    }
    free(ctx->input);
    free(ctx->pcm);
    ctx->input = nullptr;
    ctx->pcm = nullptr;
}

esp_err_t tts_http_event(esp_http_client_event_t *event)
{
    auto *ctx = static_cast<TtsDecodeContext *>(event->user_data);
    if (!ctx || !ctx->decoder || s_tts_task_cancel.load()) {
        return ESP_FAIL;
    }
    if (event->event_id != HTTP_EVENT_ON_DATA || !event->data || event->data_len <= 0) {
        return ESP_OK;
    }
    const uint8_t *cursor = static_cast<const uint8_t *>(event->data);
    size_t remaining = static_cast<size_t>(event->data_len);
    while (remaining > 0 && !s_tts_task_cancel.load()) {
        const size_t room = kInputChunkCapacity - ctx->input_len;
        if (room == 0) {
            ESP_LOGW(kTag, "小聆 TTS 输入缓冲溢出");
            ctx->failed = true;
            return ESP_FAIL;
        }
        const size_t take = remaining < room ? remaining : room;
        memcpy(ctx->input + ctx->input_len, cursor, take);
        ctx->input_len += take;
        cursor += take;
        remaining -= take;

        esp_audio_dec_in_raw_t raw = {};
        raw.buffer = ctx->input;
        raw.len = static_cast<uint32_t>(ctx->input_len);
        esp_audio_dec_out_frame_t out = {};
        out.buffer = reinterpret_cast<uint8_t *>(ctx->pcm);
        out.len = static_cast<uint32_t>(kPcmCapacitySamples * sizeof(int16_t));
        esp_audio_dec_info_t info = {};
        const esp_audio_err_t err = esp_mp3_dec_decode(ctx->decoder, &raw, &out, &info);
        if (err != ESP_AUDIO_ERR_OK) {
            if (err == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                ctx->failed = true;
                return ESP_FAIL;
            }
            // 输入不足一帧时等待下一块 HTTP 数据。
            if (ctx->input_len >= kInputChunkCapacity) {
                ctx->failed = true;
                return ESP_FAIL;
            }
            break;
        }
        if (raw.consumed < ctx->input_len) {
            memmove(ctx->input, ctx->input + raw.consumed, ctx->input_len - raw.consumed);
            ctx->input_len -= raw.consumed;
        } else {
            ctx->input_len = 0;
        }
        if (out.decoded_size == 0 || out.decoded_size % sizeof(int16_t) != 0) {
            continue;
        }
        const int rate = info.sample_rate ? static_cast<int>(info.sample_rate) : 16000;
        if (ctx->output_sample_rate == 0) {
            ctx->output_sample_rate = rate;
            ESP_LOGI(kTag, "小聆 TTS MP3 采样率=%dHz 声道=%u", rate, info.channel);
        }
        uint32_t sample_count = out.decoded_size / sizeof(int16_t);
        const int16_t *samples = ctx->pcm;
        if (rate != 16000) {
            if (!ctx->rate_converter) {
                esp_ae_rate_cvt_cfg_t cfg = {};
                cfg.src_rate = static_cast<uint32_t>(rate);
                cfg.dest_rate = 16000;
                cfg.channel = 1;
                cfg.bits_per_sample = 16;
                cfg.complexity = 2;
                cfg.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_MEMORY;
                if (esp_ae_rate_cvt_open(&cfg, &ctx->rate_converter) != ESP_AE_ERR_OK) {
                    ctx->failed = true;
                    return ESP_FAIL;
                }
            }
            uint32_t converted = kPcmCapacitySamples;
            if (esp_ae_rate_cvt_process(ctx->rate_converter,
                                        ctx->pcm,
                                        sample_count,
                                        ctx->pcm,
                                        &converted) != ESP_AE_ERR_OK) {
                ctx->failed = true;
                return ESP_FAIL;
            }
            sample_count = converted;
            // 就地重采样安全：目标采样率不高于源采样率时输出长度不会超过输入。
        }
        if (!xiaozhi_tts_playback_enqueue(samples, sample_count)) {
            ctx->failed = true;
            return ESP_FAIL;
        }
    }
    return s_tts_task_cancel.load() ? ESP_FAIL : ESP_OK;
}

void tts_url_task(void *)
{
    NetworkAwakeLockGuard awake;
    // 注意：不取全局 HTTP 事务锁。该锁被笔记/天气同步的整轮多请求连续持有
    // （实测可达 45s+），TTS 等锁必然超时。TTS 下载的是第三方 HTTPS，
    // 不受小米并发 TLS 限制；显示 DMA 安全由 NetworkDisplayDmaGuard 保证。
    NetworkDisplayDmaGuard display_guard(true);
    publish_synthesized_event(kSynthesizedEvent);
    {
        TtsDecodeContext ctx = {};
        ctx.input = static_cast<uint8_t *>(heap_caps_malloc(kInputChunkCapacity,
                                                            MALLOC_CAP_SPIRAM));
        ctx.pcm = static_cast<int16_t *>(heap_caps_malloc(
            kPcmCapacitySamples * sizeof(int16_t), MALLOC_CAP_SPIRAM));
        if (ctx.input && ctx.pcm &&
            esp_mp3_dec_open(nullptr, 0, &ctx.decoder) == ESP_AUDIO_ERR_OK) {
            esp_http_client_config_t config = {};
            config.url = s_tts_url;
            config.timeout_ms = kTtsHttpTimeoutMs;
            config.crt_bundle_attach = esp_crt_bundle_attach;
            config.event_handler = tts_http_event;
            config.user_data = &ctx;
            ScopedHttpClient client(&config);
            if (client) {
                const esp_err_t err = esp_http_client_perform(client.get());
                ESP_LOGI(kTag,
                         "小聆 TTS 下载完成: status=%d err=%s failed=%d",
                         esp_http_client_get_status_code(client.get()),
                         esp_err_to_name(err),
                         ctx.failed ? 1 : 0);
            }
        } else {
            ESP_LOGW(kTag, "小聆 TTS 解码资源分配失败");
        }
        cleanup_tts_context(&ctx);
    }
    if (!s_tts_task_cancel.load()) {
        publish_synthesized_event(kSynthesizedStop);
    }
    s_tts_task_running.store(false);
    s_tts_task = nullptr;
    vTaskDelete(nullptr);
}

bool start_tts_url_task(const char *url)
{
    if (!url || url[0] == '\0') {
        return false;
    }
    xiaoling_tts_url_stop();
    std::snprintf(s_tts_url, sizeof(s_tts_url), "%s", url);
    s_tts_task_cancel.store(false);
    s_tts_task_running.store(true);
    s_tts_task = xTaskCreateStaticPinnedToCore(tts_url_task,
                                               "xl_tts_url",
                                               kTtsTaskStackBytes / sizeof(StackType_t),
                                               nullptr,
                                               4,
                                               s_tts_task_stack,
                                               &s_tts_task_buffer,
                                               // MP3 解码较重，固定 CPU1，避免与
                                               // CPU0 上的 AFE feed/LVGL 争抢。
                                               1);
    if (!s_tts_task) {
        s_tts_task_running.store(false);
        s_tts_url[0] = '\0';
        return false;
    }
    return true;
}

void handle_result(xiaozhi_websocket::WebsocketSession *session,
                   const cJSON *root,
                   char *scratch,
                   size_t scratch_len)
{
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    if (!cJSON_IsObject(data)) {
        return;
    }
    const char *sub = json_string(data, "sub");
    const cJSON *nlp = cJSON_GetObjectItemCaseSensitive(data, "nlp");
    const char *emotion = json_string(data, "emotion");
    if (!emotion && cJSON_IsObject(nlp)) {
        emotion = json_string(nlp, "emotion");
    }
    publish_emotion(emotion);

    if (sub && strcmp(sub, "iat") == 0) {
        const char *text = json_string(data, "text");
        if (text && text[0] != '\0' && json_bool(data, "is_last")) {
            publish_stt(text);
        }
        return;
    }
    if (cJSON_IsObject(nlp)) {
        const char *nlp_text = json_string(nlp, "text");
        if (!nlp_text) {
            nlp_text = json_string(nlp, "content");
        }
        if (nlp_text) {
            publish_assistant_text(nlp_text);
        }
    }
    if (sub && strcmp(sub, "tts") == 0) {
        std::string url;
        const char *content = json_string(data, "content");
        if (content && xiaoling::base64_decode(content, url)) {
            ESP_LOGI(kTag, "小聆 TTS URL 已解码: %u bytes",
                     static_cast<unsigned>(url.size()));
            (void)start_tts_url_task(url.c_str());
        } else if (content) {
            // 部分响应直接给出明文 URL。
            (void)start_tts_url_task(content);
        }
    }
    (void)session;
    (void)scratch;
    (void)scratch_len;
}

} // namespace

void xiaoling_set_conversation_session(xiaozhi_websocket::WebsocketSession *session)
{
    s_conv_session = session;
}

void xiaoling_tts_url_stop()
{
    s_tts_task_cancel.store(true);
    if (s_tts_task_running.load() && s_tts_task) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void xiaoling_tts_inject_test_url(const char *url)
{
    if (!url || url[0] == '\0') {
        return;
    }
    // 构造与云端一致的 result/tts 帧（content 为明文 URL 分支），
    // 复用真实入站解析路径，session 不参与该分支，传 nullptr 安全。
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return;
    }
    cJSON_AddStringToObject(root, "action", "result");
    cJSON *data = cJSON_AddObjectToObject(root, "data");
    if (data) {
        cJSON_AddStringToObject(data, "sub", "tts");
        cJSON_AddStringToObject(data, "content", url);
    }
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) {
        return;
    }
    ESP_LOGI(kTag, "注入 TTS 测试帧: %s", url);
    (void)xiaoling_handle_incoming_text_frame(nullptr,
                                              text,
                                              std::strlen(text) + 1,
                                              std::strlen(text));
    cJSON_free(text);
}

bool xiaoling_handle_incoming_text_frame(xiaozhi_websocket::WebsocketSession *session,
                                         char *buffer,
                                         size_t buffer_capacity,
                                         size_t received)
{
    if (!buffer || buffer_capacity == 0 || received == 0 ||
        received > buffer_capacity) {
        return false;
    }
    cJSON *root = cJSON_ParseWithLength(buffer, received);
    if (!root) {
        return true;
    }
    const char *action = json_string(root, "action");
    // result 帧不依赖会话对象（TTS/字幕经 s_conv_session 回填），
    // 允许调试注入；其余帧（mcp 等）必须有会话。
    if (!session && !(action && strcmp(action, "result") == 0)) {
        cJSON_Delete(root);
        return false;
    }
    if (action && strcmp(action, "mcp") == 0) {
        (void)handle_mcp_frame(session, root, buffer, buffer_capacity);
    } else if (action && strcmp(action, "result") == 0) {
        handle_result(session, root, buffer, buffer_capacity);
    } else if (action && (strcmp(action, "finish") == 0 ||
                          strcmp(action, "closed") == 0 ||
                          strcmp(action, "error") == 0)) {
        const char *code = json_string(root, "code");
        if (strcmp(action, "error") == 0 && code && strcmp(code, "401") == 0) {
            xiaoling_invalidate_token();
        }
        if (strcmp(action, "error") == 0) {
            ESP_LOGW(kTag, "小聆云端错误: code=%s", code ? code : "unknown");
            xiaoling_tts_url_stop();
            publish_synthesized_event(kSynthesizedStop);
        } else if (!s_tts_task_running.load()) {
            publish_synthesized_event(kSynthesizedStop);
        }
    }
    cJSON_Delete(root);
    return true;
}

bool xiaoling_decode_incoming_audio(xiaozhi_websocket::WebsocketSession *session,
                                    uint8_t *data,
                                    size_t len,
                                    VoiceCodecRuntime *codec_runtime,
                                    XiaozhiAudioDecodeBuffers *buffers)
{
    return xiaozhi_decode_incoming_audio(session, data, len, codec_runtime, buffers);
}
