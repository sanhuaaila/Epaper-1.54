#include <stdio.h>
#include "i2c_bsp.h"
#include "pins_config.h"
#include "freertos/FreeRTOS.h"
#include "driver/i2c_master.h"

static i2c_master_bus_handle_t user_i2c_handle = NULL;

bool i2c_master_Init(void)
{
    printf("[I2C] init: SDA=%d SCL=%d\n", I2C_SDA_PIN, I2C_SCL_PIN);

    i2c_master_bus_config_t i2c_bus_config = {};
    i2c_bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
    i2c_bus_config.i2c_port = I2C_PORT;
    i2c_bus_config.scl_io_num = I2C_SCL_PIN;
    i2c_bus_config.sda_io_num = I2C_SDA_PIN;
    i2c_bus_config.glitch_ignore_cnt = I2C_GLITCH_IGNORE_CNT;
    i2c_bus_config.flags.enable_internal_pullup = (I2C_INTERNAL_PULLUP != 0);

    esp_err_t err = i2c_new_master_bus(&i2c_bus_config, &user_i2c_handle);
    if (err != ESP_OK) {
        user_i2c_handle = NULL;
        printf("[I2C] FATAL: init failed: %d\n", (int)err);
        return false;
    }
    printf("[I2C] init: OK handle=%p\n", user_i2c_handle);
    return true;
}
