#include "game_audio.h"

#include "esp_log.h"

static bool enabled;

esp_err_t game_audio_init(unsigned sample_rate)
{
    ESP_LOGI("game_audio", "Sticky has no game speaker; %u Hz audio is muted",
             sample_rate);
    return ESP_OK;
}

void game_audio_set_enabled(bool value)
{
    enabled = value;
}

void game_audio_set_playing(bool playing)
{
    (void)playing;
}

void game_audio_submit(const int16_t *mono, size_t sample_count)
{
    (void)mono;
    (void)sample_count;
    (void)enabled;
}

void game_audio_shutdown(void)
{
}
