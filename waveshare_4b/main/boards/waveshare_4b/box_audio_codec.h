#pragma once

#include <stddef.h>
#include <stdint.h>

#include "board_hal.h"
#include "driver/i2c_master.h"
#include "esp_err.h"

esp_err_t ws4b_audio_init(i2c_master_bus_handle_t i2c_bus);
esp_err_t ws4b_audio_set_mode(AudioMode mode);
esp_err_t ws4b_audio_set_volume(uint8_t percent);
esp_err_t ws4b_audio_read_pcm(int16_t* dst, size_t samples, size_t* out_read, uint32_t timeout_ms);
esp_err_t ws4b_audio_read_ref_pcm(int16_t* dst, size_t frames, size_t* out_frames, uint32_t timeout_ms);
esp_err_t ws4b_audio_write_pcm(const int16_t* src, size_t samples, uint32_t timeout_ms);
void ws4b_audio_flush_playback(void);
esp_err_t ws4b_audio_play_chime(ChimeType chime);
esp_err_t ws4b_audio_play_tone(uint16_t freq_hz, uint32_t duration_ms);
uint8_t ws4b_audio_get_playback_level(void);
size_t ws4b_audio_queued_samples(void);
void ws4b_audio_set_background(bool background);
bool ws4b_audio_is_playing(void);
