#ifndef AUDIO_BSP_H
#define AUDIO_BSP_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// 初始化音频硬件（I2S + Codec）
// 返回 true=Codec/I2S 初始化成功, false=失败（不应 abort，调用方退化为无音频）
bool audio_bsp_init(void);

// 设置输出音量 (0-100)
void audio_set_volume(uint8_t vol);

// 开始播放（配置采样率等参数）
// 返回 true=codec 打开成功, false=esp_codec_dev_open 失败
bool audio_play_start(int sample_rate, int channels, int bits_per_sample);

// 写入 PCM 数据
void audio_play_write(const void *data, size_t len);

// 停止播放
void audio_play_stop(void);

#ifdef __cplusplus
}
#endif

#endif // AUDIO_BSP_H
