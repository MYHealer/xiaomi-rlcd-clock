// 封装 RLCD 显示屏初始化、像素写入和整屏/局部刷新接口。
#include <string.h>
#include <initializer_list>
#include <limits>
#include <freertos/FreeRTOS.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include "display_bsp.h"
#include "display_dma_mode_state.h"

#define PIXEL_OUT_OF_BOUNDS_LOG_FORMAT "Beyond the limit : (%d,%d)"
#define RLCD_TX_FAILED_LOG_FORMAT \
    "RLCD tx failed err=%s len=%d offset=%d dma_free=%u dma_largest=%u internal_free=%u internal_largest=%u"
#define RLCD_TX_RETRY_EXHAUSTED_LOG_FORMAT \
    "RLCD tx retry exhausted err=%s attempt=%d/%d conservative=%d dma_free=%u dma_largest=%u internal_free=%u internal_largest=%u"
#define RLCD_PARAM_TX_FAILED_LOG_FORMAT "RLCD %s tx failed value=0x%02x err=%s dma_free=%u dma_largest=%u"
#define RLCD_INIT_INVALID_SIZE_LOG_FORMAT "RLCD invalid display size width=%d height=%d"
#define RLCD_INIT_UNSUPPORTED_GEOMETRY_LOG_FORMAT "RLCD unsupported display geometry width=%d height=%d pixels=%d bytes=%u"
#define RLCD_INIT_STAGE_FAILED_LOG_FORMAT "RLCD %s failed: %s"
#define RLCD_RELEASE_STAGE_FAILED_LOG_FORMAT "RLCD release %s failed: %s"

static constexpr int kRlcdSpiClockHz = 5 * 1000 * 1000;
// ★ 2048 → 1024（2026-09-16 实测，修"移动光标后屏幕固定位置残影"）。
//
// 根因不是"刷新范围不够"，而是【推屏在 SPI 层失败，那块像素从未上屏】。
// 判据（UDP 后门抓取）：
//   W Display: RLCD tx failed err=ESP_ERR_NO_MEM len=15000 offset=6144
//              dma_free=7023 dma_largest=1088 internal_largest=7680
//
// 机制：帧缓冲 DispBuffer / 中转缓冲 XRangeBuffer 都在 PSRAM
//   （kDisplayBufferCaps = MALLOC_CAP_SPIRAM）。PSRAM 源不能直接喂 GDMA，
//   故 SPI 驱动【每一块】都要 aligned_alloc 一块内部 DMA 内存做中转 ——
//   与源地址是否对齐无关。WiFi/TLS 碎片化后内部 DMA 池最大连续块只剩
//   1088 字节 < 2048 → 第 3 块（offset=6144=3×2048）起必然 NO_MEM，
//   此后所有像素从未发出，屏上留下上一帧 → 表现为固定位置残影。
//
// 为什么固定在同一处：局部刷新按 x 区间顺序分块，失败点由 chunk 大小
//   决定（2048×3），与页面内容无关，故残留位置"固定不动"。
//
// 取 1024 的依据：1024 ≤ 实测 dma_largest 1088，单块必然可分配。
//   代价仅为分块数翻倍（15000 字节：8 块 → 15 块），刷屏稍慢。
//   ⚠ 若后续实测 dma_largest 长期低于 1024，说明内部 DMA 池被别的模块
//     持续占用，应去查占用者，而不是继续调小本常量（再小会导致
//     分块过碎、每块都有一次 malloc+memcpy 开销）。
//
// ★ 1024 → 512（2026-09-17）。上面那条 ⚠ 的前提【已被推翻】，理由如下：
//   (1) 占用者的确查到了，但【不是】某个模块在池里泄漏：
//       见 sdkconfig.defaults 中 CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL
//       的长注释 —— 96KB 预留池被【所有 FreeRTOS 任务栈】按 INTERNAL
//       优先级瓜分（esp_psram.c:569 池 caps 定义 + heap_idf.c:43 栈 caps），
//       切成 116 个碎片。已把池缩到 16KB，修好了 I2S（投屏有声）。
//   (2) 但屏幕【不享受池的优先级】：SPI 驱动的 priv TX buffer 走
//       spi_master.c:setup_dma_priv_buffer() 的 aligned_alloc(MALLOC_CAP_DMA)，
//       抢的是【全局】DMA 可达 DRAM，不是预留池。故缩池对屏幕无直接帮助。
//   (3) 缩池后的新实测（同一投屏页，单次运行）：
//         dma_free=1599 dma_largest=832  internal_largest=7680   ← 典型
//         dma_free= 175 dma_largest=104  internal_largest=4096   ← 内存最紧瞬间
//       512 ≤ 832 可保证典型态成功；104 那种极端瞬间 512 仍会失败。
//   (4) 真瓶颈是【内部 DRAM 连续空间】，不是预留池策略：
//       internal_largest=7680 与 dma_largest=832 差 9 倍 → 那块 7680 连续区
//       在 IRAM 侧（不可 DMA）。DMA 可达的 DRAM 被 37 处任务创建点、
//       200KB+ 栈总量（含 xiaozhi_ai 24KB / content_fetch 20KB 等）吃到极限。
//       ⚠ 这些大栈【不能】搬 PSRAM：栈要求 flash 擦写期间可访问，而 PSRAM
//         在 flash 操作时 cache 关闭不可用。xiaozhi_ai.cpp:94-96 有明文注释，
//         且 xiaomi_note_state.cpp 的 content_fetch/todo_writer 自身调 nvs_open。
//         （参见记忆 feedback/psram-stack-nvs-crash。）
//   → 待办：后续从【任务栈总量】入手（关/合并/降栈）根治内部 DRAM 紧张。
//     本常量 512 是保底修法，让屏幕在当前内存水位下能推出完整画面。
static constexpr int kRlcdTxChunkBytes = 512;
static constexpr int kRlcdOtaTxChunkBytes = 512;
// ★ DMA 对齐（2026-09-16）：SPI 驱动的 spicommon_dma_setup_priv_buffer()
//   要求 chunk 的【地址与长度】都对齐，否则它会给每一块额外 aligned_alloc
//   一块内部 DMA 内存 + memcpy。本项目局部刷新的 chunk 起点
//   DispBuffer + start_pair*rows_per_pair 常为奇数 → 会常态触发该路径，
//   在 WiFi/TLS 碎片化时直接 NO_MEM（屏幕只刷 82%）。
//
// 值取 4 的依据（esp_hw_support/dma/gdma.c:379,409）：
//   size_t int_mem_alignment = 1;
//   ...
//   #if GDMA_LL_AHB_RX_BURST_NEEDS_ALIGNMENT
//       if (en_data_burst && direction == RX)
//           int_mem_alignment = MAX(int_mem_alignment, 4);
//   即【内部 RAM 的对齐要求是 4】；RX 方向因 burst 才提到 4，TX 方向原本 1。
//   SPI 刷屏是 TX，故 4 已充分。
//
// 早先误取 16 的复盘：当时没有查证 GDMA 源码，凭"安全上界"猜了 16。
//   16 无害（是 4 的倍数）但会让对齐缓冲/分配粒度无谓变大。
//   凡是 DMA 对齐类常量都应从这里读依据，不要猜。
static constexpr size_t kRlcdDmaAlignment = 4;
static_assert(kRlcdDmaAlignment >= 4, "RLCD DMA alignment must cover 4-byte GDMA minimum");
static_assert((kRlcdDmaAlignment & (kRlcdDmaAlignment - 1)) == 0,
              "RLCD DMA alignment must be a power of two");
