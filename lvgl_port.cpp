/* lvgl_port.cpp
 *
 * 遵循官方示例程序 (ESP32-S3-ePaper-1.54) 的刷新策略：
 *
 * 注意颜色深度差异：
 * - 官方示例 LV_COLOR_DEPTH = 16（RGB565），lv_color_t = 2 字节
 * - 本项目 LV_COLOR_DEPTH = 1（单色），lv_color_t = 1 字节
 * - flush_cb 中使用 color_map->full 判断（0 = 黑，非 0 = 白）
 *
 * flush_cb:
 *   1. EPD_Clear() — 清空 buffer 为全白
 *   2. 遍历全屏像素，写入 buffer
 *   3. EPD_DisplayPart() — 立即执行局部刷新（~300ms 阻塞）
 *   4. lv_disp_flush_ready()
 *
 * 初始化顺序（官方示例）：
 *   EPD_Init() → EPD_Clear() → EPD_DisplayPartBaseImage() → EPD_Init_Partial()
 *
 * 关键：
 *   - disp_drv.full_refresh = 1：每次 flush 都传全屏
 *   - 初始化后只使用局部刷新（0xCF），不做全刷（0xC7）
 *   - flush_cb 中立即刷新，不延迟
 *   - force_full_refresh 中同步 Base Image（0x26），
 *     防止页面切换时闪现旧画面。日常操作不触发同步。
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
static bool buf1InPSRAM = false;

/**
 * LVGL flush callback — 遵循官方示例的刷新策略
 * 
 * 注意颜色深度差异：
 * - 官方示例使用 LV_COLOR_DEPTH = 16（RGB565），lv_color_t = 2 字节
 * - 本项目使用 LV_COLOR_DEPTH = 1（单色），lv_color_t = 1 字节
 * - 因此直接用 color_map->full 判断（0 = 黑，非 0 = 白）
 * 
 * 每次 flush 都：
 *   1. EPD_Clear() 清空 buffer
 *   2. 遍历全屏像素，写入 buffer
 *   3. EPD_DisplayPart() 立即刷新屏幕（阻塞 ~300ms）
 *   4. lv_disp_flush_ready() 通知 LVGL 刷新完成
 * 
 * full_refresh = 1，因此 LVGL 每次都会传全屏区域。
 */
static void lvgl_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_map) {
    if (!driver) { lv_disp_flush_ready(drv); return; }
    uint8_t *buf = driver->getBuffer();
    // buffer 分配失败时（PSRAM 和 DRAM 都耗尽），getBuffer() 返回 NULL，
    // 后续 memset 和像素写入会空指针崩溃。跳过刷新，仅通知 LVGL 完成。
    if (!buf) { lv_disp_flush_ready(drv); return; }
    const int BPR = EPD_WIDTH / 8;  // Bytes Per Row (=25 for 200px wide)

    if (drv->full_refresh) {
        // 全屏刷新路径：清空全 buffer，再写入所有像素
        memset(buf, 0xFF, driver->getBufferLen());  // 全白
        // 按字节处理 (8像素/字节)，利用 LVGL 传全屏的行主序 buffer
        lv_color_t *pixel = color_map;
        for (int y = 0; y < EPD_HEIGHT; y++) {
            for (int xByte = 0; xByte < BPR; xByte++) {
                uint8_t byteVal = 0xFF;
                for (int bit = 0; bit < 8; bit++) {
                    if (pixel->full == 0)  // 黑色像素
                        byteVal &= ~(1 << (7 - bit));
                    pixel++;
                }
                buf[y * BPR + xByte] = byteVal;
            }
        }
    } else {
        // 行缓冲回退路径：逐像素处理（area 可能非全宽）
        // 注意：不能 memset 全屏 buffer，否则会清除未刷新区域的内容，
        // 导致每次行刷新后屏幕只显示当前行，其余全白。
        // 改为同时处理黑色和白色像素，显式设置每个像素，无需 memset。
        for (int y = area->y1; y <= area->y2; y++) {
            for (int x = area->x1; x <= area->x2; x++) {
                int byteIdx = y * BPR + (x >> 3);
                uint8_t mask = (1 << (7 - (x & 0x07)));
                if (color_map->full == 0) {
                    buf[byteIdx] &= ~mask;  // 黑色：清位
                } else {
                    buf[byteIdx] |= mask;   // 白色：置位
                }
                color_map++;
            }
        }
    }

    driver->EPD_DisplayPart();
    lv_disp_flush_ready(drv);
}

