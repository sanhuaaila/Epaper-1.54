#include <stdio.h>
#include "i2c_bsp.h"
#include "freertos/FreeRTOS.h"
#include "driver/i2c_master.h"

#define I2C_PORT        I2C_NUM_0
#define I2C_SDA_PIN     47
#define I2C_SCL_PIN     48

static i2c_master_bus_handle_t user_i2c_handle = NULL;

void i2c_master_Init(void)
{
    printf("[I2C] init: SDA=%d SCL=%d\n", I2C_SDA_PIN, I2C_SCL_PIN);

    i2c_master_bus_config_t i2c_bus_config = {};
    i2c_bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
    i2c_bus_config.i2c_port = I2C_PORT;
    i2c_bus_config.scl_io_num = I2C_SCL_PIN;
    i2c_bus_config.sda_io_num = I2C_SDA_PIN;
    i2c_bus_config.glitch_ignore_cnt = 7;
    i2c_bus_config.flags.enable_internal_pullup = true;

    ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_config, &user_i2c_handle));
    printf("[I2C] init: OK handle=%p\n", user_i2c_handle);
}
