// TF 卡初始化 — SDMMC 1-bit + FAT 挂载。
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// 初始化 SDMMC 1-bit 并挂载 FAT 文件系统到 /sdcard。
// 重复调用安全：已挂载时直接返回 true。
// 返回 true 表示挂载成功（或已挂载）。
bool tf_card_init(void);

// SD 卡是否已挂载。
bool tf_card_mounted(void);

#ifdef __cplusplus
}
#endif