/**
 * 强制刷新 — 同步 Base Image 防止页面切换时闪现旧画面
 * 
 * 调用方需先调用 lv_refr_now(NULL) 触发 LVGL 重绘，
 * flush_cb 中已执行 EPD_DisplayPart() 完成刷新。
 * 
 * 本函数在刷新完成后同步 Base Image（0x26），
 * 确保下次局部刷新时 ePaper 内部过渡过程不会闪现旧画面。
 * 
 * 只在页面切换时调用（通过 lvgl_port_force_full_refresh），
 * 日常操作（翻页、高亮移动等）不触发 Base Image 同步，
 * 避免不必要的 SPI 传输开销。
 */
void lvgl_port_force_full_refresh(void) {
    if (driver) {
        driver->syncBaseImage();
    }
}

void lvgl_port_init(void) {
    power = new board_power_bsp_t(EPD_PWR_PIN, Audio_PWR_PIN, VBAT_PWR_PIN);
    power->POWER_EPD_ON();

    custom_lcd_spi_t driver_config = {};
    driver_config.cs = EPD_CS_PIN;
    driver_config.dc = EPD_DC_PIN;
    driver_config.rst = EPD_RST_PIN;
    driver_config.busy = EPD_BUSY_PIN;
    driver_config.mosi = EPD_MOSI_PIN;
    driver_config.scl = EPD_SCK_PIN;
    driver_config.spi_host = EPD_SPI_NUM;
    driver_config.buffer_len = EPD_WIDTH * EPD_HEIGHT / 8;

    driver = new epaper_driver_display(EPD_WIDTH, EPD_HEIGHT, driver_config);
    // 检查 display buffer 是否分配成功；失败则重启（flush_cb 虽有空指针保护，
    // 但屏幕无法显示任何内容，无继续运行意义）
    if (!driver || !driver->getBuffer()) {
        Serial.println("[FATAL] EPD display buffer allocation failed, restarting");
        delay(2000);
        esp_restart();
    }

    // 官方示例初始化顺序：
    // EPD_Init() → EPD_Clear() → EPD_DisplayPartBaseImage() → EPD_Init_Partial()
    driver->EPD_Init();
    driver->EPD_Clear();
    driver->EPD_DisplayPartBaseImage();  // 全刷（此时 LUT 还是全刷的）
    driver->EPD_Init_Partial();          // 切换到局部 LUT

    lv_init();

    size_t buf_size = EPD_WIDTH * EPD_HEIGHT * sizeof(lv_color_t);
    buf1 = (lv_color_t *)heap_caps_malloc(buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf1) {
        buf1InPSRAM = true;
    } else {
        buf1 = (lv_color_t *)malloc(buf_size);
        buf1InPSRAM = false;
    }
    bool useFullBuffer = false;
    if (!buf1) {
        // 降级：使用更小的行缓冲区（同时必须关闭 full_refresh 防止越界）
        Serial.println("[WARN] LVGL display buffer allocation failed, using line buffer fallback");
        buf1 = (lv_color_t *)heap_caps_malloc(EPD_WIDTH * sizeof(lv_color_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (buf1) {
            buf1InPSRAM = true;
        } else {
            buf1 = (lv_color_t *)malloc(EPD_WIDTH * sizeof(lv_color_t));
            buf1InPSRAM = false;
        }
        if (!buf1) {
            Serial.println("[FATAL] Cannot allocate any display buffer, restarting");
            delay(2000);
            esp_restart();
        }
        lv_disp_draw_buf_init(&disp_buf, buf1, NULL, EPD_WIDTH);
    } else {
        useFullBuffer = true;
        lv_disp_draw_buf_init(&disp_buf, buf1, NULL, EPD_WIDTH * EPD_HEIGHT);
    }

    static lv_disp_drv_t disp_drv;
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = EPD_WIDTH;
    disp_drv.ver_res = EPD_HEIGHT;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &disp_buf;
    // full_refresh = 1：每次 flush 都传全屏区域（官方示例策略）
    // 注意：行缓冲回退时必须关闭 full_refresh，否则 color_map 遍历全屏会越界写
    disp_drv.full_refresh = useFullBuffer ? 1 : 0;
    lv_disp_drv_register(&disp_drv);
}

void lvgl_port_deinit(void) {
    if (buf1) {
        if (buf1InPSRAM) heap_caps_free(buf1);
        else             free(buf1);
        buf1 = nullptr;
    }
    if (driver) {
        delete driver;
        driver = nullptr;
    }
    if (power) {
        delete power;
        power = nullptr;
    }
}

board_power_bsp_t* get_power_handle() {
    return power;
}

epaper_driver_display* get_driver_handle() {
    return driver;
}
