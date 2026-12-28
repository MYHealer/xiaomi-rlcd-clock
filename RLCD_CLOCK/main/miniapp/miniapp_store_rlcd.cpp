// 小应用最近源码持久化：写入 TF 卡 /sdcard/weather_clock/miniapp.dat，重启后可恢复。
#include "miniapp_store.h"
#include "miniapp.h"

#include "network/tf_cardInit.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <mbedtls/md5.h>

#include <cstdio>
#include <cstring>
#include <sys/stat.h>

namespace {

constexpr const char *kTag = "miniapp";
constexpr const char *kStorePath = "/sdcard/weather_clock/miniapp.dat";
constexpr uint32_t kMagic = 0x4d415032;  // "MAP2"
constexpr uint32_t kFormat = 1;
constexpr size_t kMaximumSource = 262144;

struct __attribute__((packed)) StoreHeader {
    uint32_t magic;
    uint32_t format;
    uint32_t size;
    miniapp_package_t package;
    char padding[3];  // 保证与写入端布局一致，无需跨版本兼容
};

bool md5_hex(const char *source, size_t size, char out[33])
{
    unsigned char digest[16] = {};
    mbedtls_md5(reinterpret_cast<const unsigned char *>(source), size, digest);
    for (size_t i = 0; i < sizeof(digest); ++i) {
        std::snprintf(out + i * 2, 3, "%02x", digest[i]);
    }
    out[32] = '\0';
    return true;
}

bool header_valid(const StoreHeader &header)
{
    const auto &pkg = header.package;
    return header.magic == kMagic && header.format == kFormat &&
           header.size > 0 && header.size <= kMaximumSource &&
           pkg.size == header.size &&
           pkg.id[0] != '\0' && std::memchr(pkg.id, 0, sizeof(pkg.id)) != nullptr &&
           pkg.version[0] != '\0' && std::memchr(pkg.version, 0, sizeof(pkg.version)) != nullptr &&
           std::memchr(pkg.name, 0, sizeof(pkg.name)) != nullptr &&
           pkg.hash[32] == '\0' && std::strspn(pkg.hash, "0123456789abcdef") == 32;
}

} // namespace

extern "C" bool miniapp_store_supported(void)
{
    return tf_card_mounted();
}

extern "C" bool miniapp_store_has_app(void)
{
    if (!tf_card_mounted() && !tf_card_init()) {
        return false;
    }
    FILE *file = std::fopen(kStorePath, "rb");
    if (!file) {
        return false;
    }
    StoreHeader header = {};
    const bool ok = std::fread(&header, sizeof(header), 1, file) == 1 && header_valid(header);
    std::fclose(file);
    return ok;
}

extern "C" const char *miniapp_store_save(const miniapp_package_t *package, const char *source)
{
    if (!package || !source || package->size == 0 || package->size > kMaximumSource) {
        return "invalid miniapp package";
    }
    if (!tf_card_mounted() && !tf_card_init()) {
        ESP_LOGW(kTag, "TF 卡未挂载，小应用仅在本次运行有效");
        return nullptr;
    }
    char expected[33] = {};
    md5_hex(source, package->size, expected);
    if (std::strcmp(expected, package->hash) != 0) {
        return "source hash mismatch";
    }
    mkdir("/sdcard/weather_clock", 0777);
    const char *temp_path = "/sdcard/weather_clock/miniapp.tmp";
    FILE *file = std::fopen(temp_path, "wb");
    if (!file) {
        return "miniapp store open failed";
    }
    StoreHeader header = {};
    header.magic = kMagic;
    header.format = kFormat;
    header.size = package->size;
    header.package = *package;
    bool ok = std::fwrite(&header, sizeof(header), 1, file) == 1 &&
              std::fwrite(source, 1, package->size, file) == package->size;
    if (std::fclose(file) != 0) {
        ok = false;
    }
    if (!ok) {
        std::remove(temp_path);
        return "miniapp store write failed";
    }
    std::remove(kStorePath);
    if (std::rename(temp_path, kStorePath) != 0) {
        std::remove(temp_path);
        return "miniapp store rename failed";
    }
    ESP_LOGI(kTag, "miniapp source saved: id=%s size=%u", package->id,
             static_cast<unsigned>(package->size));
    return nullptr;
}

extern "C" const char *miniapp_store_load(miniapp_package_t *package, char **source)
{
    if (!package || !source) {
        return "invalid argument";
    }
    *source = nullptr;
    if (!tf_card_mounted() && !tf_card_init()) {
        return "TF 卡未挂载";
    }
    FILE *file = std::fopen(kStorePath, "rb");
    if (!file) {
        return "no saved miniapp";
    }
    StoreHeader header = {};
    if (std::fread(&header, sizeof(header), 1, file) != 1 || !header_valid(header)) {
        std::fclose(file);
        return "miniapp store header invalid";
    }
    char *buffer = static_cast<char *>(
        heap_caps_malloc(header.size + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buffer) {
        std::fclose(file);
        return "not enough memory for miniapp source";
    }
    const size_t read = std::fread(buffer, 1, header.size, file);
    std::fclose(file);
    if (read != header.size) {
        heap_caps_free(buffer);
        return "miniapp source truncated";
    }
    buffer[header.size] = '\0';
    char actual[33] = {};
    md5_hex(buffer, header.size, actual);
    if (std::strcmp(actual, header.package.hash) != 0) {
        heap_caps_free(buffer);
        return "miniapp source hash mismatch";
    }
    *package = header.package;
    *source = buffer;
    return nullptr;
}

extern "C" bool miniapp_store_clear(void)
{
    if (!tf_card_mounted()) {
        return true;
    }
    std::remove(kStorePath);
    return true;
}
