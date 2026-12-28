// 小米笔记 API 客户端 — TLS 连接 + 参数加密 + 分帧解析。
#pragma once

#include "xiaomi_note_state.h"

#include <cstddef>
#include <cstdint>

// 从云端拉取笔记列表，结果写入快照。
// 返回拉取到的笔记数量，失败返回 0。
size_t xiaomi_note_fetch_entries();

// 从云端拉取待办列表，追加到快照（start_index 之后）。
// 返回快照总条数（笔记+待办），失败返回 start_index。
size_t xiaomi_note_fetch_todo_entries(size_t start_index);
// 最近一次 xiaomi_note_fetch_todo_entries() 是否成功完成（false = 网络/解析失败）。
bool xiaomi_note_todo_fetch_succeeded();

// 测试凭据是否有效（GET guide/status）。
bool xiaomi_note_probe();

// ★ 预载凭据（2026-09-16）。
//
// 为什么需要这个类型：`xiaomi_note_fetch_content()` 跑在专用任务上，而该任务
// 在内部 RAM 碎片化时会【降级到 PSRAM 栈】。PSRAM 栈任务一旦访问 NVS/flash，
// 关 cache 时 `esp_task_stack_is_sane_cache_disabled()` 断言必失败
// (cache_utils.c:127) —— 实测就是"点开笔记二级界面即重启"。
//
// 所以把凭据读取从任务内挪到任务外：调用方（UI/menu 任务，内部 RAM 栈）
// 先 Preload 好，任务内只传值、不碰 flash。这样即便栈降级到 PSRAM 也无害。
struct XiaomiNoteContentCredential {
    // 三个字段各 512 字节（NVS 中最长实测值），够用且远小于栈。
    static constexpr size_t kFieldSize = 512;
    char service_token[kFieldSize];
    char ssecurity[kFieldSize];
    char cuser_id[kFieldSize];

    // 必须在【内部 RAM 栈的任务】上调用（会读 NVS）。
    // 返回 false 表示凭据未配置或不完整。
    bool preload();

    // 任务内用：只判字段是否就绪，不触发任何 NVS 访问。
    bool loaded() const;
};

// 按需拉取单篇笔记完整内容（GET full/{id}）。
// 成功返回 true，content_buf 填充纯文本内容（NUL 结尾）。
//
// ★ cred 必须由调用方在【任务外】预先 preload() 好并传入 —— 本函数不读 NVS。
//   cred 为 nullptr 时按"凭据未配置"处理（不再自行读取，避免 PSRAM 栈崩溃）。
bool xiaomi_note_fetch_content(const char *note_id,
                               char *content_buf, size_t buf_size,
                               const XiaomiNoteContentCredential *cred);

// 路径常量（供 MCP handler 构建 create 请求）
extern const char *const kNoteApiBasePath;
extern const char *const kTodoApiPath;

// 通用 noteapi POST（供 MCP handler 的 create_todo/create_note 使用）。
// 参数与 noteapi_post 一致：extra_keys/values 会被 AES 加密后放入表单。
size_t noteapi_post_public(const XiaomiNoteContentCredential *cred,
                    const char *path,
                    const char **extra_keys, const char **extra_values,
                    size_t extra_count,
                    uint32_t request_count,
                    char *resp_buf, size_t resp_buf_size);

// 请求序号生成器（每次调用递增）

// 更新一条待办（POST records/{id}/update）。
//
// ★ 契约（实测，见 noteapi_pc.py）：
//   - etag 与 record_json 都以【明文】传入，本函数内部负责 AES 加密 + url_encode；
//     签名覆盖的是加密后的原值 —— 调用方不要预先加密。
//   - record_json 必须是 `{"type":"entity","contentJson":{...扁平 entity...,"assets":[]}}`
//     —— 发送是【扁平】的，接收才是嵌套 contentJson.entity（非对称）。
//   - id / eTag 是雪花 ID，必须按字符串处理（> 2^53）。
//
// 返回 0 表示传输成功且响应 code==0；非 0 为失败。
// 注意：code==0 不等于云端真的改了 —— 必须读回验证（本函数只做传输层判定）。
int xiaomi_note_update_todo(const char *id, const char *etag,
                            const char *record_json,
                            char *resp_buf, size_t resp_buf_size);
