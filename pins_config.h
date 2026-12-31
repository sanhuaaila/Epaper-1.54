#ifndef PINS_CONFIG_H
#define PINS_CONFIG_H

/*
 * pins_config.h — 唯一硬件配置文件（移植时只需修改本文件）
 *
 * 包含：板型、屏幕、SPI、SD 卡、电源、按键、电池 ADC、I2C、I2S/音频 Codec、
 *       CPU 频率、串口、SD 卡目录与文件路径。
 *
 * 兼容 C / C++ / 宿主测试：固件编译时从 ESP-IDF 头文件取枚举，
 * 宿主测试时给出与 ESP32-S3 等价的数值，避免任何平台条件散落到业务代码。
 */

#if defined(ESP_PLATFORM)
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_adc/adc_oneshot.h"
#define BOARD_SPI2_HOST      SPI2_HOST
#define BOARD_ADC_UNIT_1     ADC_UNIT_1
#define BOARD_ADC_CHANNEL_3  ADC_CHANNEL_3
#define BOARD_ADC_ATTEN_DB_12 ADC_ATTEN_DB_12
#define BOARD_ADC_BITWIDTH_12 ADC_BITWIDTH_12
#else
#define BOARD_SPI2_HOST      1
#define BOARD_ADC_UNIT_1     1
#define BOARD_ADC_CHANNEL_3  3
#define BOARD_ADC_ATTEN_DB_12 3
#define BOARD_ADC_BITWIDTH_12 3
#endif

// 字符串化（供音频 Codec 板级配置文本由本文件生成）
#define BOARD_CFG_STR(x)  BOARD_CFG_STR_IMPL(x)
#define BOARD_CFG_STR_IMPL(x) #x

// ============================================================
// 板型标识（与音频 Codec 板级配置节名一致）
// ============================================================
#define BOARD_PROFILE_NAME      "S3_ePaper_1_54"
#define BOARD_CHIP              "ESP32-S3"
#define BOARD_CPU_MHZ           240

// ============================================================
// 墨水屏：型号、尺寸、SPI 引脚与时钟
// ============================================================
#define EPD_DRIVER_MODEL        "SSD1680/SSD1681" // 1.54inch 200x200 黑白墨水屏控制器系列
#define EPD_WIDTH               200
#define EPD_HEIGHT              200
#define EPD_BPP                 1               // 1bpp 黑白

#define EPD_SPI_NUM             BOARD_SPI2_HOST
#define EPD_SCK_PIN             12
#define EPD_MOSI_PIN            13
#define EPD_CS_PIN              11
#define EPD_DC_PIN              10
#define EPD_RST_PIN             9
#define EPD_BUSY_PIN            8
#define EPD_SPI_CLOCK_HZ        (20 * 1000 * 1000)
#define EPD_BUSY_ACTIVE_LEVEL   1               // BUSY=1 表示忙
#define EPD_BUSY_TIMEOUT_MS     5000            // BUSY 超时（硬件故障保护）
#define EPD_BUFFER_IN_PSRAM     1               // LVGL 绘制缓冲分配在 PSRAM（EPD 帧缓冲固定内部 DMA 内存）

// 编译期硬件事实：微雪 V1=2MB / V2=8MB OPI PSRAM，所有大缓冲按此编译期决策分配，
// 不做运行时「PSRAM 失败回退内部堆」的兜底；仅无 PSRAM 的算法验证环境显式覆盖为 0。
#ifndef BOARD_HAS_PSRAM
#define BOARD_HAS_PSRAM         1
#endif

// ============================================================
// 电源控制引脚与有效电平（0=低有效，1=高有效）
// ============================================================
#define EPD_PWR_PIN             6
#define AUDIO_PWR_PIN           42
#define VBAT_PWR_PIN            17
#define EPD_PWR_ACTIVE_LEVEL    0
#define AUDIO_PWR_ACTIVE_LEVEL  0
#define VBAT_PWR_ACTIVE_LEVEL   1
#define EPD_POWER_ON_DELAY_MS   200

// ============================================================
// 按键：引脚、有效电平、消抖与手势时序
// ============================================================
#define BUTTON_PWR              18
#define BUTTON_BOOT             0               // strapping 引脚，不作深度睡眠唤醒源
#define BUTTON_ACTIVE_LEVEL     0               // 0=低有效（内部上拉）
#define BUTTON_LONG_PRESS_MS    400             // PWR 长按确认
#define BUTTON_BOOT_LONG_PRESS_MS 500           // BOOT 长按取消/退出
#define BUTTON_DOUBLE_CLICK_MS  100
#define BUTTON_TICK_PERIOD_US   2000            // 硬件定时器采样周期 2ms
#define BUTTON_DEBOUNCE_COUNT   3               // 连续采样确认状态变化
#define BUTTON_WAKEUP_ACTIVE_LOW 1              // ext1 唤醒：低电平触发

