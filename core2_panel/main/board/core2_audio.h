#pragma once

#include <cstddef>
#include <cstdint>

#include "board_hal.h"
#include "esp_err.h"

// SPM1423 microphone (PDM) and NS4168 speaker amplifier (I2S). They share the clock wire on GPIO 0, so the Core2 hears
// nothing while it plays: reading gives nothing then, and the microphone comes back when the speaker has nothing left.
esp_err_t core2_audio_init(void);
esp_err_t core2_audio_set_volume(uint8_t percent);
esp_err_t core2_audio_read(int16_t* dst, size_t samples, size_t* out_read, uint32_t timeout_ms);
esp_err_t core2_audio_write(const int16_t* src, size_t samples, uint32_t timeout_ms);
void core2_audio_flush(void);
esp_err_t core2_audio_chime(ChimeType chime);
esp_err_t core2_audio_tone(uint16_t freq_hz, uint32_t duration_ms);
void core2_audio_set_background(bool background);
size_t core2_audio_queued(void);
uint8_t core2_audio_level(void);
bool core2_audio_is_playing(void);

// Intercom: the silent parts of what the other side sends are not played, so that this side can be heard in them.
void core2_audio_set_intercom(bool on);
bool core2_audio_mic_is_open(void);
