// TF 卡初始化实现 — SDMMC 1-bit + FAT 挂载。
#include "tf_cardInit.h"

#include "app_metadata.h"

#include <esp_log.h>
#include <esp_vfs_fat.h>
#include <sdmmc_cmd.h>
#include <driver/sdmmc_host.h>

static constexpr const char *kMountPoint = "/sdcard";
static constexpr gpio_num_t kSdmmcClk = GPIO_NUM_38;
static constexpr gpio_num_t kSdmmcCmd = GPIO_NUM_21;
static constexpr gpio_num_t kSdmmcD0  = GPIO_NUM_39;

static sdmmc_card_t *s_card = nullptr;
static bool s_mounted = false;

bool tf_card_init(void)
{
    if (s_mounted) {
        return true;
    }

    ESP_LOGI(TAG, "mounting SD card (SDMMC 1-bit, CLK=%d CMD=%d D0=%d)",
             kSdmmcClk, kSdmmcCmd, kSdmmcD0);

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {};
    mount_config.format_if_mount_failed = false;
    mount_config.max_files = 5;
    mount_config.allocation_unit_size = 16 * 1024;

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_config.width = 1;
    slot_config.clk = kSdmmcClk;
    slot_config.cmd = kSdmmcCmd;
    slot_config.d0  = kSdmmcD0;
    slot_config.d1  = (gpio_num_t)-1;
    slot_config.d2  = (gpio_num_t)-1;
    slot_config.d3  = (gpio_num_t)-1;

    esp_err_t err = esp_vfs_fat_sdmmc_mount(kMountPoint, &host, &slot_config,
                                            &mount_config, &s_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SD card mount failed: %s", esp_err_to_name(err));
        s_card = nullptr;
        return false;
    }

    s_mounted = true;
    sdmmc_card_print_info(stdout, s_card);
    ESP_LOGI(TAG, "SD card mounted at %s", kMountPoint);
    return true;
}

bool tf_card_mounted(void)
{
    return s_mounted;
}
