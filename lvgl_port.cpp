/* lvgl_port.cpp
 *
 * 与微雪官方示例程序 (ESP32-S3-ePaper-1.54 09_LVGL_V8_Test) 保持一致的刷新策略：
 *   EPD_Init() → EPD_Clear() → EPD_DisplayPartBaseImage() → EPD_Init_Partial()
 *   LVGL 内部 LV_COLOR_DEPTH=16（RGB565），flush 时转换为 1bpp 面板帧缓冲：
 *   RGB565 < 0x7FFF 判黑，否则为白；位序 MSB first，与 EPD_DrawColorPixel 一致。
 *   disp_drv.full_refresh = 1，每次 flush 传全屏，立即局部刷新（0xCF）
 *   页面切换后由 lvgl_port_force_full_refresh() 同步 Base Image（0x26）
 */

#include <Arduino.h>
#include "lvgl_port.h"
#include "user_config.h"
#include "epaper_driver_bsp.h"
#include "board_power_bsp.h"
#include <lvgl.h>

static epaper_driver_display *driver = nullptr;
static board_power_bsp_t *power = nullptr;
static lv_disp_draw_buf_t disp_buf;
static lv_color_t *buf1 = nullptr;

static void lvgl_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_map) {
    uint8_t *buf = driver->getBuffer();
    const int BPR = (EPD_WIDTH * EPD_BPP + 7) / 8;
    memset(buf, 0xFF, driver->getBufferLen());

    int x1 = area->x1, x2 = area->x2, y1 = area->y1, y2 = area->y2;
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 >= EPD_WIDTH) x2 = EPD_WIDTH - 1;
    if (y2 >= EPD_HEIGHT) y2 = EPD_HEIGHT - 1;

    // LV_COLOR_DEPTH=16：RGB565 白色 0xFFFF，黑色 0x0000（阈值同官方 0x7FFF）
    const uint16_t *pixel = (const uint16_t *)color_map;
    const int stride = area->x2 - area->x1 + 1;
    for (int y = y1; y <= y2; y++) {
        const uint16_t *row = pixel + (y - area->y1) * stride + (x1 - area->x1);
        for (int x = x1; x <= x2; x++) {
            if (*row < 0x7FFF) {
                buf[y * BPR + (x >> 3)] &= (uint8_t)~(1u << (7 - (x & 7)));
            }
            row++;
        }
    }

    driver->EPD_DisplayPart();
    lv_disp_flush_ready(drv);
}

void lvgl_port_force_full_refresh(void) {
    driver->syncBaseImage();
}

void lvgl_port_init(void) {
    power = new board_power_bsp_t(EPD_PWR_PIN, AUDIO_PWR_PIN, VBAT_PWR_PIN,
                                  EPD_PWR_ACTIVE_LEVEL, AUDIO_PWR_ACTIVE_LEVEL,
                                  VBAT_PWR_ACTIVE_LEVEL);
    power->POWER_EPD_ON();

    custom_lcd_spi_t driver_config = {};
    driver_config.cs = EPD_CS_PIN;
    driver_config.dc = EPD_DC_PIN;
    driver_config.rst = EPD_RST_PIN;
    driver_config.busy = EPD_BUSY_PIN;
    driver_config.mosi = EPD_MOSI_PIN;
    driver_config.scl = EPD_SCK_PIN;
    driver_config.spi_host = EPD_SPI_NUM;
    driver_config.buffer_len = ((EPD_WIDTH * EPD_BPP + 7) / 8) * EPD_HEIGHT;

    driver = new epaper_driver_display(EPD_WIDTH, EPD_HEIGHT, driver_config);
    driver->EPD_Init();
    driver->EPD_Clear();
    driver->EPD_DisplayPartBaseImage();
    driver->EPD_Init_Partial();

    lv_init();

    size_t buf_size = EPD_WIDTH * EPD_HEIGHT * sizeof(lv_color_t);
    buf1 = (lv_color_t *)heap_caps_malloc(buf_size,
#if EPD_BUFFER_IN_PSRAM
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
#else
                                          MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT
#endif
                                          );
#if EPD_BUFFER_IN_PSRAM
    if (!buf1) buf1 = (lv_color_t *)heap_caps_malloc(buf_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#endif
    if (!buf1) {
        Serial.println("[FATAL] Cannot allocate LVGL display buffer, restarting");
        delay(2000);
        esp_restart();
    }
    lv_disp_draw_buf_init(&disp_buf, buf1, NULL, EPD_WIDTH * EPD_HEIGHT);

    static lv_disp_drv_t disp_drv;
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = EPD_WIDTH;
    disp_drv.ver_res = EPD_HEIGHT;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &disp_buf;
    disp_drv.full_refresh = 1;
    lv_disp_drv_register(&disp_drv);
}

board_power_bsp_t* get_power_handle() {
    return power;
}

epaper_driver_display* get_driver_handle() {
    return driver;
}
