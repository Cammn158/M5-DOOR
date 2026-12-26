#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum AmbientAudioFlag : uint8_t {
    kAmbientFlagNone = 0,
    kAmbientFlagSpike = 1u << 0,          // Sudden clap / knock / bang
    kAmbientFlagSpeechChatter = 1u << 1,  // Nearby conversation (VAD_SPEECH 1.2..4s)
    kAmbientFlagMusicBeat = 1u << 2,      // Periodic beat rhythm (>= 3 peaks in 2.5s)
    kAmbientFlagLoudNoise = 1u << 3,      // Sustained loud environment (> 6s)
    kAmbientFlagLongSilence = 1u << 4,    // Quiet environment (> 45s)
};

struct AmbientAudioSnapshot {
    uint8_t rms_norm;        // 0..100 normalized loudness above floor
    uint8_t beat_energy;     // 0..100 smoothed rhythmic beat pulse
    uint16_t noise_floor;    // Adaptive noise floor (int16 RMS units)
    bool vad_speech;         // Latest VAD speech state
    uint8_t event_flags;     // Bitmask of AmbientAudioFlag
    uint32_t event_seq;      // Monotonic counter incremented on discrete acoustic events
    int64_t last_sound_ms;   // Last timestamp with sound/VAD above floor
};

// Allocate dedicated PSRAM ring buffer & initialize fixed-point DSP state.
void ambient_audio_init(void);

// Feed AEC-processed (or raw fallback) 16 kHz mono PCM frame from Core 1.
// Zero malloc, < 0.15 ms per 512-sample (32 ms) frame.
void ambient_audio_feed(const int16_t* pcm, size_t samples, bool vad_speech, bool vad_valid);

// Lock-free snapshot read for Core 0 (LVGL screen_eyes).
void ambient_audio_get_snapshot(AmbientAudioSnapshot* out);

// Adjust acoustic sensitivity (1..100, default 55). Lock-free.
void ambient_audio_set_sensitivity(uint8_t sensitivity);

// Suppress emotion classification while Xiaozhi is active (!Idle) or disabled. Lock-free.
void ambient_audio_set_suppressed(bool suppressed);

// Notify user interaction (e.g., screen touch) to reset long-silence timer. Lock-free.
void ambient_audio_notify_activity(void);