static_assert(kRlcdDmaAlignment >= 4, "RLCD DMA alignment must cover 4-byte GDMA minimum");
static_assert((kRlcdDmaAlignment & (kRlcdDmaAlignment - 1)) == 0,
              "RLCD DMA alignment must be a power of two");
static constexpr int kRlcdTxRetryCount = 4;
static constexpr int kRlcdOtaTxRetryCount = 8;
static constexpr int kRlcdTxRetryBaseDelayMs = 2;
static constexpr int kRlcdTxRetryStepDelayMs = 2;
static constexpr int kRlcdOtaTxRetryBaseDelayMs = 8;
static constexpr int kRlcdOtaTxRetryStepDelayMs = 4;
static constexpr int kRlcdLcdCommandBits = 8;
static constexpr int kRlcdLcdParamBits = 8;
static constexpr int kRlcdSpiMode = 0;
// ★ 传输队列深度（2026-09-16 由 10 降到 4）。
//
// 官方文档（esp-techpedia「SPI/QSPI 接口屏幕相关问题汇总 → SRAM Saving」）：
//   "临时缓冲大小约为 max_transfer_sz × 排队事务数，事务数由 trans_queue_depth 决定"
//   并建议 "非并发刷屏场景设为 2~4 即可"。
// 本项目是单点刷屏、无并发，10 深队列只是平白占用内部 SRAM
// （10 × 2048 ≈ 20KB 的潜在上限），恶化 WiFi/TLS 本就紧张的 DMA 池。
static constexpr int kRlcdSpiTransQueueDepth = 4;
static constexpr int kRlcdPixelsPerByte = 8;
static constexpr int kRlcdLandscapeBlockWidth = 4;
static constexpr int kRlcdLandscapeBlockHeight = 2;
static constexpr int kRlcdPortraitBlockWidth = 2;
static constexpr int kRlcdPortraitBlockHeight = 4;
static constexpr size_t kRlcdMaxLutAddressableBytes =
    static_cast<size_t>(std::numeric_limits<uint16_t>::max()) + 1U;
