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
    const uint8_t epd_active_level;
    const uint8_t audio_active_level;
    const uint8_t vbat_active_level;

    adc_oneshot_unit_handle_t adc_handle;
    adc_cali_handle_t adc_cali_handle;

    bool hasDisplayPercent;
    uint8_t displayPercent;

    void initADC();
    bool readAverageVoltage(float &outVoltage);
    uint8_t voltageToPercent(float voltage); // 锂电池放电曲线百分比

public:
    board_power_bsp_t(uint8_t _epd_power_pin, uint8_t _audio_power_pin, uint8_t _vbat_power_pin,
                      uint8_t _epd_active_level = 0, uint8_t _audio_active_level = 0,
                      uint8_t _vbat_active_level = 1);
    ~board_power_bsp_t();

    void POWER_EPD_ON();
    void POWER_EPD_OFF();
    void POWER_Audio_ON();
    void POWER_Audio_OFF();
    void VBAT_POWER_ON();
    void VBAT_POWER_OFF();

    bool getBatteryVoltage(float &outVoltage);
    bool getBatteryPercent(uint8_t &outPercent);

    void EnableDeepLowPowerMode();
    void EnterLowPowerMode();
};

#endif
