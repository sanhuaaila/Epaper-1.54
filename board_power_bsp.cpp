#include <Arduino.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_sleep.h"
#include "driver/rtc_io.h"
#include "board_power_bsp.h"
#include "user_config.h"

board_power_bsp_t::board_power_bsp_t(uint8_t _epd_power_pin, uint8_t _audio_power_pin, uint8_t _vbat_power_pin,
                                     uint8_t _epd_active_level, uint8_t _audio_active_level,
                                     uint8_t _vbat_active_level) :
    epd_power_pin(_epd_power_pin),
    audio_power_pin(_audio_power_pin),
    vbat_power_pin(_vbat_power_pin),
    epd_active_level(_epd_active_level),
    audio_active_level(_audio_active_level),
    vbat_active_level(_vbat_active_level),
    adc_handle(nullptr),
    adc_cali_handle(nullptr),
    lastVoltage(0.0f),
    hasDisplayPercent(false),
    displayPercent(0)
{
    gpio_reset_pin((gpio_num_t)epd_power_pin);
    gpio_reset_pin((gpio_num_t)audio_power_pin);
    gpio_reset_pin((gpio_num_t)vbat_power_pin);

    gpio_config_t gpio_conf = {};
    gpio_conf.intr_type = GPIO_INTR_DISABLE;
    gpio_conf.mode = GPIO_MODE_OUTPUT;
    gpio_conf.pin_bit_mask = (0x1ULL << epd_power_pin) | (0x1ULL << audio_power_pin) | (0x1ULL << vbat_power_pin);
    gpio_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_conf.pull_up_en = GPIO_PULLUP_ENABLE;
    ESP_ERROR_CHECK(gpio_config(&gpio_conf));

    // gpio_config 默认输出电平为 0：对低有效电源轨会直接上电，必须显式初始化到关闭态。
    // EPD 由 lvgl_port_init 按启动顺序单独开启，AUDIO 保持关闭直到首次进入音频功能。
    POWER_EPD_OFF();
    POWER_Audio_OFF();
    VBAT_POWER_ON();
    initADC();
}

board_power_bsp_t::~board_power_bsp_t() {
    if (adc_cali_handle) {
        adc_cali_delete_scheme_curve_fitting(adc_cali_handle);
    }
    if (adc_handle) {
        adc_oneshot_del_unit(adc_handle);
    }
}

void board_power_bsp_t::POWER_EPD_ON() {
    gpio_set_level((gpio_num_t)epd_power_pin, epd_active_level);
    vTaskDelay(pdMS_TO_TICKS(EPD_POWER_ON_DELAY_MS));
}

void board_power_bsp_t::POWER_EPD_OFF() {
    gpio_set_level((gpio_num_t)epd_power_pin, !epd_active_level);
}

void board_power_bsp_t::POWER_Audio_ON() {
    gpio_set_level((gpio_num_t)audio_power_pin, audio_active_level);
}

void board_power_bsp_t::POWER_Audio_OFF() {
    gpio_set_level((gpio_num_t)audio_power_pin, !audio_active_level);
}

void board_power_bsp_t::VBAT_POWER_ON() {
    gpio_set_level((gpio_num_t)vbat_power_pin, vbat_active_level);
}

void board_power_bsp_t::VBAT_POWER_OFF() {
    gpio_set_level((gpio_num_t)vbat_power_pin, !vbat_active_level);
}

void board_power_bsp_t::initADC() {
    adc_cali_curve_fitting_config_t cali_config = {
        .unit_id = BAT_ADC_UNIT,
        .atten = BAT_ADC_ATTEN,
        .bitwidth = BAT_ADC_BITWIDTH,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_config, &adc_cali_handle) != ESP_OK) {
        adc_cali_handle = nullptr;   // 无校准数据时回退到比例换算
        log_w("ADC calibration unavailable, using linear estimate");
    }

    adc_oneshot_unit_init_cfg_t init_config = {
        .unit_id = BAT_ADC_UNIT,
    };
    if (adc_oneshot_new_unit(&init_config, &adc_handle) != ESP_OK) {
        adc_handle = nullptr;
        log_e("ADC unit init failed");
    }
    if (!adc_handle) {
        if (adc_cali_handle) {
            adc_cali_delete_scheme_curve_fitting(adc_cali_handle);
            adc_cali_handle = nullptr;
        }
        return;
    }

    adc_oneshot_chan_cfg_t chan_config = {
        .atten = BAT_ADC_ATTEN,
        .bitwidth = BAT_ADC_BITWIDTH,
    };
    if (adc_oneshot_config_channel(adc_handle, BAT_ADC_CHANNEL, &chan_config) != ESP_OK) {
        adc_oneshot_del_unit(adc_handle);
        adc_handle = nullptr;
        if (adc_cali_handle) {
            adc_cali_delete_scheme_curve_fitting(adc_cali_handle);
            adc_cali_handle = nullptr;
        }
        log_e("ADC channel config failed");
    }
}

