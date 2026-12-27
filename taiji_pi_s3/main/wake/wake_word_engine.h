#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

struct WakeWordCallbacks {
    void (*on_wake_word)(const char* wake_word);
    void (*on_vad_change)(bool speaking);
    void (*on_audio_pcm)(const int16_t* pcm, size_t samples);
};

struct WakeWordRuntimeConfig {
    bool wake_enabled;
    bool aec_enabled;
    uint8_t wake_mode;        // 0=WakeNet9 preset, 1=MultiNet7 custom EN phrase
    char wake_model[40];      // e.g. "wn9_hiesp", "wn9_nihaoxiaozhi_tts", "wn9_jarvis_tts"
    char wake_phrase[48];     // Sanitized English phrase for MultiNet7 (e.g. "hey lab")
    uint8_t wake_sensitivity; // 1..100 (default 60)
};

esp_err_t wake_word_engine_init(const WakeWordCallbacks* cbs, bool wake_enabled, bool aec_enabled);
void wake_word_engine_set_enabled(bool wake_enabled, bool aec_enabled);
esp_err_t wake_word_engine_apply_config(const WakeWordRuntimeConfig* cfg);
void wake_word_engine_get_active_label(char* out, size_t len);
void wake_word_engine_set_paused(bool paused);
bool wake_word_engine_is_active(void);
void wake_word_engine_reset_afe(void);

// Mic diagnostics since the previous call: peak and RMS (PCM16 units), and whether speech was heard.
void wake_word_engine_mic_stats(int* peak, int* rms, bool* speech);
