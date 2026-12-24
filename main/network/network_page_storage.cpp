// 负责工作页开关、顺序和上一版页面数据的 NVS 读写。
#include "network_page_storage.h"

#include "network_page_storage_policy.h"
#include "ui_work_page_catalog.h"

#include <string.h>

namespace network_page_storage {
namespace {
bool saved_page_order_matches(nvs_handle_t nvs,
                              const uint8_t *page_order,
                              size_t page_order_size)
{
    uint8_t saved_order[kWorkPageCount] = {};
    size_t stored_len = sizeof(saved_order);
    if (page_order &&
        page_order_size == sizeof(saved_order) &&
        nvs_get_blob(nvs, kPageOrderV9Key, saved_order, &stored_len) == ESP_OK &&
        stored_len == sizeof(saved_order) &&
        memcmp(saved_order, page_order, page_order_size) == 0) {
        return true;
    }
    // Fallback: check V8 (10-page order, size mismatch means not equal)
    uint8_t v8_order[kLegacyV8WorkPageCount] = {};
    stored_len = kLegacyV8WorkPageCount;
    if (page_order &&
        nvs_get_blob(nvs, kPageOrderV8Key, v8_order, &stored_len) == ESP_OK &&
        stored_len == kLegacyV8WorkPageCount &&
        memcmp(v8_order, page_order, kLegacyV8WorkPageCount) == 0 &&
        page_order[kWorkPageTodo] == kWorkPageTodo) {
        return true;
    }
    // Fallback: check V7 (9-page order, size mismatch means not equal)
    uint8_t v7_order[kLegacyV7WorkPageCount] = {};
    stored_len = kLegacyV7WorkPageCount;
    if (page_order &&
        nvs_get_blob(nvs, kPageOrderV7Key, v7_order, &stored_len) == ESP_OK &&
        stored_len == kLegacyV7WorkPageCount &&
        memcmp(v7_order, page_order, kLegacyV7WorkPageCount) == 0 &&
        page_order[kWorkPageXiaomiNotes] == kWorkPageXiaomiNotes) {
        return true;
    }
    // Fallback: check V6 (8-page order, size mismatch means not equal)
    stored_len = 8;
    uint8_t v6_order[8] = {};
    return page_order &&
           nvs_get_blob(nvs, kPageOrderV6Key, v6_order, &stored_len) == ESP_OK &&
           stored_len == 8 &&
           memcmp(v6_order, page_order, 8) == 0 &&
           page_order[8] == kWorkPageMiPlayPlayer;
}
} // namespace

WorkPageMask read_saved_page_mask(nvs_handle_t nvs)
{
    WorkPageMask page_mask = kCurrentKnownPageMask;
    // MiPlayPlayer 不持久化到 NVS——投屏连接时 force-enable，断开时 disable。
    constexpr WorkPageMask kStripMiPlay = static_cast<WorkPageMask>(~(1U << kWorkPageMiPlayPlayer));
    // V9: u16 mask (supports 11+ pages)
    uint16_t mask16 = 0;
    if (nvs_get_u16(nvs, kPageMaskV9Key, &mask16) == ESP_OK) {
        return normalize_work_page_enabled_mask(
            static_cast<WorkPageMask>(mask16) & kStripMiPlay);
    }
    // V8: u16 mask (10 pages), auto-enable Todo
    if (nvs_get_u16(nvs, kPageMaskV8Key, &mask16) == ESP_OK) {
        return normalize_work_page_enabled_mask(
            static_cast<WorkPageMask>(mask16) | (1U << kWorkPageTodo));
    }
    // V7: u16 mask (9 pages), auto-enable XiaomiNotes + Todo
    if (nvs_get_u16(nvs, kPageMaskV7Key, &mask16) == ESP_OK) {
        return normalize_work_page_enabled_mask(
            static_cast<WorkPageMask>(mask16) | (1U << kWorkPageXiaomiNotes) |
            (1U << kWorkPageTodo));
    }
    // V6: u8 mask (8 pages max), MiPlayPlayer 不自动启用（投屏连接时 force-enable）
    uint8_t mask8 = 0;
    if (nvs_get_u8(nvs, kPageMaskV6Key, &mask8) == ESP_OK) {
        return normalize_work_page_enabled_mask(
            static_cast<WorkPageMask>(mask8));
    }
    if (nvs_get_u8(nvs, kPageMaskV5Key, &mask8) == ESP_OK) {
        return normalize_work_page_enabled_mask(
            static_cast<WorkPageMask>(mask8) | (1U << kWorkPageAggregateClock));
    }
    if (nvs_get_u8(nvs, kPageMaskV4Key, &mask8) == ESP_OK) {
        return normalize_work_page_enabled_mask(
            migrate_v4_page_mask(mask8) | (1U << kWorkPageAggregateClock));
    }
    return page_mask;
}

bool read_saved_page_order(nvs_handle_t nvs, uint8_t *page_order, size_t page_order_size)
{
    if (!page_order || page_order_size != kWorkPageCount) {
        return false;
    }
    // V9: 11-page order
    size_t stored_len = page_order_size;
    if (nvs_get_blob(nvs, kPageOrderV9Key, page_order, &stored_len) == ESP_OK &&
        stored_len == page_order_size) {
        return true;
    }
    // V8: 10-page order, append Todo at end
    uint8_t v8_order[kLegacyV8WorkPageCount] = {};
    stored_len = kLegacyV8WorkPageCount;
    if (nvs_get_blob(nvs, kPageOrderV8Key, v8_order, &stored_len) == ESP_OK &&
        stored_len == kLegacyV8WorkPageCount) {
        return migrate_v8_page_order(v8_order, kLegacyV8WorkPageCount,
                                     page_order, page_order_size);
    }
    // V7: 9-page order, append XiaomiNotes at end
    uint8_t v7_order[kLegacyV7WorkPageCount] = {};
    stored_len = kLegacyV7WorkPageCount;
    if (nvs_get_blob(nvs, kPageOrderV7Key, v7_order, &stored_len) == ESP_OK &&
        stored_len == kLegacyV7WorkPageCount) {
        return migrate_v7_page_order(v7_order, kLegacyV7WorkPageCount,
                                     page_order, page_order_size);
    }
    // V6: 8-page order, append MiPlayPlayer at end
    uint8_t v6_order[8] = {};
    stored_len = 8;
    if (nvs_get_blob(nvs, kPageOrderV6Key, v6_order, &stored_len) == ESP_OK &&
        stored_len == 8) {
        memcpy(page_order, v6_order, 8);
        page_order[8] = kWorkPageMiPlayPlayer;
        return true;
    }
    // V5: AggregateClock as last page
    stored_len = kWorkPageAggregateClock;
    if (nvs_get_blob(nvs, kPageOrderV5Key, page_order, &stored_len) == ESP_OK &&
        stored_len == kWorkPageAggregateClock) {
        page_order[kWorkPageAggregateClock] = kWorkPageAggregateClock;
        page_order[kWorkPageMiPlayPlayer] = kWorkPageMiPlayPlayer;
        return true;
    }
    uint8_t legacy_order[kLegacyV4WorkPageCount] = {};
    stored_len = sizeof(legacy_order);
    if (nvs_get_blob(nvs, kPageOrderV4Key, legacy_order, &stored_len) == ESP_OK &&
        stored_len == sizeof(legacy_order)) {
        return migrate_v4_page_order(legacy_order, sizeof(legacy_order),
                                     page_order, page_order_size);
    }
    return false;
}

esp_err_t write_work_page_order_nvs(nvs_handle_t nvs,
                                    esp_err_t err,
                                    const uint8_t *page_order,
                                    size_t page_order_size,
                                    bool *changed)
{
    if (changed) {
        *changed = false;
    }
    if (err != ESP_OK) {
        return err;
    }
    if (saved_page_order_matches(nvs, page_order, page_order_size)) {
        return ESP_OK;
    }
    esp_err_t write_err = nvs_set_blob(nvs, kPageOrderV9Key, page_order, page_order_size);
    if (write_err == ESP_OK && changed) {
        *changed = true;
    }
    return write_err;
}
} // namespace network_page_storage
