// 定义工作页 NVS 版本迁移使用的纯计算规则。
#pragma once

#include "work_page_ids.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace network_page_storage {
inline constexpr size_t kLegacyV8WorkPageCount = kWorkPageXiaomiNotes + 1;
inline constexpr size_t kLegacyV7WorkPageCount = kWorkPageMiPlayPlayer + 1;
inline constexpr size_t kLegacyV4WorkPageCount = kWorkPageHistory + 1;
inline constexpr uint8_t kLegacyV4KnownPageMask =
    static_cast<uint8_t>((1U << kLegacyV4WorkPageCount) - 1U);
inline constexpr WorkPageMask kCurrentKnownPageMask =
    static_cast<WorkPageMask>(((1U << kWorkPageCount) - 1U) & ~(1U << kWorkPageMiPlayPlayer));

constexpr WorkPageMask migrate_v4_page_mask(WorkPageMask legacy_mask)
{
    return legacy_mask | (1U << kWorkPageXiaozhiAI);
}

inline bool migrate_v4_page_order(const uint8_t *legacy_order,
                                  size_t legacy_order_size,
                                  uint8_t *current_order,
                                  size_t current_order_size)
{
    if (!legacy_order || legacy_order_size != kLegacyV4WorkPageCount ||
        !current_order || current_order_size != kWorkPageCount) {
        return false;
    }
    memcpy(current_order, legacy_order, legacy_order_size);
    current_order[kWorkPageXiaozhiAI] = kWorkPageXiaozhiAI;
    current_order[kWorkPageAggregateClock] = kWorkPageAggregateClock;
    return true;
}

static_assert(kWorkPageXiaozhiAI == static_cast<int>(kLegacyV4WorkPageCount),
              "v5 migration expects Xiaozhi AI after every v4 page");
inline bool migrate_v7_page_order(const uint8_t *legacy_order,
                                  size_t legacy_order_size,
                                  uint8_t *current_order,
                                  size_t current_order_size)
{
    if (!legacy_order || legacy_order_size != kLegacyV7WorkPageCount ||
        !current_order || current_order_size != kWorkPageCount) {
        return false;
    }
    memcpy(current_order, legacy_order, legacy_order_size);
    current_order[kWorkPageXiaomiNotes] = kWorkPageXiaomiNotes;
    return true;
}

static_assert(kWorkPageXiaomiNotes == static_cast<int>(kLegacyV7WorkPageCount),
              "v8 migration expects XiaomiNotes after every v7 page");
static_assert(kWorkPageMiPlayPlayer == kWorkPageAggregateClock + 1,
              "v7 migration expects MiPlayPlayer after AggregateClock");
inline bool migrate_v8_page_order(const uint8_t *legacy_order,
                                  size_t legacy_order_size,
                                  uint8_t *current_order,
                                  size_t current_order_size)
{
    if (!legacy_order || legacy_order_size != kLegacyV8WorkPageCount ||
        !current_order || current_order_size != kWorkPageCount) {
        return false;
    }
    memcpy(current_order, legacy_order, legacy_order_size);
    current_order[kWorkPageTodo] = kWorkPageTodo;
    return true;
}

static_assert(kWorkPageTodo == static_cast<int>(kLegacyV8WorkPageCount),
              "v9 migration expects Todo after every v8 page");
static_assert((kLegacyV4KnownPageMask & (1U << kWorkPageXiaozhiAI)) == 0,
              "v4 mask must not contain the Xiaozhi AI page");
} // namespace network_page_storage
