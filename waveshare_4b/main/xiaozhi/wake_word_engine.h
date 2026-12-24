#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

struct WakeWordCallbacks {
    void (*on_wake_word)(const char* wake_word);
    void (*on_vad_change)(bool speaking);
    // Called continuously with AEC+NS cleaned 16kHz mono PCM chunks
    void (*on_audio_pcm)(const int16_t* pcm, size_t samples);
};

esp_err_t wake_word_engine_init(const WakeWordCallbacks* cbs, bool wake_enabled, bool aec_enabled);
void wake_word_engine_set_enabled(bool wake_enabled, bool aec_enabled);
bool wake_word_engine_is_active(void);
void wake_word_engine_reset_afe(void);
