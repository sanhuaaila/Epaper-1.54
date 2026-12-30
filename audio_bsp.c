#include "audio_bsp.h"
#include "pins_config.h"
#include "src/codec_board/codec_board.h"
#include "src/codec_board/codec_init.h"
#include "src/esp_codec_dev/include/esp_codec_dev.h"
#include <stdio.h>
#include <assert.h>

static esp_codec_dev_handle_t playback = NULL;

void audio_bsp_init(void) {
    printf("[AUDIO] init: board type %s\n", BOARD_PROFILE_NAME);
    set_codec_board_type(BOARD_PROFILE_NAME);

    codec_init_cfg_t codec_cfg = {
        .in_mode = CODEC_I2S_MODE_STD,
        .out_mode = CODEC_I2S_MODE_STD,
        .in_use_tdm = false,
        .reuse_dev = false,
    };
    printf("[AUDIO] init: calling init_codec\n");
    ESP_ERROR_CHECK(init_codec(&codec_cfg));
    playback = get_playback_handle();
    assert(playback != NULL);
    printf("[AUDIO] init: playback handle=%p\n", playback);
}

void audio_set_volume(uint8_t vol) {
    if (!playback) return;
    esp_codec_dev_set_out_vol(playback, (float)vol);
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

void audio_play_write(const void *data, size_t len) {
    if (!playback || len == 0) return;
    esp_codec_dev_write(playback, (void *)data, len);
}

void audio_play_stop(void) {
    printf("[AUDIO] play_stop\n");
    if (!playback) return;
    esp_codec_dev_close(playback);
}
