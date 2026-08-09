#include <Arduino.h>
#include <stdio.h>
#include <string.h>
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

board_power_bsp_t::board_power_bsp_t(uint8_t _epd_power_pin, uint8_t _audio_power_pin, uint8_t _vbat_power_pin) :
    epd_power_pin(_epd_power_pin),
    audio_power_pin(_audio_power_pin),
    vbat_power_pin(_vbat_power_pin),
    adc_handle(nullptr),
    adc_cali_handle(nullptr),
    adc_initialized(false),
    voltageIndex(0),
    voltageSum(0.0f),
    voltageCount(0),
    lastFilteredVoltage(0.0f),
    lastDisplayVoltage(0.0f),
    lastDisplayPercent(0),
    lastDisplayPercentStable(255)  // 初始化为无效值，强制首次更新
{
    memset(voltageBuffer, 0, sizeof(voltageBuffer));

    gpio_reset_pin((gpio_num_t)epd_power_pin);
    gpio_reset_pin((gpio_num_t)audio_power_pin);
    gpio_reset_pin((gpio_num_t)vbat_power_pin);

    gpio_config_t gpio_conf = {};
    gpio_conf.intr_type = GPIO_INTR_DISABLE;
    gpio_conf.mode = GPIO_MODE_OUTPUT;
    gpio_conf.pin_bit_mask = (0x1ULL << epd_power_pin) | (0x1ULL << audio_power_pin) | (0x1ULL << vbat_power_pin);
    gpio_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_conf.pull_up_en = GPIO_PULLUP_ENABLE;
    ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_config(&gpio_conf));

    VBAT_POWER_ON();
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
    gpio_set_level((gpio_num_t)epd_power_pin, 0);
    vTaskDelay(pdMS_TO_TICKS(200));
}

void board_power_bsp_t::POWER_EPD_OFF() {
    gpio_set_level((gpio_num_t)epd_power_pin, 1);
}

void board_power_bsp_t::POWER_Audio_ON() {
    gpio_set_level((gpio_num_t)audio_power_pin, 0);
}

void board_power_bsp_t::POWER_Audio_OFF() {
    gpio_set_level((gpio_num_t)audio_power_pin, 1);
}

void board_power_bsp_t::VBAT_POWER_ON() {
    gpio_set_level((gpio_num_t)vbat_power_pin, 1);
}

void board_power_bsp_t::VBAT_POWER_OFF() {
    gpio_set_level((gpio_num_t)vbat_power_pin, 0);
}

void board_power_bsp_t::initADC() {
    if (adc_initialized) return;

    adc_cali_curve_fitting_config_t cali_config = {
        .unit_id = BAT_ADC_UNIT,
        .atten = BAT_ADC_ATTEN,
        .bitwidth = BAT_ADC_BITWIDTH,
    };
    esp_err_t ret;
    ret = adc_cali_create_scheme_curve_fitting(&cali_config, &adc_cali_handle);
    if (ret != ESP_OK) {
        log_e("ADC cali create failed: %s", esp_err_to_name(ret));
        return;
    }

    adc_oneshot_unit_init_cfg_t init_config = {
        .unit_id = BAT_ADC_UNIT,
    };
    ret = adc_oneshot_new_unit(&init_config, &adc_handle);
    if (ret != ESP_OK) {
        log_e("ADC unit create failed: %s", esp_err_to_name(ret));
        adc_cali_delete_scheme_curve_fitting(adc_cali_handle);
        adc_cali_handle = nullptr;
        return;
    }

    adc_oneshot_chan_cfg_t chan_config = {
        .atten = BAT_ADC_ATTEN,
        .bitwidth = BAT_ADC_BITWIDTH,
    };
    ret = adc_oneshot_config_channel(adc_handle, BAT_ADC_CHANNEL, &chan_config);
    if (ret != ESP_OK) {
        log_e("ADC channel config failed: %s", esp_err_to_name(ret));
        adc_oneshot_del_unit(adc_handle);
        adc_handle = nullptr;
        adc_cali_delete_scheme_curve_fitting(adc_cali_handle);
        adc_cali_handle = nullptr;
        return;
    }

    adc_initialized = true;
}

