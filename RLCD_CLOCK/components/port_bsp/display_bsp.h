// 声明 RLCD 显示屏尺寸、颜色和刷新接口。
#pragma once

#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_lcd_panel_ops.h>


#ifndef AlgorithmOptimization
#define AlgorithmOptimization  3     //1:原始算法 2:采用移位算法 3:查表法   来优化CPU
#endif

enum ColorSelection {
    ColorBlack = 0,    
    ColorWhite = 0xff
};

void Display_SetOtaQuietMode(bool enabled);
void Display_AcquireDmaConservativeMode();
void Display_ReleaseDmaConservativeMode();

class DisplayPort {
  private:
    esp_lcd_panel_io_handle_t io_handle = NULL;
    int                 mosi_;
    int                 scl_;
    int                 dc_;
    int                 cs_;
    int                 rst_;
    int                 width_;
    int                 height_;
    spi_host_device_t   spihost_;
    uint8_t            *DispBuffer = NULL;
    int                 DisplayLen = 0;
    // ★ 局部刷新的 DMA 对齐中转缓冲（2026-09-16）。
    //   RLCD_DisplayXRange 的起点 DispBuffer + start_pair*rows_per_pair 无法
    //   保证 DMA 对齐（rows_per_pair 常为奇数），而未对齐会让 SPI 驱动对
    //   每一块 chunk 都额外 aligned_alloc 一块内部 DMA 内存 + memcpy；
    //   在 WiFi/TLS 碎片化时直接 NO_MEM（实测屏幕只刷出前 82%）。
    //   做法：把待刷区间先 memcpy 到这块对齐缓冲，再从它分块发送。
    //   与 DispBuffer 同尺寸（≤15KB），也用对齐分配。
    uint8_t            *XRangeBuffer = NULL;
    bool                spi_bus_initialized_ = false;
    bool                reset_gpio_configured_ = false;
    bool                ready_ = false;
    bool                initializing_ = false;
#if (AlgorithmOptimization == 3)
    uint16_t *PixelIndexLUT = NULL;
    uint8_t *PixelBitLUT = NULL;
    size_t PixelLutOffset(uint16_t x, uint16_t y) const;
    void InitPortraitLUT();
    void InitLandscapeLUT();
#endif

    void ReleaseResources();
    void Set_ResetIOLevel(uint8_t level);
    bool RLCD_SendParamChecked(int command, const void *data, size_t data_size, const char *kind, uint8_t value);
    bool RLCD_SendCommand(uint8_t Reg);
    bool RLCD_SendData(uint8_t Data);
    bool RLCD_WaitForPendingColorTransfers();
    bool RLCD_Sendbuffera(uint8_t *Data, int len);
    void RLCD_Reset(void);
    void KeepPinsActiveInLightSleep(void);

  public:
    DisplayPort(int mosi, int scl, int dc, int cs, int rst, int width, int height, spi_host_device_t spihost = SPI3_HOST);
    ~DisplayPort();
    DisplayPort(const DisplayPort &) = delete;
    DisplayPort &operator=(const DisplayPort &) = delete;
    bool IsReady() const;
    void RLCD_Init();
    void RLCD_ColorClear(uint8_t color);
    void RLCD_Display();
    void RLCD_DisplayXRange(uint16_t x1, uint16_t x2);
	#if (AlgorithmOptimization != 3)
    void RLCD_SetPortraitPixel(uint16_t x, uint16_t y, uint8_t color);      //竖屏显示
    void RLCD_SetLandscapePixel(uint16_t x, uint16_t y, uint8_t color);     //横屏显示
	#endif
	void RLCD_SetPixel(uint16_t x, uint16_t y, uint8_t color);
};