static constexpr char kDisplayLogTag[] = "Display";
static constexpr const char *kRlcdKeepPinsActiveLog = "keep RLCD pins active in light sleep";
static constexpr uint32_t kRlcdSleepOutDelayMs = 200;
static constexpr uint32_t kRlcdResetHighDelayMs = 50;
static constexpr uint32_t kRlcdResetLowDelayMs = 20;
static constexpr TickType_t kRlcdSleepOutDelay = pdMS_TO_TICKS(kRlcdSleepOutDelayMs);
static constexpr TickType_t kRlcdResetHighDelay = pdMS_TO_TICKS(kRlcdResetHighDelayMs);
static constexpr TickType_t kRlcdResetLowDelay = pdMS_TO_TICKS(kRlcdResetLowDelayMs);
static_assert(kRlcdSleepOutDelayMs > 0, "RLCD sleep-out delay must be positive");
static_assert(kRlcdResetHighDelayMs > 0, "RLCD reset high delay must be positive");
static_assert(kRlcdResetLowDelayMs > 0, "RLCD reset low delay must be positive");
static_assert(kRlcdLcdCommandBits > 0, "RLCD command bit width must be positive");
static_assert(kRlcdLcdParamBits > 0, "RLCD parameter bit width must be positive");
static_assert(kRlcdTxChunkBytes > 0 && kRlcdOtaTxChunkBytes > 0,
              "RLCD transfer chunk sizes must be positive");
static_assert(kRlcdOtaTxChunkBytes <= kRlcdTxChunkBytes,
              "RLCD conservative transfer chunks must not exceed normal chunks");
static_assert(kRlcdTxRetryCount > 0 && kRlcdOtaTxRetryCount >= kRlcdTxRetryCount,
              "RLCD conservative retries must cover normal retries");
static_assert(kRlcdTxRetryBaseDelayMs > 0 && kRlcdTxRetryStepDelayMs >= 0,
              "RLCD normal retry delays must be valid");
static_assert(kRlcdOtaTxRetryBaseDelayMs >= kRlcdTxRetryBaseDelayMs &&
                  kRlcdOtaTxRetryStepDelayMs >= kRlcdTxRetryStepDelayMs,
              "RLCD conservative retry delays must not be shorter than normal delays");
static_assert(kRlcdSpiMode >= 0, "RLCD SPI mode must not be negative");
static_assert(kRlcdSpiTransQueueDepth > 0, "RLCD SPI transaction queue depth must be positive");
static_assert(kRlcdPixelsPerByte > 0, "RLCD packed pixel count must be positive");
static_assert(kRlcdLandscapeBlockWidth * kRlcdLandscapeBlockHeight == kRlcdPixelsPerByte,
              "RLCD landscape block must contain one packed byte");
static_assert(kRlcdPortraitBlockWidth * kRlcdPortraitBlockHeight == kRlcdPixelsPerByte,
              "RLCD portrait block must contain one packed byte");
static_assert(kRlcdMaxLutAddressableBytes > 0,
              "RLCD LUT addressable byte count must be positive");
static_assert(kDisplayDmaConservativeMaxDepth > 0,
              "RLCD DMA conservative depth limit must be positive");
static_assert(kRlcdKeepPinsActiveLog[0] != '\0', "RLCD light-sleep pin log must not be empty");
static_assert(kRlcdSleepOutDelay > 0, "RLCD sleep-out tick delay must be positive");
static_assert(kRlcdResetHighDelay > 0, "RLCD reset high tick delay must be positive");
static_assert(kRlcdResetLowDelay > 0, "RLCD reset low tick delay must be positive");
static DisplayDmaModeState s_dma_mode_state;

static int RlcdTxRetryDelayMs(bool conservative, int attempt)
{
    int base_delay = conservative ? kRlcdOtaTxRetryBaseDelayMs : kRlcdTxRetryBaseDelayMs;
    int step_delay = conservative ? kRlcdOtaTxRetryStepDelayMs : kRlcdTxRetryStepDelayMs;
    return base_delay + attempt * step_delay;
}

static TickType_t RlcdTxRetryDelayTicks(bool conservative, int attempt)
{
    const TickType_t delay =
        pdMS_TO_TICKS(RlcdTxRetryDelayMs(conservative, attempt));
    return delay > 0 ? delay : 1;
}

static bool RlcdTxCanRetry(esp_err_t err)
{
    return err == ESP_ERR_NO_MEM || err == ESP_ERR_TIMEOUT;
}

template <typename Transmit>
static esp_err_t RlcdTransmitWithRetry(bool conservative, Transmit transmit)
{
    const int retry_count =
        conservative ? kRlcdOtaTxRetryCount : kRlcdTxRetryCount;
    for (int attempt = 0; attempt < retry_count; ++attempt) {
        esp_err_t err = transmit();
        if (err == ESP_OK || !RlcdTxCanRetry(err) ||
            attempt + 1 >= retry_count) {
            // 失败路径打印 DMA 池状态：SPI 驱动的 setup_dma_priv_buffer
            // 是按 chunk 分配/释放，只有恰好失败那一刻的数字才能说明
            // 是"池太小"还是"碎片化"。
            if (err != ESP_OK) {
                ESP_LOGW(kDisplayLogTag,
                         RLCD_TX_RETRY_EXHAUSTED_LOG_FORMAT,
                         esp_err_to_name(err),
                         attempt + 1,
                         retry_count,
                         conservative ? 1 : 0,
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
                         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
            }
            return err;
        }
        vTaskDelay(RlcdTxRetryDelayTicks(conservative, attempt));
    }
    return ESP_FAIL;
}

static void LogDisplayAllocationFailure(const char *name, size_t bytes)
{
    ESP_LOGE(kDisplayLogTag,
             "%s allocation failed bytes=%u psram_free=%u psram_largest=%u internal_free=%u dma_largest=%u",
             name,
             (unsigned)bytes,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));
}