// 多次采样取平均（硬件过采样），有效降低单次 ADC 噪声
float board_power_bsp_t::readAverageVoltage() {
    const int SAMPLES = 8;  // 8 次采样取平均
    int64_t sum_raw = 0;
    int valid_samples = 0;

    for (int i = 0; i < SAMPLES; i++) {
        int raw_value = 0;
        esp_err_t err = adc_oneshot_read(adc_handle, BAT_ADC_CHANNEL, &raw_value);
        if (err == ESP_OK) {
            sum_raw += raw_value;
            valid_samples++;
        }
        delay(1);  // 采样间短暂延时，让 ADC 稳定
    }

    if (valid_samples == 0) return lastDisplayVoltage;  // 全部失败，返回上次值

    int avg_raw = (int)(sum_raw / valid_samples);

    int voltage_mv = 0;
    esp_err_t err = adc_cali_raw_to_voltage(adc_cali_handle, avg_raw, &voltage_mv);
    if (err != ESP_OK) {
        voltage_mv = (int)(avg_raw * 3300 / 4096);
    }

    return (voltage_mv / 1000.0f) * BAT_VOLTAGE_DIVIDER;
}

float board_power_bsp_t::filterVoltage(float newVoltage) {
    voltageSum -= voltageBuffer[voltageIndex];
    voltageBuffer[voltageIndex] = newVoltage;
    voltageSum += newVoltage;
    voltageIndex = (voltageIndex + 1) % VOLTAGE_FILTER_SIZE;
    if (voltageCount < VOLTAGE_FILTER_SIZE) voltageCount++;
    return voltageSum / voltageCount;
}

float board_power_bsp_t::smoothDisplayVoltage(float newVoltage) {
    if (lastDisplayVoltage == 0.0f) {
        lastDisplayVoltage = newVoltage;
        return newVoltage;
    }
    
    float diff = newVoltage - lastDisplayVoltage;
    // 步长限制从 0.05V 减小到 0.03V，变化更平滑
    float step = 0.03f;
    if (diff > step) {
        lastDisplayVoltage += step;
    } else if (diff < -step) {
        lastDisplayVoltage -= step;
    } else {
        lastDisplayVoltage = newVoltage;
    }
    return lastDisplayVoltage;
}

float board_power_bsp_t::getBatteryVoltage() {
    initADC();

    // 1. 多次采样取平均，降低单次噪声
    float avg_voltage = readAverageVoltage();
    if (avg_voltage == lastDisplayVoltage) return lastDisplayVoltage;  // 全部采样失败

    // 2. 滑动平均滤波（16 点）
    float filtered = filterVoltage(avg_voltage);
    lastFilteredVoltage = filtered;
    
    // 3. 平滑输出（步长限制 0.03V）
    return smoothDisplayVoltage(filtered);
}

// 锂电池放电曲线查表法，比线性映射准确得多
// 电压 → 剩余电量百分比（针对 3.7V 锂电池，分压比 2.0）
// 数据来源：典型 3.7V 锂电池放电曲线
uint8_t board_power_bsp_t::voltageToPercent(float voltage) {
    // 电压低于 3.1V → 0%（锂电池保护板截止电压约 2.75~3.0V，3.1V 以下已无法正常使用）
    if (voltage <= 3.10f) return 0;
    // 电压高于 4.05V → 100%（充电截止电压）
    if (voltage >= 4.05f) return 100;

    // 查表：电压 → 百分比（典型 3.7V 锂电池放电曲线）
    // 每个条目是 {电压阈值, 对应百分比}
    // 区间内线性插值
    struct { float volt; uint8_t pct; } const table[] = {
        {4.05f, 100},
        {3.95f, 90},
        {3.85f, 75},
        {3.78f, 55},
        {3.70f, 35},
        {3.62f, 20},
        {3.50f, 10},
        {3.30f, 3},
        {3.10f, 0},
    };
    
    const int tableSize = sizeof(table) / sizeof(table[0]);
    
    // 找到所在区间，线性插值
    for (int i = 0; i < tableSize - 1; i++) {
        if (voltage <= table[i].volt && voltage > table[i + 1].volt) {
            float range = table[i].volt - table[i + 1].volt;
            float offset = voltage - table[i + 1].volt;
            uint8_t pctRange = table[i].pct - table[i + 1].pct;
            return table[i + 1].pct + (uint8_t)(offset * pctRange / range);
        }
    }
    
    // 低于表底
    return 0;
}

