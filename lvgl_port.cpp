/* lvgl_port.cpp
 *
 * 遵循官方示例程序 (ESP32-S3-ePaper-1.54) 的刷新策略：
 *   EPD_Init() → EPD_Clear() → EPD_DisplayPartBaseImage() → EPD_Init_Partial()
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
    (void)area;
    uint8_t *buf = driver->getBuffer();
    const int BPR = (EPD_WIDTH * EPD_BPP + 7) / 8;
    memset(buf, 0xFF, driver->getBufferLen());

    lv_color_t *pixel = color_map;
    for (int y = 0; y < EPD_HEIGHT; y++) {
        for (int xByte = 0; xByte < BPR; xByte++) {
            uint8_t byteVal = 0xFF;
            for (int bit = 0; bit < 8; bit++) {
                int x = xByte * 8 + bit;
                if (x >= EPD_WIDTH) break;
                if (pixel->full == 0) byteVal &= ~(1 << (7 - bit));
                pixel++;
            }
            buf[y * BPR + xByte] = byteVal;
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
#if EPD_BUFFER_IN_PSRAM
    const uint32_t buf_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
#else
    const uint32_t buf_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
#endif
    buf1 = (lv_color_t *)heap_caps_malloc(buf_size, buf_caps);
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
