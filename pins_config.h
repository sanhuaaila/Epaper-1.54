#ifndef PINS_CONFIG_H
#define PINS_CONFIG_H

/*
 * pins_config.h — 硬件引脚及外设配置
 *
 * 换板子时只需修改本文件，所有引脚定义集中在此。
 * 其余文件通过 #include "pins_config.h" 获取引脚定义。
 */

#include "driver/gpio.h"

// ============================================================
// 墨水屏 SPI 引脚
// ============================================================
#define EPD_SPI_NUM     SPI2_HOST
#define EPD_SCK_PIN     GPIO_NUM_12
#define EPD_MOSI_PIN    GPIO_NUM_13
#define EPD_CS_PIN      GPIO_NUM_11
#define EPD_DC_PIN      GPIO_NUM_10
#define EPD_RST_PIN     GPIO_NUM_9
#define EPD_BUSY_PIN    GPIO_NUM_8

#define EPD_SPI_CLOCK_HZ    (20 * 1000 * 1000)

// ============================================================
// 墨水屏尺寸（像素）
// ============================================================
#define EPD_WIDTH   200
#define EPD_HEIGHT  200

// ============================================================
// 电源控制引脚
// ============================================================
#define EPD_PWR_PIN     GPIO_NUM_6
#define Audio_PWR_PIN   GPIO_NUM_42
#define VBAT_PWR_PIN    GPIO_NUM_17

// ============================================================
// 按键引脚
// ============================================================
#define BUTTON_PWR      GPIO_NUM_18
#define BUTTON_BOOT     GPIO_NUM_0

// ============================================================
// SD 卡 (SDMMC 1-bit 模式) 引脚
// ============================================================
#define SDMMC_CLK   39
#define SDMMC_CMD   41
#define SDMMC_D0    40

// ============================================================
// 电池电压 ADC 配置
// ============================================================
#define BAT_ADC_UNIT        ADC_UNIT_1
#define BAT_ADC_CHANNEL     ADC_CHANNEL_3
#define BAT_ADC_ATTEN       ADC_ATTEN_DB_12
#define BAT_ADC_BITWIDTH    ADC_BITWIDTH_12
#define BAT_VOLTAGE_DIVIDER 2.0f

#endif // PINS_CONFIG_H