static void LogDisplayStageFailure(const char *stage, esp_err_t err)
{
    ESP_LOGE(kDisplayLogTag, RLCD_INIT_STAGE_FAILED_LOG_FORMAT, stage, esp_err_to_name(err));
}

static void LogDisplayReleaseFailure(const char *stage, esp_err_t err)
{
    if (err != ESP_OK) {
        ESP_LOGW(kDisplayLogTag, RLCD_RELEASE_STAGE_FAILED_LOG_FORMAT, stage, esp_err_to_name(err));
    }
}

static bool Display_IsDmaConservativeMode()
{
    return s_dma_mode_state.conservative_mode();
}

void Display_SetOtaQuietMode(bool enabled)
{
    s_dma_mode_state.set_ota_quiet(enabled);
}

void Display_AcquireDmaConservativeMode()
{
    s_dma_mode_state.acquire_conservative_mode();
}

void Display_ReleaseDmaConservativeMode()
{
    s_dma_mode_state.release_conservative_mode();
}

DisplayPort::DisplayPort(int mosi, int scl, int dc, int cs, int rst, int width, int height, spi_host_device_t spihost) : 
mosi_(mosi), 
scl_(scl), 
dc_(dc), 
cs_(cs), 
rst_(rst), 
width_(width), 
height_(height),
spihost_(spihost)
{
    if (width_ <= 0 || height_ <= 0 ||
        width_ > std::numeric_limits<uint16_t>::max() ||
        height_ > std::numeric_limits<uint16_t>::max() ||
        width_ > std::numeric_limits<int>::max() / height_) {
        ESP_LOGE(kDisplayLogTag, RLCD_INIT_INVALID_SIZE_LOG_FORMAT, width_, height_);
        return;
    }

    esp_err_t        ret;
    spi_bus_config_t buscfg   = {};
    const int        pixel_count = width_ * height_;
    const size_t     display_len = static_cast<size_t>(pixel_count) /
                                   kRlcdPixelsPerByte;
    const bool       uses_landscape_lut = width_ == 400;
    const bool       lut_geometry_aligned =
        uses_landscape_lut
            ? width_ % kRlcdLandscapeBlockWidth == 0 &&
                  height_ % kRlcdLandscapeBlockHeight == 0
            : width_ % kRlcdPortraitBlockWidth == 0 &&
                  height_ % kRlcdPortraitBlockHeight == 0;
    if (pixel_count % kRlcdPixelsPerByte != 0 ||
        !lut_geometry_aligned ||
        display_len > kRlcdMaxLutAddressableBytes) {
        ESP_LOGE(kDisplayLogTag,
                 RLCD_INIT_UNSUPPORTED_GEOMETRY_LOG_FORMAT,
                 width_,
                 height_,
                 pixel_count,
                 static_cast<unsigned>(display_len));
        return;
    }
    buscfg.miso_io_num                   = -1;
    buscfg.mosi_io_num                   = mosi;
    buscfg.sclk_io_num                   = scl;
    buscfg.quadwp_io_num                 = -1;
    buscfg.quadhd_io_num                 = -1;
    buscfg.max_transfer_sz               = kRlcdTxChunkBytes;
    ret                                  = spi_bus_initialize(spihost_, &buscfg, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK) {
        LogDisplayStageFailure("SPI bus initialization", ret);
        return;
    }
    spi_bus_initialized_ = true;

    esp_lcd_panel_io_spi_config_t io_config = {};
    io_config.dc_gpio_num = dc_;
    io_config.cs_gpio_num = cs_;
    io_config.pclk_hz = kRlcdSpiClockHz;
    io_config.lcd_cmd_bits = kRlcdLcdCommandBits;
    io_config.lcd_param_bits = kRlcdLcdParamBits;
    io_config.spi_mode = kRlcdSpiMode;
    io_config.trans_queue_depth = kRlcdSpiTransQueueDepth;

    ret = esp_lcd_new_panel_io_spi(
        (esp_lcd_spi_bus_handle_t)spihost_, &io_config, &io_handle);
    if (ret != ESP_OK) {
        LogDisplayStageFailure("panel IO creation", ret);
        ReleaseResources();
        return;
    }

    gpio_config_t gpio_conf = {};
    gpio_conf.intr_type     = GPIO_INTR_DISABLE;
    gpio_conf.mode          = GPIO_MODE_OUTPUT;
    gpio_conf.pin_bit_mask  = (0x1ULL << rst_);
    gpio_conf.pull_down_en  = GPIO_PULLDOWN_DISABLE;
    gpio_conf.pull_up_en    = GPIO_PULLUP_ENABLE;
    ret = gpio_config(&gpio_conf);
    if (ret != ESP_OK) {
        LogDisplayStageFailure("reset GPIO configuration", ret);
        ReleaseResources();
        return;
    }
    reset_gpio_configured_ = true;

    Set_ResetIOLevel(1);

    DisplayLen                = static_cast<int>(display_len);
#if (AlgorithmOptimization == 3)
    constexpr uint32_t kDisplayBufferCaps = MALLOC_CAP_SPIRAM;
#else
    // 低功耗 Demo 使用移位寻址，15 KB 帧缓冲可放内部 RAM，无需启动 PSRAM。
    constexpr uint32_t kDisplayBufferCaps = MALLOC_CAP_INTERNAL;
#endif
    // ★ 必须按 DMA 对齐分配（2026-09-16）。
    //
    // 起因：spicommon_dma_setup_priv_buffer() 的 need_malloc 判定里有
    //   need_malloc |= ((uint32_t)buffer | len) & (alignment - 1);
    // 即「缓冲区地址或长度没按 alignment 对齐」时，SPI 驱动会【为每一块
    // chunk 额外 heap_caps_aligned_alloc 一块 DMA 内存并 memcpy】。
    //
    // 本项目的 chunk 起点是 DispBuffer + offset，而 offset = start_pair *
    // rows_per_pair（rows_per_pair 对 400x300 是 75，奇数）→ offset 常为奇数
    // → 起点错位 → 每块都走 malloc 路径（而非偶发）。
    // 叠加 WiFi/TLS 碎片化把 dma_largest 压到 2048 以下，就必然
    // "Failed to allocate priv TX buffer" → 屏幕只刷出前 82%。
    //
    // kRlcdDmaAlignment 取 16 覆盖 GDMA 各通道的对齐要求（内部 RAM 走
    // cache 对齐是有上限的常量，16 是安全上界，代价仅几字节）。
    DispBuffer = static_cast<uint8_t *>(
        heap_caps_aligned_alloc(kRlcdDmaAlignment, DisplayLen, kDisplayBufferCaps));
    if (DispBuffer == NULL) {
        LogDisplayAllocationFailure("RLCD display buffer", DisplayLen);
        ReleaseResources();
        return;
    }

    // 局部刷新的对齐中转缓冲（见头文件说明）。分配失败不算致命：
    // RLCD_DisplayXRange 会退回"直接发未对齐区间"（有碎片时可能失败，
    // 但与改动前行为一致），全屏刷新 RLCD_Display() 不受影响。
    XRangeBuffer = static_cast<uint8_t *>(
        heap_caps_aligned_alloc(kRlcdDmaAlignment, DisplayLen, kDisplayBufferCaps));
    if (XRangeBuffer == NULL) {
        ESP_LOGW(kDisplayLogTag,
                 "%s fallback to unaligned range flush bytes=%u",
                 "RLCD range buffer allocation failed",
                 (unsigned)DisplayLen);
    }

#if (AlgorithmOptimization == 3)
    PixelIndexLUT = static_cast<uint16_t *>(heap_caps_malloc(
        static_cast<size_t>(pixel_count) * sizeof(uint16_t), MALLOC_CAP_SPIRAM));
    PixelBitLUT = static_cast<uint8_t *>(heap_caps_malloc(
        static_cast<size_t>(pixel_count) * sizeof(uint8_t), MALLOC_CAP_SPIRAM));
    if (PixelIndexLUT == NULL) {
        LogDisplayAllocationFailure("RLCD pixel index LUT", pixel_count * sizeof(uint16_t));
    }
    if (PixelBitLUT == NULL) {
        LogDisplayAllocationFailure("RLCD pixel bit LUT", pixel_count * sizeof(uint8_t));
    }
    if (!PixelIndexLUT || !PixelBitLUT) {
        ReleaseResources();
        return;
    }
    if (uses_landscape_lut) {
        InitLandscapeLUT();
    } else {
        InitPortraitLUT();
    }
#endif
    ready_ = true;
}

