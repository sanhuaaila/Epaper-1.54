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
    // 已初始化则跳过：锁屏唤醒后 audioInitialized=false 会再次调用此函数，
    // 重复 i2c_new_master_bus 返回 ESP_ERR_INVALID_STATE（产生错误日志但不影响功能）
    if (user_i2c_handle != NULL) return;

    printf("[I2C] init: SDA=%d SCL=%d\n", I2C_SDA_PIN, I2C_SCL_PIN);

    i2c_master_bus_config_t i2c_bus_config = {};
    i2c_bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
    i2c_bus_config.i2c_port = I2C_PORT;
    i2c_bus_config.scl_io_num = I2C_SCL_PIN;
    i2c_bus_config.sda_io_num = I2C_SDA_PIN;
    i2c_bus_config.glitch_ignore_cnt = 7;
    i2c_bus_config.flags.enable_internal_pullup = true;

    esp_err_t err = i2c_new_master_bus(&i2c_bus_config, &user_i2c_handle);
    if (err != ESP_OK) {
        printf("[I2C] init: FAILED err=%d\n", err);
    } else {
        printf("[I2C] init: OK handle=%p\n", user_i2c_handle);
    }
}
