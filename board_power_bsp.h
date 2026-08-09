#ifndef BOARD_POWER_BSP_H
#define BOARD_POWER_BSP_H

#include <stdint.h>
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"

class board_power_bsp_t
{
private:
    const uint8_t epd_power_pin;
    const uint8_t audio_power_pin;
    const uint8_t vbat_power_pin;

    adc_oneshot_unit_handle_t adc_handle;
    adc_cali_handle_t adc_cali_handle;
    bool adc_initialized;

    // 多采样 + 滑动平均滤波
    static const int VOLTAGE_FILTER_SIZE = 16;
    float voltageBuffer[VOLTAGE_FILTER_SIZE];
    int voltageIndex;
    float voltageSum;
    int voltageCount;

    float lastFilteredVoltage;    
    float lastDisplayVoltage;     
    uint8_t lastDisplayPercent;   
    uint8_t lastDisplayPercentStable; // 稳定后的百分比（防抖输出）

    void initADC();
    float readAverageVoltage();       // 多次采样取平均
    float filterVoltage(float newVoltage);
    float smoothDisplayVoltage(float newVoltage);
    uint8_t voltageToPercent(float voltage); // 查表法百分比

public:
    board_power_bsp_t(uint8_t _epd_power_pin, uint8_t _audio_power_pin, uint8_t _vbat_power_pin);
    ~board_power_bsp_t();

    void POWER_EPD_ON();
    void POWER_EPD_OFF();
    void POWER_Audio_ON();
    void POWER_Audio_OFF();
    void VBAT_POWER_ON();
    void VBAT_POWER_OFF();

    float getBatteryVoltage();
    uint8_t getBatteryPercent();

    void EnableDeepLowPowerMode();
    void EnterLowPowerMode();
    void EnterDeepSleepKeepDisplay();
};

#endif