uint8_t board_power_bsp_t::getBatteryPercent() {
    float voltage = getBatteryVoltage();
    uint8_t percent = voltageToPercent(voltage);
    
    // 防抖策略：百分比变化 ≥ 3% 才更新显示
    // 同时限制更新频率（由外部 BATTERY_UPDATE_INTERVAL = 30s 控制）
    // 这样既避免了 EPD 频繁刷新，又防止了百分比来回跳变
    if (lastDisplayPercentStable == 255) {
        // 首次初始化
        lastDisplayPercentStable = percent;
        lastDisplayPercent = percent;
    } else {
        lastDisplayPercent = percent;
        // 变化 ≥ 3% 才输出，否则保持上次稳定值
        int diff = (int)percent - (int)lastDisplayPercentStable;
        if (diff >= 3) {
            lastDisplayPercentStable = percent;
        } else if (diff <= -3) {
            lastDisplayPercentStable = percent;
        }
    }
    
    return lastDisplayPercentStable;
}

void board_power_bsp_t::EnableDeepLowPowerMode() {
    
    POWER_EPD_OFF();
    POWER_Audio_OFF();
    VBAT_POWER_OFF();

    // 注意：仅使用 BUTTON_PWR (GPIO18) 作为唤醒源
    // BUTTON_BOOT (GPIO0) 是 strapping 引脚，Deep Sleep 唤醒时若被拉低会导致芯片进入下载模式
    // 因此不能用作 Deep Sleep 唤醒源
    const uint64_t ext_wakeup_mask = (1ULL << BUTTON_PWR);
    esp_sleep_enable_ext1_wakeup_io(ext_wakeup_mask, ESP_EXT1_WAKEUP_ANY_LOW);
    esp_sleep_pd_config(ESP_PD_DOMAIN_MAX, ESP_PD_OPTION_AUTO);

    // 保持唤醒引脚的 INPUT_PULLUP 状态，防止 Deep Sleep 期间引脚浮空导致无法唤醒
    rtc_gpio_init((gpio_num_t)BUTTON_PWR);
    rtc_gpio_set_direction((gpio_num_t)BUTTON_PWR, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pullup_en((gpio_num_t)BUTTON_PWR);
    rtc_gpio_pulldown_dis((gpio_num_t)BUTTON_PWR);
    rtc_gpio_hold_en((gpio_num_t)BUTTON_PWR);

    esp_deep_sleep_start();
}

void board_power_bsp_t::EnterDeepSleepKeepDisplay() {
    // 不清屏关机：关 EPD 电源（EPD 双稳态，断电后画面保持）
    // 关音频和 VBAT 检测以省电
    POWER_EPD_OFF();
    POWER_Audio_OFF();
    VBAT_POWER_OFF();

    // 配置 PWR 按键唤醒（Deep Sleep 只能从 RTC GPIO 唤醒）
    // BUTTON_PWR 必须连接在 RTC GPIO 上
    const uint64_t ext_wakeup_mask = (1ULL << BUTTON_PWR);
    esp_sleep_enable_ext1_wakeup_io(ext_wakeup_mask, ESP_EXT1_WAKEUP_ANY_LOW);
    esp_sleep_pd_config(ESP_PD_DOMAIN_MAX, ESP_PD_OPTION_AUTO);

    // 保持唤醒引脚的 INPUT_PULLUP 状态，防止 Deep Sleep 期间引脚浮空导致无法唤醒
    rtc_gpio_init((gpio_num_t)BUTTON_PWR);
    rtc_gpio_set_direction((gpio_num_t)BUTTON_PWR, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pullup_en((gpio_num_t)BUTTON_PWR);
    rtc_gpio_pulldown_dis((gpio_num_t)BUTTON_PWR);
    rtc_gpio_hold_en((gpio_num_t)BUTTON_PWR);

    esp_deep_sleep_start();
}

void board_power_bsp_t::EnterLowPowerMode() {
    // 锁屏低功耗：CPU 降至 20MHz + WFI，不做任何 sleep
    // 保持主循环运行以检测按键（OneButton 库依赖 tick()）
    setCpuFrequencyMhz(20);
}