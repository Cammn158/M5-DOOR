#pragma once
#include <cstddef>
#include <cstdint>
#include "esp_err.h"
esp_err_t board_audio_write_pcm(const int16_t* src, size_t samples, uint32_t timeout_ms);
void board_audio_flush_playback();
bool board_audio_is_playing();
size_t board_audio_queued_samples();
void board_audio_set_background(bool background);
struct tm;
esp_err_t board_rtc_get(struct tm* out);
esp_err_t board_audio_set_volume(uint8_t percent);
esp_err_t board_audio_play_tone(uint16_t freq_hz, uint32_t duration_ms);
