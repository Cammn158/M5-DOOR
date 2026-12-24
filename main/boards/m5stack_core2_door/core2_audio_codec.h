#pragma once

#include <stddef.h>
#include <stdint.h>

#include "contracts/board_hal.h"
#include "esp_err.h"

esp_err_t core2_audio_init(void);
esp_err_t core2_audio_set_mode(AudioMode mode);
AudioMode core2_audio_get_mode(void);
esp_err_t core2_audio_set_volume(uint8_t percent);
esp_err_t core2_audio_read_pcm(int16_t* dst, size_t samples, size_t* out_read, uint32_t timeout_ms);
esp_err_t core2_audio_write_pcm(const int16_t* src, size_t samples, uint32_t timeout_ms);
esp_err_t core2_audio_play_chime(ChimeType chime);
esp_err_t core2_audio_play_tone(uint16_t freq_hz, uint32_t duration_ms);
