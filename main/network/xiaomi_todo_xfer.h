// 待办写回旁路表 —— 保存"写回云端"所必需、而快照丢弃的信息。
//
// 为什么需要它：
//   XiaomiNoteEntry.snippet[128] 是【单向有损编码】—— 子项文本被截断到 16 字节，
//   且完全没有 eTag / customSortId / listType。而云端 POST records/{id}/update
//   要求发送【完整 entity】+ 顶层 eTag，服务端做非空校验。
//   用快照反向重建必然发出残缺 entity → 服务端拒绝或【写坏用户真实待办】。
//
// 为什么不落 TF 卡：
//   重启后同步任务会重新拉取，持久化反而引入"陈旧 eTag 写坏云端"的风险
//   （实测 eTag 每次 update 后都会分叉，详见下）。
//
// ★ 实测确认的 eTag 语义（2026-09-15 受控写测）：
//   - update 前 eTag == 14188479958810912（恰等于雪花 id）
//   - update 后 eTag == 14194574320275488  —— 【用一次即作废】
//   所以：写回必须用"刚读到"的 eTag；写成功后必须把本地 eTag 标记失效，
//   否则下一次勾选会用过期 eTag → code=0 但云端无效果。
#pragma once

#include <cstddef>
#include <cstdint>

// 旁路表容量。实测待办 9 条，留 7 倍余量；全部走 PSRAM。
constexpr size_t kXiaomiTodoXferMaxSlots = 64;

// 把一条待办的"写回素材"登记进旁路表（按 id 索引）。
//
// entity_json  服务端返回的 contentJson.entity 原文（完整 27~28 字段）
// content_json 清单的 content 原文（JSON 字符串）；单条待办传 nullptr
//
// 返回 false 表示分配失败或已达容量上限 —— 此时该待办退化为"只读不写"，
// 不影响列表展示（同步核心不应因写侧能力不足而失败）。
bool xiaomi_todo_xfer_store(const char *id, const char *etag,
                            const char *entity_json, const char *content_json);

// 每轮同步开始前清空 —— 避免陈旧 eTag 残留（见文件头说明）。
void xiaomi_todo_xfer_reset();

// 查询该待办是否有【旁路表条目】（不论 eTag 当前是否有效）。
//
// ★ 为什么必须与 can_write() 区分开（实测教训）：
//   "条目在、eTag 暂时失效" 与 "压根没有条目" 是两回事，处理策略相反：
//     - 前者是【暂时】的（刚写回成功导致 eTag 分叉，或本轮同步尚未跑完），
//       正确做法是【记下意图、等同步补回素材后自动发出】（见
//       xiaomi_todo_xfer_invalidate_etag 与 UI 侧的 pending 表）。
//     - 后者是【永久】的（超出 64 条容量、内存分配失败、非待办类型），
//       等多久都发不出去，必须明确拒绝，不能让意图永远挂在队列里。
//   若把两者都当成"不可写"直接拒绝，用户就会看到"勾了没反应、动作凭空消失"。
bool xiaomi_todo_xfer_has_slot(const char *id);

// 查询该待办是否具备写回能力（素材在表内且 eTag 未失效）。
bool xiaomi_todo_xfer_can_write(const char *id);

// 组装发送用的 entity（★ 必须走【白名单重建】，不能透传原文）。
//
// 为什么不能透传服务端返回的 entity 原文：
//   实测 2026-09-15 逐字节比对 Python（成功）与设备（恒 code=-1
//   "服务维护中,请等待"）的 POST body —— 设备 body 长度约为 Python 的 2 倍。
//   服务端返回的 entity 含 contentSHA1（内容哈希）/ syncEtag（同步游标）/
//   id / is_finish 等【只读或非标准】字段；update 的入参是白名单校验，
//   多发这些字段会被判为非法请求，而错误信息只有含糊的"服务维护中"。
//
//   参考 noteapi_pc.py:512 build_record —— 它只发固定 24 字段，且
//   customSortId / remindTime / listType 等【用户设置是从入参 entity 读的】，
//   所以白名单重建【不会丢失闹钟/重复/排序】—— 这正是我最初担心的点，
//   实测证明担心是多余的，真正该丢的是那几个只读字段。
//
// 成功返回写入 out 的长度；素材缺失返回 0。
size_t xiaomi_todo_xfer_build_entity(const char *id, bool finish,
                                     char *out, size_t out_size,
                                     bool keep_source_is_finish = false);

