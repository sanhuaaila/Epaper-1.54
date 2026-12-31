#ifndef I2C_BSP_H
#define I2C_BSP_H

#include "driver/i2c_master.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// 返回 true=I2C 总线就绪, false=硬件初始化失败（调用方必须显式报告）
bool i2c_master_Init(void);

#ifdef __cplusplus
}
#endif

#endif // I2C_BSP_H