// 硬件过采样：BAT_ADC_SAMPLES 次 ADC 采样取平均，抑制单次读数噪声
bool board_power_bsp_t::readAverageVoltage(float &outVoltage) {
    if (!adc_handle) return false;
    int64_t sum_raw = 0;
    int valid_samples = 0;

    for (int i = 0; i < BAT_ADC_SAMPLES; i++) {
        int raw_value = 0;
        if (adc_oneshot_read(adc_handle, BAT_ADC_CHANNEL, &raw_value) == ESP_OK) {
            sum_raw += raw_value;
            valid_samples++;
        }
        delay(BAT_ADC_SAMPLE_DELAY_MS);
    }
    if (valid_samples == 0) return false;

    int avg_raw = (int)(sum_raw / valid_samples);
    int voltage_mv = 0;
    if (adc_cali_handle) {
        if (adc_cali_raw_to_voltage(adc_cali_handle, avg_raw, &voltage_mv) != ESP_OK) return false;
    } else {
        // 12dB 衰减满量程约 3100mV
        voltage_mv = (int)((int64_t)avg_raw * 3100 / 4095);
    }
    outVoltage = (voltage_mv / 1000.0f) * BAT_VOLTAGE_DIVIDER;
    return true;
}

float board_power_bsp_t::getBatteryVoltage() {
    float voltage;
    if (readAverageVoltage(voltage)) {
        lastVoltage = voltage;
    } else {
        log_e("ADC sampling failed, keeping last voltage %.3fV", lastVoltage);
    }
    return lastVoltage;
}

// 锂电池放电曲线查表法（电池参数与曲线定义在 pins_config.h）
uint8_t board_power_bsp_t::voltageToPercent(float voltage) {
    if (voltage <= BAT_VOLTAGE_MIN) return 0;
    if (voltage >= BAT_VOLTAGE_MAX) return 100;

    struct { float volt; uint8_t pct; } const table[] = {
        BATTERY_VOLTAGE_CURVE,
    };

    const int tableSize = sizeof(table) / sizeof(table[0]);
    for (int i = 0; i < tableSize - 1; i++) {
        if (voltage <= table[i].volt && voltage >= table[i + 1].volt) {
            float range = table[i].volt - table[i + 1].volt;
            float offset = voltage - table[i + 1].volt;
            uint8_t pctRange = table[i].pct - table[i + 1].pct;
            return table[i + 1].pct + (uint8_t)(offset * pctRange / range);
        }
    }
    return 0;
}

uint8_t board_power_bsp_t::getBatteryPercent() {
    uint8_t percent = voltageToPercent(getBatteryVoltage());
    // 百分比变化达到配置阈值才更新显示，避免 EPD 频繁刷新与读数跳变
    if (!hasDisplayPercent || abs((int)percent - (int)displayPercent) >= BAT_DISPLAY_DELTA_PCT) {
        displayPercent = percent;
        hasDisplayPercent = true;
    }
    return displayPercent;
}

void board_power_bsp_t::EnableDeepLowPowerMode() {
    POWER_EPD_OFF();
    POWER_Audio_OFF();
    VBAT_POWER_OFF();

    // BUTTON_BOOT (GPIO0) 是 strapping 引脚，不能作为 Deep Sleep 唤醒源
    const uint64_t ext_wakeup_mask = (1ULL << BUTTON_PWR);
    esp_sleep_enable_ext1_wakeup_io(ext_wakeup_mask,
        BUTTON_WAKEUP_ACTIVE_LOW ? ESP_EXT1_WAKEUP_ANY_LOW : ESP_EXT1_WAKEUP_ANY_HIGH);
    esp_sleep_pd_config(ESP_PD_DOMAIN_MAX, ESP_PD_OPTION_AUTO);

    rtc_gpio_init((gpio_num_t)BUTTON_PWR);
    rtc_gpio_set_direction((gpio_num_t)BUTTON_PWR, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pullup_en((gpio_num_t)BUTTON_PWR);
    rtc_gpio_pulldown_dis((gpio_num_t)BUTTON_PWR);
    rtc_gpio_hold_en((gpio_num_t)BUTTON_PWR);

    esp_deep_sleep_start();
}

void board_power_bsp_t::EnterLowPowerMode() {
    // 锁屏低功耗：CPU 降至配置频率，保持主循环运行以检测按键
    setCpuFrequencyMhz(CPU_FREQ_LOCK_MHZ);
}