// 清单待办：把 content 原文里第 index 个子项的 isFinish 改成 finish，
// 其余子项与字段原样保留（文本手术）。
// 成功返回写入 out 的长度；非清单 / 越界 / 找不到字段返回 0。
size_t xiaomi_todo_xfer_build_content(const char *id, size_t index, bool finish,
                                      char *out, size_t out_size);

// 清单待办：把【调用方给定的 content 原文】里第 index 个子项的 isFinish
// 改成 finish，其余原样保留。
//
// 与 build_content 的区别在于素材来源：build_content 从旁路表取（因此每次
// 写回都会把上一份结果"固化"进旁路表），本函数从 src_content 取，不改旁路表。
//
// ★ 为什么必须提供这个入口（实测 2026-09-16，"取消 4 个云端只到 1 个"的根因）：
//   写任务是串行队列，UI 侧连勾几下会有多条意图排队。若每条都从"上一次已写的
//   结果"派生 content，后一条就会基于【前一条尚未落地的中间态】计算，
//   服务端按队列顺序收到后互相覆盖，最终只有最后一条意图生效。
//   正确做法是让每条意图都从【同一个原始 content】独立派生，互不影响。
// 成功返回写入 out 的长度；非清单 / 越界 / 找不到字段返回 0。
size_t xiaomi_todo_xfer_content_apply(const char *src_content,
                                      size_t src_len, size_t index,
                                      bool finish, char *out, size_t out_size);

// 清单待办【批量】写回：把 src_content 里 indices[k] 号子项的 isFinish
// 一次性改成 finishes[k]，其余原样保留。
//
// ★ 为什么必须有批量入口（实测 2026-09-16）：
//   服务端把整个清单当作【一个 entity】，eTag 是 entity 级的且用一次即分叉。
//   所以"同一清单勾 N 个子项"若发 N 次 POST，第 1 次成功就作废了 eTag，
//   第 2..N 次必然 conflictType="eTag" 被拒 —— 用户看到"勾了 4 个只上去 1 个"。
//   正解是把该清单这一批的所有子项变更合并进【一次】POST。
// count == 0 时按"无改动"处理，返回 0。
size_t xiaomi_todo_xfer_content_apply_multi(const char *src_content,
                                            size_t src_len,
                                            const size_t *indices,
                                            const bool *finishes, size_t count,
                                            char *out, size_t out_size);

// 取该待办当前的 content 原文副本（PSRAM 分配，调用方负责 heap_caps_free）。
// 用于在【入队时刻】固定写回素材，使多条排队意图各自独立派生。
// 素材缺失返回 nullptr，*out_len 不写出。
char *xiaomi_todo_xfer_content_snapshot(const char *id, size_t *out_len);

// 取该待办当前 eTag（写回 POST 的必填参数）。素材缺失返回 nullptr。
const char *xiaomi_todo_xfer_etag(const char *id);

// 写回成功后调用：作废该条目的本地 eTag，强制下次同步刷新。
// （实测 eTag 用一次即分叉，继续用旧值会静默不生效。）
void xiaomi_todo_xfer_invalidate_etag(const char *id);

// POST 成功后更新旁路表的 content 缓存 —— 否则同一清单的第二次写回用旧 content。
void xiaomi_todo_xfer_update_content(const char *id, const char *new_content);

// POST 成功后同步更新 entity_json 里的 content 字段 —— 否则 build_entity
// 从 entity_json 读到的还是原始 content，连勾多条时第二条以后的写回 isFinish 算错。
void xiaomi_todo_xfer_update_entity_content(const char *id,
                                            const char *new_content);

// 诊断用：当前表内条目数。
size_t xiaomi_todo_xfer_count();
