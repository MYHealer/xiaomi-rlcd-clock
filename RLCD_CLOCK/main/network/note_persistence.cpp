// 笔记/待办 TF 卡持久化实现 — 二进制缓存读写。
#include "note_persistence.h"
#include "tf_cardInit.h"

#include "app_metadata.h"

#include <esp_crc.h>
#include <esp_log.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

namespace {

constexpr const char *kCachePath = "/sdcard/weather_clock/notes.dat";
constexpr uint32_t kMagic = 0x4E4F5458;  // "XNOT" little-endian
// ★ kVersion 2 (2026-09-15): XiaomiNoteEntry.snippet 128 → 256，
//   条目尺寸 232 → 360。旧缓存因 version 不匹配被丢弃并自动重新拉取。
constexpr uint32_t kVersion = 2;

struct __attribute__((packed)) CacheHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t count;
    char sync_tag[32];
    uint32_t crc32;
};

static_assert(sizeof(CacheHeader) == 48, "CacheHeader must be 48 bytes");

uint32_t compute_crc32(const void *data, size_t len)
{
    return esp_crc32_le(UINT32_MAX, static_cast<const uint8_t *>(data),
                        static_cast<uint32_t>(len));
}

bool read_header_and_validate(FILE *f, CacheHeader *hdr)
{
    if (fread(hdr, sizeof(CacheHeader), 1, f) != 1) {
        return false;
    }
    if (hdr->magic != kMagic || hdr->version != kVersion) {
        return false;
    }
    if (hdr->count > kXiaomiNoteMaxEntries) {
        return false;
    }
    // CRC covers magic + version + count + sync_tag (44 bytes)
    uint32_t expected_crc = compute_crc32(hdr, offsetof(CacheHeader, crc32));
    if (hdr->crc32 != expected_crc) {
        ESP_LOGW(TAG, "note cache header CRC mismatch: got %08" PRIx32
                      " expected %08" PRIx32, hdr->crc32, expected_crc);
        return false;
    }
    // Null-terminate sync_tag
    hdr->sync_tag[sizeof(hdr->sync_tag) - 1] = '\0';
    return true;
}

} // namespace

bool note_cache_load(XiaomiNoteEntry *entries_buf, size_t *out_count,
                     char *sync_tag_buf, size_t max_entries)
{
    if (!tf_card_init()) {
        return false;
    }

    FILE *f = fopen(kCachePath, "rb");
    if (!f) {
        ESP_LOGI(TAG, "note cache not found: %s", kCachePath);
        return false;
    }

    CacheHeader hdr;
    if (!read_header_and_validate(f, &hdr)) {
        ESP_LOGW(TAG, "note cache header invalid, ignoring");
        fclose(f);
        return false;
    }

    size_t count = hdr.count;
    if (count > max_entries) {
        count = max_entries;
    }

    if (count > 0) {
        size_t read = fread(entries_buf, sizeof(XiaomiNoteEntry), count, f);
        if (read != count) {
            ESP_LOGW(TAG, "note cache truncated: expected %d entries, got %d",
                     (int)count, (int)read);
            fclose(f);
            return false;
        }
    }
    fclose(f);

    *out_count = count;
    if (sync_tag_buf) {
        strncpy(sync_tag_buf, hdr.sync_tag, 31);
        sync_tag_buf[31] = '\0';
    }

    ESP_LOGI(TAG, "note cache loaded: %d entries, syncTag=%s",
             (int)count, hdr.sync_tag);
    return true;
}

bool note_cache_save(const XiaomiNoteEntry *entries, size_t count,
                     const char *sync_tag)
{
    if (!tf_card_init()) {
        ESP_LOGW(TAG, "note cache save failed: SD card not mounted");
        return false;
    }

    if (count > kXiaomiNoteMaxEntries) {
        count = kXiaomiNoteMaxEntries;
    }

    mkdir("/sdcard/weather_clock", 0777);  // Ensure subfolder exists.

    FILE *f = fopen(kCachePath, "wb");
    if (!f) {
        ESP_LOGW(TAG, "note cache open for write failed: %s", kCachePath);
        return false;
    }

    CacheHeader hdr = {};
    hdr.magic = kMagic;
    hdr.version = kVersion;
    hdr.count = static_cast<uint32_t>(count);
    if (sync_tag) {
        strncpy(hdr.sync_tag, sync_tag, sizeof(hdr.sync_tag) - 1);
    } else {
        strncpy(hdr.sync_tag, "0", sizeof(hdr.sync_tag) - 1);
    }
    hdr.sync_tag[sizeof(hdr.sync_tag) - 1] = '\0';
    hdr.crc32 = compute_crc32(&hdr, offsetof(CacheHeader, crc32));

    bool ok = true;
    if (fwrite(&hdr, sizeof(hdr), 1, f) != 1) {
        ok = false;
    }
    if (ok && count > 0 && entries) {
        if (fwrite(entries, sizeof(XiaomiNoteEntry), count, f) != count) {
            ok = false;
        }
    }
    fclose(f);

    if (ok) {
        ESP_LOGI(TAG, "note cache saved: %d entries, syncTag=%s",
                 (int)count, hdr.sync_tag);
    } else {
        ESP_LOGW(TAG, "note cache write failed");
    }
    return ok;
}

bool note_cache_get_sync_tag(char *sync_tag_buf, size_t buf_size)
{
    if (!tf_card_mounted()) {
        return false;
    }

    FILE *f = fopen(kCachePath, "rb");
    if (!f) {
        return false;
    }

    CacheHeader hdr;
    bool valid = read_header_and_validate(f, &hdr);
    fclose(f);

    if (!valid || buf_size < 32) {
        return false;
    }

    strncpy(sync_tag_buf, hdr.sync_tag, buf_size - 1);
    sync_tag_buf[buf_size - 1] = '\0';
    return true;
}