DisplayPort::~DisplayPort() {
    ReleaseResources();
}

void DisplayPort::ReleaseResources() {
    ready_ = false;
    initializing_ = false;
#if (AlgorithmOptimization == 3)
    free(PixelBitLUT);
    PixelBitLUT = NULL;
    free(PixelIndexLUT);
    PixelIndexLUT = NULL;
#endif
    heap_caps_free(XRangeBuffer);
    XRangeBuffer = NULL;
    heap_caps_free(DispBuffer);
    DispBuffer = NULL;
    DisplayLen = 0;
    if (reset_gpio_configured_) {
        LogDisplayReleaseFailure("reset GPIO", gpio_reset_pin((gpio_num_t)rst_));
        reset_gpio_configured_ = false;
    }
    if (io_handle) {
        LogDisplayReleaseFailure("panel IO", esp_lcd_panel_io_del(io_handle));
        io_handle = NULL;
    }
    if (spi_bus_initialized_) {
        LogDisplayReleaseFailure("SPI bus", spi_bus_free(spihost_));
        spi_bus_initialized_ = false;
    }
}

bool DisplayPort::IsReady() const {
    return ready_;
}

void DisplayPort::RLCD_Init() {
    if (!ready_) {
        return;
    }
    RLCD_Reset();
    KeepPinsActiveInLightSleep();
    initializing_ = true;

    auto send_register = [this](uint8_t command,
                                std::initializer_list<uint8_t> values) {
        if (!RLCD_SendCommand(command)) {
            return false;
        }
        for (uint8_t value : values) {
            if (!RLCD_SendData(value)) {
                return false;
            }
        }
        return true;
    };

    if (!send_register(0xD6, {0x17, 0x02}) ||
        !send_register(0xD1, {0x01}) ||
        !send_register(0xC0, {0x11, 0x04}) ||
        !send_register(0xC1, {0x69, 0x69, 0x69, 0x69}) ||
        !send_register(0xC2, {0x19, 0x19, 0x19, 0x19}) ||
        !send_register(0xC4, {0x4B, 0x4B, 0x4B, 0x4B}) ||
        !send_register(0xC5, {0x19, 0x19, 0x19, 0x19}) ||
        !send_register(0xD8, {0x80, 0xE9}) ||
        !send_register(0xB2, {0x02}) ||
        !send_register(0xB3,
                       {0xE5, 0xF6, 0x05, 0x46, 0x77,
                        0x77, 0x77, 0x77, 0x76, 0x45}) ||
        !send_register(0xB4,
                       {0x05, 0x46, 0x77, 0x77,
                        0x77, 0x77, 0x76, 0x45}) ||
        !send_register(0x62, {0x32, 0x03, 0x1F}) ||
        !send_register(0xB7, {0x13}) ||
        !send_register(0xB0, {0x64}) ||
        !send_register(0x11, {})) {
        return;
    }
    vTaskDelay(kRlcdSleepOutDelay);
    if (!send_register(0xC9, {0x00}) ||
        !send_register(0x36, {0x48}) ||
        !send_register(0x3A, {0x11}) ||
        !send_register(0xB9, {0x20}) ||
        !send_register(0xB8, {0x29}) ||
        !send_register(0x21, {}) ||
        !send_register(0x2A, {0x12, 0x2A}) ||
        !send_register(0x2B, {0x00, 0xC7}) ||
        !send_register(0x35, {0x00}) ||
        !send_register(0xD0, {0xFF}) ||
        !send_register(0x38, {}) ||
        !send_register(0x29, {})) {
        return;
    }

    initializing_ = false;
    RLCD_ColorClear(ColorWhite);
}

