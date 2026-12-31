#include "audio_bsp.h"
#include "pins_config.h"
#include "src/codec_board/codec_board.h"
#include "src/codec_board/codec_init.h"
#include "src/esp_codec_dev/include/esp_codec_dev.h"
#include <stdio.h>


static esp_codec_dev_handle_t playback = NULL;

bool audio_bsp_init(void) {
    printf("[AUDIO] init: board type %s\n", BOARD_PROFILE_NAME);
    set_codec_board_type(BOARD_PROFILE_NAME);

    codec_init_cfg_t codec_cfg = {
        .in_mode = CODEC_I2S_MODE_STD,
        .out_mode = CODEC_I2S_MODE_STD,
        .in_use_tdm = false,
        .reuse_dev = false,
    };
    printf("[AUDIO] init: calling init_codec\n");
    esp_err_t err = init_codec(&codec_cfg);
    if (err != ESP_OK) {
        printf("[AUDIO] init: init_codec failed (%d)\n", (int)err);
        playback = NULL;
        return false;
    }
    playback = get_playback_handle();
    if (!playback) {
        printf("[AUDIO] init: no playback handle\n");
        return false;
    }
    printf("[AUDIO] init: playback handle=%p\n", playback);
    return true;
}

bool audio_set_volume(uint8_t vol) {
    if (!playback) return false;
    int err = esp_codec_dev_set_out_vol(playback, (float)vol);
    if (err != ESP_CODEC_DEV_OK) {
        printf("[AUDIO] set_volume failed: %d\n", err);
        return false;
    }
    return true;
}

bool audio_play_start(int sample_rate, int channels, int bits_per_sample) {
    printf("[AUDIO] play_start: sr=%d ch=%d bits=%d playback=%p\n", sample_rate, channels, bits_per_sample, playback);
    if (!playback) return false;
    esp_codec_dev_sample_info_t fs = {};
    fs.sample_rate = sample_rate;
    fs.channel = channels;
    fs.bits_per_sample = bits_per_sample;
    esp_codec_dev_close(playback);
    esp_err_t err = esp_codec_dev_open(playback, &fs);
    printf("[AUDIO] play_start: open result=%d (ESP_CODEC_DEV_OK=%d)\n", err, ESP_CODEC_DEV_OK);
    return err == ESP_CODEC_DEV_OK;
}

bool audio_play_write(const void *data, size_t len) {
    if (!playback || len == 0) return false;
    int err = esp_codec_dev_write(playback, (void *)data, len);
    if (err != ESP_CODEC_DEV_OK) {
        printf("[AUDIO] write failed: %d len=%u\n", err, (unsigned)len);
        return false;
    }
    return true;
}

void audio_play_stop(void) {
    printf("[AUDIO] play_stop\n");
    if (!playback) return;
    int err = esp_codec_dev_close(playback);
    if (err != ESP_CODEC_DEV_OK) printf("[AUDIO] close failed: %d\n", err);
}
