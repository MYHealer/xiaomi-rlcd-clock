// 笔记/待办 TF 卡持久化 — 二进制缓存读写。
#pragma once

#include "xiaomi_note_state.h"

#include <cstddef>

// 从 TF 卡加载缓存。成功返回 true。
// entries_buf 至少能容纳 max_entries 个 XiaomiNoteEntry。
// sync_tag_buf 至少 32 字节。
bool note_cache_load(XiaomiNoteEntry *entries_buf, size_t *out_count,
                     char *sync_tag_buf, size_t max_entries);

// 保存到 TF 卡。sync_tag 可为 nullptr（用 "0"）。
bool note_cache_save(const XiaomiNoteEntry *entries, size_t count,
                     const char *sync_tag);

// 仅读取缓存的 syncTag（不加载全部数据）。
// 缓存不存在或损坏时返回 false，sync_tag_buf 不修改。
bool note_cache_get_sync_tag(char *sync_tag_buf, size_t buf_size);