void DisplayPort::KeepPinsActiveInLightSleep(void) {
    const gpio_num_t pins[] = {
        (gpio_num_t)mosi_,
        (gpio_num_t)scl_,
        (gpio_num_t)dc_,
        (gpio_num_t)cs_,
        (gpio_num_t)rst_,
    };

    for (gpio_num_t pin : pins) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_sleep_sel_dis(pin));
    }
    ESP_LOGI(kDisplayLogTag, "%s", kRlcdKeepPinsActiveLog);
}

void DisplayPort::RLCD_ColorClear(uint8_t color) {
    if (!ready_ || !DispBuffer || DisplayLen <= 0) {
        return;
    }
    memset(DispBuffer, color, DisplayLen);
}

void DisplayPort::RLCD_Display() {
    if (!ready_ || !DispBuffer) {
        return;
    }
    if (!RLCD_SendCommand(0x2A) ||     // Column Address Set
        !RLCD_SendData(0x12) ||
        !RLCD_SendData(0x2A) ||
        !RLCD_SendCommand(0x2B) ||     // Page Address Set
        !RLCD_SendData(0x00) ||
        !RLCD_SendData(0xC7) ||
        !RLCD_SendCommand(0x2c)) {     // Memory Write
        return;
    }

	if (!RLCD_Sendbuffera(DispBuffer,DisplayLen)) {
        return;
    }
}

void DisplayPort::RLCD_DisplayXRange(uint16_t x1, uint16_t x2) {
    if (!ready_ || !DispBuffer || x1 >= (uint16_t)width_ ||
        x2 >= (uint16_t)width_ || x1 > x2) {
        return;
    }
    uint16_t start_pair = x1 >> 1;
    uint16_t end_pair = x2 >> 1;
    uint16_t rows_per_pair = height_ >> 2;
    uint32_t offset = (uint32_t)start_pair * rows_per_pair;
    uint32_t len = (uint32_t)(end_pair - start_pair + 1) * rows_per_pair;

    if (!RLCD_SendCommand(0x2A) ||
        !RLCD_SendData(0x12) ||
        !RLCD_SendData(0x2A) ||
        !RLCD_SendCommand(0x2B) ||
        !RLCD_SendData(start_pair & 0xFF) ||
        !RLCD_SendData(end_pair & 0xFF) ||
        !RLCD_SendCommand(0x2c)) {
        return;
    }

    // ★ 走对齐中转缓冲（2026-09-16）。start_pair * rows_per_pair 常为奇数，
    //   直接发 DispBuffer + offset 会让 SPI 驱动逐块 aligned_alloc（见头文件）。
    //   实测 400x300 屏 rows_per_pair=75，200 个区间里 75% 的 offset 不对齐 4，
    //   即"每块都 malloc"是常态而非偶发。
    //
    // ⚠ 已否证的推论（2026-09-16 晚，勿再采信）：
    //   此中转缓冲【不能】消除 malloc —— DispBuffer/XRangeBuffer 都分配在
    //   PSRAM，而 PSRAM 源无法直接喂 GDMA，驱动对【每一块】都必须
    //   aligned_alloc 内部 DMA 内存中转，与地址是否对齐无关。
    //   实测 dma_largest 仅 1088，故真正起作用的是放宽后的
    //   kRlcdTxChunkBytes=1024（≤1088），不是这里的对齐。
    //   对齐仍有价值（避免驱动内部的额外对齐分支），但它不是"仅末块
    //   可能 malloc"的来源——那个判断是错的，每块都会 malloc。
    if (XRangeBuffer != NULL) {
        if ((size_t)len <= (size_t)DisplayLen) {
            memcpy(XRangeBuffer, DispBuffer + offset, len);
            (void)RLCD_Sendbuffera(XRangeBuffer, (int)len);
            return;
        }
        // 区间超出中转缓冲容量（理论上不该发生：len ≤ DisplayLen）。
        ESP_LOGW(kDisplayLogTag,
                 "RLCD range %u exceeds range buffer %u, sending unaligned",
                 (unsigned)len,
                 (unsigned)DisplayLen);
    }
    (void)RLCD_Sendbuffera(DispBuffer + offset, len);
}

