#include "audio_bsp.h"
#include "src/codec_board/codec_board.h"
#include "src/codec_board/codec_init.h"
#include "src/esp_codec_dev/include/esp_codec_dev.h"
#include <stdio.h>

static esp_codec_dev_handle_t playback = NULL;
static int current_sample_rate = 0;
static int current_channels = 0;
static int current_bits = 0;

void audio_bsp_init(void) {
    printf("[AUDIO] init: board type S3_ePaper_1_54\n");
    set_codec_board_type("S3_ePaper_1_54");

    codec_init_cfg_t codec_cfg = {
        .in_mode = CODEC_I2S_MODE_STD,
        .out_mode = CODEC_I2S_MODE_STD,
        .in_use_tdm = false,
        .reuse_dev = false,
    };
    printf("[AUDIO] init: calling init_codec\n");
    esp_err_t err = init_codec(&codec_cfg);
    if (err != ESP_OK) {
        printf("[AUDIO] init: codec init FAILED err=%d\n", err);
        return;
    }
    playback = get_playback_handle();
    printf("[AUDIO] init: playback handle=%p\n", playback);
}

void audio_play_init(void) {
    printf("[AUDIO] play_init\n");
    if (!playback) {
        printf("[AUDIO] play_init: playback is NULL\n");
        return;
    }
    esp_codec_dev_set_out_vol(playback, 80.0);
    esp_codec_dev_sample_info_t fs = {};
    fs.sample_rate = 16000;
    fs.channel = 2;
    fs.bits_per_sample = 16;
    esp_err_t err = esp_codec_dev_open(playback, &fs);
    printf("[AUDIO] play_init: open result=%d\n", err);
}

void audio_set_volume(uint8_t vol) {
    if (playback) {
        esp_codec_dev_set_out_vol(playback, (float)vol);
    } else {
        printf("[AUDIO] set_volume: playback is NULL\n");
    }
}

bool audio_play_start(int sample_rate, int channels, int bits_per_sample) {
    printf("[AUDIO] play_start: sr=%d ch=%d bits=%d playback=%p\n", sample_rate, channels, bits_per_sample, playback);
    if (!playback) {
        printf("[AUDIO] play_start: playback is NULL, abort\n");
        return false;
    }

    current_sample_rate = sample_rate;
    current_channels = channels;
    current_bits = bits_per_sample;

    esp_codec_dev_sample_info_t fs = {};
    fs.sample_rate = sample_rate;
    fs.channel = channels;
    fs.bits_per_sample = bits_per_sample;
    // 每次都重新打开 codec 以确保 I2S 配置正确
    esp_codec_dev_close(playback);
    esp_err_t err = esp_codec_dev_open(playback, &fs);
    printf("[AUDIO] play_start: open result=%d (ESP_CODEC_DEV_OK=%d)\n", err, ESP_CODEC_DEV_OK);
    if (err != ESP_CODEC_DEV_OK) {
        printf("[AUDIO] play_start: codec open FAILED, aborting playback\n");
        return false;
    }
    return true;
}

void audio_play_write(const void *data, size_t len) {
    if (playback) {
        esp_codec_dev_write(playback, (void *)data, len);
    }
}

void audio_play_stop(void) {
    printf("[AUDIO] play_stop\n");
    // 关闭 codec 以释放 I2S/DMA 资源并降低功耗。
    // 不关闭会导致：codec 保持播放模式持续耗电、I2S DMA 通道不释放、
    // 反复 play/stop 后可能累积资源泄漏。
    // audio_play_start() 中已先 close 再 open，因此此处关闭后重开是安全的。
    if (playback) {
        esp_codec_dev_close(playback);
    }
    current_sample_rate = 0;
    current_channels = 0;
    current_bits = 0;
}
