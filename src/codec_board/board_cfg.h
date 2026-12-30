#ifndef BOARD_CFG_H
#define BOARD_CFG_H

/*
 * 音频 Codec 板级配置：所有引脚与芯片参数来自顶层唯一硬件配置文件 pins_config.h
 * 修改硬件时只需改 pins_config.h，本文件自动生成 cfg_parse.c 所需的配置文本。
 */
#include "pins_config.h"

const char board_cfg_data[] =
  "# support in, out, in_out type\n"
  "# support i2c_port, i2s_port settings\n"
  "# support pa_gain, i2c_addr setting\n"
  "\n"
  "Board: " BOARD_PROFILE_NAME "\n"
  "i2c: {sda: " BOARD_CFG_STR(I2C_SDA_PIN) ", scl: " BOARD_CFG_STR(I2C_SCL_PIN) "}\n"
  "i2s: {bclk: " BOARD_CFG_STR(AUDIO_I2S_BCLK_PIN) ", ws: " BOARD_CFG_STR(AUDIO_I2S_WS_PIN)
  ", dout: " BOARD_CFG_STR(AUDIO_I2S_DOUT_PIN) ", din: " BOARD_CFG_STR(AUDIO_I2S_DIN_PIN)
  ", mclk: " BOARD_CFG_STR(AUDIO_I2S_MCLK_PIN) "}\n"
  "in_out: {codec: " AUDIO_CODEC_CHIP ", pa: " BOARD_CFG_STR(AUDIO_PA_PIN)
  ", use_mclk: " BOARD_CFG_STR(AUDIO_USE_MCLK) ", pa_gain:" BOARD_CFG_STR(AUDIO_PA_GAIN) "}\n"
;
const char *board_cfg_start = board_cfg_data;
const char *board_cfg_end = board_cfg_data + sizeof(board_cfg_data) - 1;  // -1去掉末尾\0

#endif