void DisplayPort::RLCD_Reset(void) {
    Set_ResetIOLevel(1);
    vTaskDelay(kRlcdResetHighDelay);
    Set_ResetIOLevel(0);
    vTaskDelay(kRlcdResetLowDelay);
    Set_ResetIOLevel(1);
    vTaskDelay(kRlcdResetHighDelay);
}

bool DisplayPort::RLCD_SendParamChecked(int command,
                                       const void *data,
                                       size_t data_size,
                                       const char *kind,
                                       uint8_t value) {
    if (!ready_ || !io_handle) {
        return false;
    }
    const bool conservative = Display_IsDmaConservativeMode();
    const esp_err_t err = RlcdTransmitWithRetry(conservative, [&]() {
        return esp_lcd_panel_io_tx_param(io_handle,
                                         command,
                                         data,
                                         data_size);
    });
    if (err == ESP_OK) {
        return true;
    }

    ESP_LOGW(kDisplayLogTag,
             RLCD_PARAM_TX_FAILED_LOG_FORMAT,
             kind,
             value,
             esp_err_to_name(err),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));
    if (initializing_) {
        LogDisplayStageFailure("panel register initialization", err);
        ReleaseResources();
    }
    return false;
}

bool DisplayPort::RLCD_SendCommand(uint8_t Reg) {
    return RLCD_SendParamChecked(Reg, NULL, 0, "command", Reg);
}

bool DisplayPort::RLCD_SendData(uint8_t Data) {
    return RLCD_SendParamChecked(-1, &Data, 1, "data", Data);
}

bool DisplayPort::RLCD_WaitForPendingColorTransfers() {
    // tx_color only queues DMA work. A no-op parameter transaction is the
    // documented barrier that waits until the queued color transfers finish.
    return RLCD_SendParamChecked(-1, NULL, 0, "color sync", 0);
}