// ============================================================
// SD 卡：SDMMC 1-bit 模式引脚与挂载参数
// ============================================================
#define SDMMC_CLK               39
#define SDMMC_CMD               41
#define SDMMC_D0                40
#define SDMMC_D1                -1              // 未接线
#define SDMMC_D2                -1              // 未接线
#define SDMMC_D3                -1              // 未接线
#define SD_MOUNT_POINT          "/sdcard"
#define SD_MODE_1BIT            true            // 仅接 D0/CLK/CMD 三线
#define SD_FREQ_MHZ             40              // 与微雪官方 SDMMC_FREQ_HIGHSPEED 一致（1-bit 高速）
#define SD_MAX_OPEN_FILES       16              // 同时打开文件句柄上限（字体/书籍/页索引/章节索引/音乐/配置）

// SD 卡目录与文件路径（存储布局，换卡/改目录时只需修改本段）
#define SD_DIR_BOOK             "/book"
#define SD_DIR_MUSIC            "/music"
#define SD_DIR_FONTS            "/fonts"
#define SD_DIR_CACHE            "/cache"
#define SD_DIR_BOOKMARK         "/bookmark"
#define SD_DEFAULT_FONT         SD_DIR_FONTS "/NotoSansSC-Regular.ttf"
#define SD_FILE_SETTINGS        "/settings.json"
#define SD_FILE_WIFI            "/wifi_config.json"
#define SD_FILE_ALARM           "/alarm.json"
#define SD_FILE_ALARM_SOUND     "/alarm.mp3"
#define SD_FILE_SCREENSAVER     "/screensaver.raw"
#define SD_FILE_MUSIC_INDEX     SD_DIR_MUSIC "/.index"
#define SD_FILE_MUSIC_CACHE     SD_DIR_MUSIC "/.music_cache.dat"

// ============================================================
// 电池电压 ADC 与放电曲线（3.7V 锂电，分压比 2.0）
// ============================================================
#define BAT_ADC_PIN             4               // ESP32-S3 ADC1_CH3 固定对应 GPIO4（分压采样脚）
#define BAT_ADC_UNIT            BOARD_ADC_UNIT_1
#define BAT_ADC_CHANNEL         BOARD_ADC_CHANNEL_3
#define BAT_ADC_ATTEN           BOARD_ADC_ATTEN_DB_12
#define BAT_ADC_BITWIDTH        BOARD_ADC_BITWIDTH_12
#define BAT_VOLTAGE_DIVIDER     2.0f
#define BAT_ADC_SAMPLES         8               // 过采样次数
#define BAT_ADC_SAMPLE_DELAY_MS 1
#define BAT_DISPLAY_DELTA_PCT   3               // 百分比变化阈值，抑制 EPD 频繁刷新
#define BAT_VOLTAGE_MIN         3.10f
#define BAT_VOLTAGE_MAX         4.05f
#define BATTERY_VOLTAGE_CURVE   \
    { 4.05f, 100 }, \
    { 3.95f, 90  }, \
    { 3.85f, 75  }, \
    { 3.78f, 55  }, \
    { 3.70f, 35  }, \
    { 3.62f, 20  }, \
    { 3.50f, 10  }, \
    { 3.30f, 3   }, \
    { 3.10f, 0   }

// ============================================================
// I2C 总线（触摸屏/传感器/音频 Codec 共用）
// ============================================================
#define I2C_PORT                0               // I2C_NUM_0
#define I2C_SDA_PIN             47
#define I2C_SCL_PIN             48
#define I2C_GLITCH_IGNORE_CNT   7
#define I2C_INTERNAL_PULLUP     1

// ============================================================
// 音频 Codec 与 I2S（ES8311 + NS4168 功放）
// ============================================================
#define AUDIO_CODEC_CHIP        "ES8311"
#define AUDIO_USE_MCLK          1
#define AUDIO_PA_PIN            46
#define AUDIO_PA_GAIN           6
#define AUDIO_I2S_BCLK_PIN      15
#define AUDIO_I2S_WS_PIN        38
#define AUDIO_I2S_DOUT_PIN      45
#define AUDIO_I2S_DIN_PIN       16
#define AUDIO_I2S_MCLK_PIN      14

// ============================================================
// CPU 频率与串口
// ============================================================
#define CPU_FREQ_HIGH_MHZ       240
#define CPU_FREQ_LOW_MHZ        80
#define CPU_FREQ_LOCK_MHZ       20
#define SERIAL_BAUD_RATE        115200

// ============================================================
// 配网 AP 标识（首次启动英文配网页面与手机端共用）
// ============================================================
#define WIFI_AP_SSID            "ePaper-Config"
#define WIFI_AP_IP              "192.168.4.1"

#endif // PINS_CONFIG_H
