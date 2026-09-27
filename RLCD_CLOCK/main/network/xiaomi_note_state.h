// 小米笔记状态管理 — NVS 凭据 + 内存笔记快照。
#pragma once

#include <cstddef>
#include <cstdint>

struct XiaomiNoteEntry {
    char id[24];           // Snowflake ID 字符串（超 double 精度）
    char subject[64];      // 标题
    char snippet[256];     // 摘要（前 ~200 字，换行替换为空格）
    uint32_t modify_date;  // 毫秒 epoch ÷ 1000
    uint32_t create_date;
    uint8_t status;        // 0=normal, 1=deleted
    uint8_t type;          // 0=note, 1=todo, 2=todo-checklist(带子项)
    uint8_t is_finish;     // 待办完成: 0=未完成, 1=已完成（笔记恒 0）
    uint8_t reserved[5];   // 保留 —— 保证结构体仍是 360 字节，TF 卡缓存兼容
};

// 待办类型判别（type 字段）
constexpr uint8_t kNoteTypeNote = 0;
constexpr uint8_t kNoteTypeTodo = 1;
constexpr uint8_t kNoteTypeTodoChecklist = 2;

// 清单待办的 subTodoEntities 解析能力上限（受 snippet[256] 约束��
//
// ★ 2026-09-15 实测扩容：原 N=6 会把"10 子项"的清单静默截断成 6 条，
//   用户看到"只显示 6 个"。容量核算（snippet[256]）：
//     头部 1 + 2N = 1 + 24 = 25 字节
//     文本 N × (16 + 1) = 12 × 17 = 204 字节
//     合计 229 字节 < 256 ✓
//   若再扩容需同步放大 snippet，并 bump note_persistence.cpp 的 kVersion
//   （旧 TF 卡缓存会因 version 不匹配被丢弃、自动重新拉取，不会读到错位数据）。
constexpr size_t kXiaomiTodoMaxSubItems = 12;
constexpr size_t kXiaomiTodoSubItemMaxLen = 16;

constexpr size_t kXiaomiNoteMaxEntries = 500;  // notes + todos combined (PSRAM-backed)
constexpr size_t kXiaomiNoteCredentialMaxLen = 512;

// NVS 凭据读写
bool xiaomi_note_credentials_configured();
bool xiaomi_note_load_service_token(char *buf, size_t buf_size);
bool xiaomi_note_load_ssecurity(char *buf, size_t buf_size);
bool xiaomi_note_load_cuser_id(char *buf, size_t buf_size);
bool xiaomi_note_save_service_token(const char *value);
bool xiaomi_note_save_ssecurity(const char *value);
bool xiaomi_note_save_cuser_id(const char *value);
bool xiaomi_note_load_pass_token(char *buf, size_t buf_size);
bool xiaomi_note_save_pass_token(const char *value);
bool xiaomi_note_load_user_id(char *buf, size_t buf_size);
bool xiaomi_note_save_user_id(const char *value);

// NVS syncTag 读写（增量同步游标）
bool xiaomi_note_load_sync_tag(char *buf, size_t buf_size);
bool xiaomi_note_save_sync_tag(const char *value);

// 内存快照 — 线程安全读写
struct XiaomiNoteSnapshot {
    const XiaomiNoteEntry *entries;
    size_t count;
    uint32_t version;
};

void xiaomi_note_snapshot_clear();
void xiaomi_note_snapshot_begin_write();
void xiaomi_note_snapshot_write_entry(size_t index, const XiaomiNoteEntry *entry);
void xiaomi_note_snapshot_set_count(size_t count);
void xiaomi_note_snapshot_end_write();
XiaomiNoteSnapshot xiaomi_note_snapshot_read();

// 同步状态
enum class XiaomiNoteSyncStatus : uint8_t {
    kIdle = 0,
    kSyncing = 1,
    kSuccess = 2,
    kFailed = 3,
    kNoCredentials = 4,
};

XiaomiNoteSyncStatus xiaomi_note_sync_status_load();
void xiaomi_note_sync_status_store(XiaomiNoteSyncStatus status);

// 异步笔记内容拉取（UI 请求 → 网络任务执行）
// 请求拉取单篇笔记完整内容
void xiaomi_note_request_content(const char *note_id);
// 检查是否有待处理的内容请求
bool xiaomi_note_has_pending_content_request();
// 获取已拉取的内容（返回 nullptr 表示尚未就绪）
const char *xiaomi_note_get_fetched_content();
// 检查内容是否正在拉取中
bool xiaomi_note_content_loading();
// 清除已拉取的内容（释放内存）
void xiaomi_note_clear_fetched_content();

// ── 待办写回（阶段C）──────────────────────────────────────────────
//
// 设计：UI 只【入队】一条 (id, finish) 意图，常驻写任务串行消费。
//   - 串行是必须的：并发 TLS 会被服务端拒绝（实测 read r=-1, no data），
//     且 eTag 是乐观锁，并发写会在同一条目上交错分叉。
//   - item_index == kTodoWriteWhole 表示改整条 isFinish（一级界面）；
//     否则表示改清单第 item_index 个子项的 isFinish（二级界面）。
constexpr size_t kTodoWriteWhole = static_cast<size_t>(-1);

// ★ 开机预热：提前把常驻 writer 任务创建好。
//
// 为什么必须预热（2026-09-16 实测）：writer 任务栈要 12288 字节【连续】
// 内部 RAM。运行期内部 SRAM 碎片化后最大块只剩 11776（比需求少 512），
// 于是首次勾选时 xTaskCreate 必失败 → 写请求排队 → 所有写回都不生效。
// 开机时 internal largest 通常 ≥16384，此时创建一次即可永久避开该问题。
// 栈必须内部 RAM：链路会读 NVS，PSRAM 栈碰 flash 会触发
// esp_task_stack_is_sane_cache_disabled() 断言崩溃，故不能降级到 PSRAM。
void xiaomi_note_todo_writer_prestart();

void xiaomi_note_request_todo_write(const char *id, size_t item_index,
                                    bool finish);

enum class XiaomiTodoWriteResult : uint8_t {
    kIdle = 0,      // 无进行中的写回
    kPending = 1,   // 已入队，等待执行
    kWriting = 2,   // 正在写
    kSuccess = 3,   // 全部成功
    kFailed = 4,    // 有失败
    // 失败【只因】eTag 冲突 —— 已触发重新同步，等新 eTag 回来重发即可。
    //
    // ★ 为什么要与 kFailed 区分（实测 2026-09-16）：
    //   eTag 是 entity 级的、用一次即分叉，而一个清单的所有子项共用它。
    //   连勾多条时前面几次必然撞冲突，这是【正常时序】而非"服务端拒绝"。
    //   若把它算作失败并计入重发上限，用户的意图会在几轮后被静默丢弃
    //   —— 表现为"勾了很多条，只有一条真正写上去"。
    kFailedEtagRefresh = 5,
};

XiaomiTodoWriteResult xiaomi_note_todo_write_result();
// 最近一次失败条目的 id（诊断用），无则空串。
const char *xiaomi_note_todo_write_failed_id();
// 复位写回状态为 kIdle（UI 读走结果后调用）。
void xiaomi_note_todo_write_result_clear();
// 待写队长（诊断用）。
size_t xiaomi_note_todo_write_queue_depth();
// 写任务是否仍在运行（含处理中 + 未决 eTag 作废）。
bool xiaomi_note_todo_writer_running();