bool DisplayPort::RLCD_Sendbuffera(uint8_t *Data, int len) {
    if (!ready_ || !io_handle || !Data || len <= 0) {
        return false;
    }
    int offset = 0;
    bool all_chunks_queued = true;
    const bool quiet = Display_IsDmaConservativeMode();
    const int max_chunk = quiet ? kRlcdOtaTxChunkBytes : kRlcdTxChunkBytes;
    while (offset < len) {
        int chunk = len - offset;
        if (chunk > max_chunk) {
            chunk = max_chunk;
        }

        const esp_err_t err = RlcdTransmitWithRetry(quiet, [&]() {
            return esp_lcd_panel_io_tx_color(io_handle,
                                             -1,
                                             Data + offset,
                                             chunk);
        });

        if (err != ESP_OK) {
            // 区分两种 NO_MEM：DMA 池里根本没有足够单块内存（碎片/耗尽），
            // 与池足够却仍失败（SPI 传输队列被别人占满）。二者修法完全不同，
            // 不打印内部 RAM 余量就无法区分，只能反复试错。
            ESP_LOGW(kDisplayLogTag,
                     RLCD_TX_FAILED_LOG_FORMAT,
                     esp_err_to_name(err),
                     len,
                     offset,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
            all_chunks_queued = false;
            break;
        }
        offset += chunk;
    }
    bool queue_drained = RLCD_WaitForPendingColorTransfers();
    return all_chunks_queued && queue_drained;
}

void DisplayPort::Set_ResetIOLevel(uint8_t level) {
    gpio_set_level((gpio_num_t) rst_, level ? 1 : 0);
}
#if (AlgorithmOptimization != 3)

void DisplayPort::RLCD_SetPortraitPixel(uint16_t x, uint16_t y, uint8_t color) {
    if((x >= width_) || (y >= height_)) {
        ESP_LOGE("Pixel", PIXEL_OUT_OF_BOUNDS_LOG_FORMAT, x, y);
        return;
  	}
#if (AlgorithmOptimization == 2)
	const uint16_t W4 = width_ >> 2;  

    uint16_t byte_x = x >> 2;        
    uint16_t byte_y = y >> 1;        

    uint32_t index = byte_y * W4 + byte_x;

    uint8_t local_x = x & 0x03; 
    uint8_t local_y = y & 0x01; 

    uint8_t bit = 7 - ((local_x << 1) | local_y);

    uint8_t mask = 1 << bit;

    if (color)
        DispBuffer[index] |= mask;
    else
        DispBuffer[index] &= ~mask;
#else
    uint16_t byte_x = x / 4;
    uint16_t byte_y = y / 2;

    uint32_t index = byte_y * (width_ / 4) + byte_x;

    uint8_t local_x = x % 4;  
    uint8_t local_y = y % 2;  
    uint8_t bit = 7 - (local_x * 2 + local_y);
    if (color)
        DispBuffer[index] |=  (1 << bit);
    else
        DispBuffer[index] &= ~(1 << bit);
#endif
}

void DisplayPort::RLCD_SetLandscapePixel(uint16_t x, uint16_t y, uint8_t color) {
    if (x >= width_ || y >= height_)
        return;
#if (AlgorithmOptimization == 2)

	uint16_t inv_y = (height_ - 1 - y);
    const uint16_t H4 = height_ >> 2;  
    uint16_t byte_x = x >> 1;          
    uint16_t block_y = inv_y >> 2;     
    uint32_t index = byte_x * H4 + block_y;
    uint8_t local_x = x & 0x01;        
    uint8_t local_y = inv_y & 0x03;    
    uint8_t bit = 7 - ((local_y << 1) | local_x);
    uint8_t mask = 1 << bit;
    if (color)
        DispBuffer[index] |= mask;
    else
        DispBuffer[index] &= ~mask;
#else
    uint16_t inv_y = height_ - 1 - y;

    uint16_t byte_x  = x / 2;           // 0..199
    uint16_t block_y = inv_y / 4;       // 0..74

    uint32_t index = byte_x * (height_ / 4) + block_y; 

    uint8_t local_x = x % 2;            // 0 or 1
    uint8_t local_y = inv_y % 4;        // 0..3

    uint8_t bit = 7 - (local_y * 2 + local_x);

    if (color)
        DispBuffer[index] |= (1 << bit);
    else
        DispBuffer[index] &= ~(1 << bit);
#endif
}

void DisplayPort::RLCD_SetPixel(uint16_t x, uint16_t y, uint8_t color) {
    if (width_ == 400) {
        RLCD_SetLandscapePixel(x, y, color);
    } else {
        RLCD_SetPortraitPixel(x, y, color);
    }
}

#endif


#if (AlgorithmOptimization == 3)

size_t DisplayPort::PixelLutOffset(uint16_t x, uint16_t y) const {
    return static_cast<size_t>(x) * static_cast<size_t>(height_) +
           static_cast<size_t>(y);
}

void DisplayPort::InitPortraitLUT() {
    const uint16_t width = static_cast<uint16_t>(width_);
    const uint16_t height = static_cast<uint16_t>(height_);
    uint16_t W4 = width >> 2;
    for (uint16_t y = 0; y < height; y++)
    {
        uint16_t byte_y = y >> 1;
        uint8_t  local_y = y & 1;

        for (uint16_t x = 0; x < width; x++)
        {
            uint16_t byte_x = x >> 2;
            uint8_t  local_x = x & 3;

            uint32_t index = byte_y * W4 + byte_x;
            uint8_t bit = 7 - ((local_x << 1) | local_y);

            const size_t lut_offset = PixelLutOffset(x, y);
            PixelIndexLUT[lut_offset] = static_cast<uint16_t>(index);
            PixelBitLUT[lut_offset] = (1 << bit);
        }
    }
}

void DisplayPort::InitLandscapeLUT() {
    const uint16_t width = static_cast<uint16_t>(width_);
    const uint16_t height = static_cast<uint16_t>(height_);
    uint16_t H4 = height >> 2;

    for (uint16_t y = 0; y < height; y++)
    {
        uint16_t inv_y = height - 1 - y;
        uint16_t block_y = inv_y >> 2;
        uint8_t  local_y  = inv_y & 3;

        for (uint16_t x = 0; x < width; x++)
        {
            uint16_t byte_x = x >> 1;
            uint8_t  local_x = x & 1;

            uint32_t index = byte_x * H4 + block_y;
            uint8_t bit = 7 - ((local_y << 1) | local_x);

            const size_t lut_offset = PixelLutOffset(x, y);
            PixelIndexLUT[lut_offset] = static_cast<uint16_t>(index);
            PixelBitLUT[lut_offset] = (1 << bit);
        }
    }
}

void DisplayPort::RLCD_SetPixel(uint16_t x, uint16_t y, uint8_t color) {
    if (!ready_ || !DispBuffer || !PixelIndexLUT || !PixelBitLUT ||
        x >= static_cast<uint16_t>(width_) || y >= static_cast<uint16_t>(height_)) {
        return;
    }
    const size_t lut_offset = PixelLutOffset(x, y);
    uint32_t idx = PixelIndexLUT[lut_offset];
    uint8_t  mask = PixelBitLUT[lut_offset];

    uint8_t *p = &DispBuffer[idx];

    if (color)
        *p |= mask;
    else
        *p &= ~mask;
}

#endif
