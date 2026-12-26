#include "ambient_audio_observer.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

namespace {

constexpr const char* TAG = "ambient_audio";

// Dedicated RAM budget: 2048 * 2B = 4096 B rolling PCM (128 ms @ 16 kHz) in PSRAM
// + 64 * 2B = 128 B rolling energy history (~2.05 s @ 32 ms/frame).
constexpr size_t kRingSamples = 2048;
constexpr size_t kHistoryFrames = 64;
constexpr uint16_t kMinNoiseFloor = 85;
constexpr uint16_t kMaxNoiseFloor = 4500;
constexpr int64_t kLongSilenceMs = 45000;

int16_t* s_pcm_ring = nullptr;
size_t s_ring_pos = 0;

uint16_t s_energy_hist[kHistoryFrames] = {};
size_t s_hist_pos = 0;
size_t s_hist_count = 0;
uint32_t s_hist_sum = 0;

// Fixed-point DSP state (owned exclusively by Core 1 audio task)
bool s_inited = false;
bool s_floor_seeded = false;
int32_t s_floor_q8 = 160 << 8;
uint16_t s_prev_rms1 = 0;
uint16_t s_prev_rms2 = 0;

int64_t s_spike_hold_until_ms = 0;
int64_t s_speech_start_ms = 0;
int64_t s_speech_last_ms = 0;
bool s_speech_active = false;

int64_t s_loud_start_ms = 0;
int64_t s_loud_last_ms = 0;
bool s_loud_active = false;

int64_t s_beat_ts[4] = {};
uint8_t s_beat_count = 0;
int64_t s_last_beat_ms = 0;
int64_t s_music_hold_until_ms = 0;
uint8_t s_beat_energy = 0;

int64_t s_last_sound_ms = 0;
uint32_t s_event_seq = 0;

// Lock-free cross-core control & seqlock snapshot (Core 1 writer -> Core 0 reader)
std::atomic<uint8_t> s_sensitivity{55};
std::atomic<bool> s_suppressed{false};
std::atomic<int64_t> s_activity_reset_ms{0};

std::atomic<uint32_t> s_snap_seq{0};
AmbientAudioSnapshot s_snap_buf{};

inline int64_t now_ms() { return esp_timer_get_time() / 1000LL; }

uint32_t isqrt32(uint32_t n) {
    if (n == 0) return 0;
    uint32_t x = n;
    uint32_t y = (x + 1U) >> 1;
    while (y < x) {
        x = y;
        y = (x + n / x) >> 1;
    }
    return x;
}

void publish_snapshot(uint8_t rms_norm, uint8_t beat_energy, uint16_t noise_floor,
                      bool vad_speech, uint8_t event_flags, uint32_t event_seq,
                      int64_t last_sound_ms) {
    uint32_t seq = s_snap_seq.load(std::memory_order_relaxed);
    s_snap_seq.store(seq + 1U, std::memory_order_release);
    s_snap_buf.rms_norm = rms_norm;
    s_snap_buf.beat_energy = beat_energy;
    s_snap_buf.noise_floor = noise_floor;
    s_snap_buf.vad_speech = vad_speech;
    s_snap_buf.event_flags = event_flags;
    s_snap_buf.event_seq = event_seq;
    s_snap_buf.last_sound_ms = last_sound_ms;
    s_snap_seq.store(seq + 2U, std::memory_order_release);
}

void reset_detectors(int64_t t_ms) {
    s_spike_hold_until_ms = 0;
    s_speech_active = false;
    s_speech_start_ms = 0;
    s_speech_last_ms = 0;
    s_loud_active = false;
    s_loud_start_ms = 0;
    s_loud_last_ms = 0;
    s_beat_count = 0;
    s_last_beat_ms = 0;
    s_music_hold_until_ms = 0;
    s_beat_energy = 0;
    s_last_sound_ms = t_ms;
}

}  // namespace

void ambient_audio_init(void) {
    if (s_inited) return;
    bool in_psram = true;
    s_pcm_ring = static_cast<int16_t*>(
        heap_caps_calloc(kRingSamples, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_pcm_ring) {
        in_psram = false;
        s_pcm_ring = static_cast<int16_t*>(std::calloc(kRingSamples, sizeof(int16_t)));
    }
    s_ring_pos = 0;
    std::memset(s_energy_hist, 0, sizeof(s_energy_hist));
    s_hist_pos = 0;
    s_hist_count = 0;
    s_hist_sum = 0;
    s_floor_seeded = false;
    s_floor_q8 = 160 << 8;
    s_prev_rms1 = 0;
    s_prev_rms2 = 0;

    const int64_t t_ms = now_ms();
    reset_detectors(t_ms);
    publish_snapshot(0, 0, 160, false, kAmbientFlagNone, 0, t_ms);
    s_inited = true;
    ESP_LOGI(TAG, "Ambient audio observer ready (ring=%u B in %s)",
             static_cast<unsigned>(kRingSamples * sizeof(int16_t)),
             (s_pcm_ring && in_psram) ? "PSRAM" : "SRAM");
}

void ambient_audio_feed(const int16_t* pcm, size_t samples, bool vad_speech, bool vad_valid) {
    if (!pcm || samples == 0) return;
    if (!s_inited) {
        ambient_audio_init();
    }

    const int64_t t_ms = now_ms();

    // Honor any activity reset from Core 0 touch interaction
    int64_t act_ms = s_activity_reset_ms.exchange(0, std::memory_order_relaxed);
    if (act_ms > s_last_sound_ms) {
        s_last_sound_ms = act_ms;
    }

    // 1. Copy into dedicated 4 KB PSRAM rolling ring + compute fixed-point RMS & ZCR
    uint64_t sum_sq = 0;
    uint32_t zcr = 0;
    int16_t prev_s = 0;
    for (size_t i = 0; i < samples; ++i) {
        const int16_t s = pcm[i];
        if (s_pcm_ring) {
            s_pcm_ring[s_ring_pos] = s;
            s_ring_pos = (s_ring_pos + 1U) & (kRingSamples - 1U);
        }
        const int32_t si = static_cast<int32_t>(s);
        sum_sq += static_cast<uint64_t>(si * si);
        if (i > 0 && ((s >= 0) != (prev_s >= 0))) {
            ++zcr;
        }
        prev_s = s;
    }

    const uint32_t mean_sq = static_cast<uint32_t>(sum_sq / static_cast<uint64_t>(samples));
    const uint16_t rms = static_cast<uint16_t>(std::min<uint32_t>(isqrt32(mean_sq), 32767U));

    // Update 2-second rolling energy history
    if (s_hist_count < kHistoryFrames) {
        s_energy_hist[s_hist_pos] = rms;
        s_hist_sum += rms;
        ++s_hist_count;
    } else {
        s_hist_sum -= s_energy_hist[s_hist_pos];
        s_energy_hist[s_hist_pos] = rms;
        s_hist_sum += rms;
    }
    s_hist_pos = (s_hist_pos + 1U) & (kHistoryFrames - 1U);
    const uint16_t avg_2s = static_cast<uint16_t>(s_hist_sum / std::max<size_t>(1, s_hist_count));

    // 2. Adaptive Noise Floor (slow EMA ~8-10s)
    if (!s_floor_seeded) {
        uint16_t init_f = std::clamp<uint16_t>(rms, kMinNoiseFloor, 600U);
        s_floor_q8 = static_cast<int32_t>(init_f) << 8;
        s_floor_seeded = true;
    } else {
        const uint16_t cur_floor = static_cast<uint16_t>(s_floor_q8 >> 8);
        const int32_t target_q8 = static_cast<int32_t>(std::clamp<uint16_t>(rms, kMinNoiseFloor, kMaxNoiseFloor)) << 8;
        if (rms < cur_floor) {
            // Track quieter rooms moderately fast (~2s)
            s_floor_q8 += (target_q8 - s_floor_q8) >> 6;
        } else if (!vad_speech && rms < static_cast<uint32_t>(cur_floor) * 2U) {
            // Track steady fan/AC floor slowly (~8.2s @ 32ms/frame)
            s_floor_q8 += (target_q8 - s_floor_q8) >> 8;
        }
    }
    const uint16_t floor = std::clamp<uint16_t>(static_cast<uint16_t>(s_floor_q8 >> 8),
                                                kMinNoiseFloor, kMaxNoiseFloor);

    // Compute normalized loudness (0..100) above floor
    const int32_t excess = static_cast<int32_t>(rms) - static_cast<int32_t>(floor);
    const uint8_t rms_norm = (excess <= 0)
                                 ? 0U
                                 : static_cast<uint8_t>(std::min<int32_t>(100, (excess * 100) / std::max<int32_t>(floor * 4, 600)));

    // If suppressed (Xiaozhi active or feature disabled), keep noise floor + live mic VU/VAD updated, skip emotion flags
    if (s_suppressed.load(std::memory_order_relaxed)) {
        reset_detectors(t_ms);
        s_prev_rms2 = s_prev_rms1;
        s_prev_rms1 = rms;
        const bool live_vad = vad_valid ? vad_speech : (rms_norm >= 18U && zcr >= 18U && zcr <= 190U);
        publish_snapshot(rms_norm, 0, floor, live_vad, kAmbientFlagNone, s_event_seq, t_ms);
        return;
    }

    // 3. Sensitivity scaling (sens=55 -> ~1.0x; sens=100 -> ~0.58x threshold; sens=1 -> ~1.55x threshold)
    const uint32_t sens = std::clamp<uint32_t>(s_sensitivity.load(std::memory_order_relaxed), 1U, 100U);
    const uint32_t sens_scale_q8 = 395U - (sens * 250U) / 100U;  // ~393..145 (257 @ sens=55)

    const uint32_t spike_thr = std::max<uint32_t>(380U, (static_cast<uint32_t>(floor) * 32U * sens_scale_q8) / 2560U);
    const uint32_t loud_thr = std::max<uint32_t>(320U, (static_cast<uint32_t>(floor) * 22U * sens_scale_q8) / 2560U);
    const uint32_t sound_thr = std::max<uint32_t>(200U, (static_cast<uint32_t>(floor) * 16U * sens_scale_q8) / 2560U);

    // Fallback pseudo-VAD if ESP-SR AFE isn't active
    const bool eff_vad = vad_valid
                             ? vad_speech
                             : (rms > sound_thr && zcr >= 18U && zcr <= 190U);

    if (eff_vad || rms > sound_thr) {
        s_last_sound_ms = t_ms;
    }

    uint8_t flags = kAmbientFlagNone;

    // 4A. Transient Spike (clap / knock / sudden bang: > 3.2x floor & sharp rise within 64 ms)
    const uint16_t ref_prev = std::min(s_prev_rms1, s_prev_rms2);
    const bool sharp_rise = (rms > static_cast<uint32_t>(ref_prev) * 2U + 120U);
    if (rms > spike_thr && sharp_rise) {
        if (t_ms > s_spike_hold_until_ms) {
            ++s_event_seq;
        }
        s_spike_hold_until_ms = t_ms + 320;
    }
    if (t_ms <= s_spike_hold_until_ms) {
        flags |= kAmbientFlagSpike;
    }

    // 4B. Music / Beat Rhythm (>= 3 rhythmic energy peaks in 2.5s)
    const uint32_t beat_thr = std::max<uint32_t>(
        260U,
        std::max<uint32_t>((static_cast<uint32_t>(avg_2s) * 145U) / 100U,
                           (static_cast<uint32_t>(floor) * 18U * sens_scale_q8) / 2560U));
    const bool is_peak = (rms > beat_thr) && (rms > s_prev_rms1 + 60U);
    if (is_peak && (t_ms - s_last_beat_ms) >= 240) {
        const int64_t dt = t_ms - s_last_beat_ms;
        s_last_beat_ms = t_ms;
        if (dt <= 1050) {
            if (s_beat_count < 4) {
                s_beat_ts[s_beat_count++] = t_ms;
            } else {
                s_beat_ts[0] = s_beat_ts[1];
                s_beat_ts[1] = s_beat_ts[2];
                s_beat_ts[2] = s_beat_ts[3];
                s_beat_ts[3] = t_ms;
            }
            if (s_beat_count >= 3 && (s_beat_ts[s_beat_count - 1] - s_beat_ts[s_beat_count - 3]) <= 2500) {
                const int64_t d1 = s_beat_ts[s_beat_count - 1] - s_beat_ts[s_beat_count - 2];
                const int64_t d2 = s_beat_ts[s_beat_count - 2] - s_beat_ts[s_beat_count - 3];
                const int64_t diff = (d1 > d2) ? (d1 - d2) : (d2 - d1);
                if (diff <= 220) {
                    if (t_ms > s_music_hold_until_ms) {
                        ++s_event_seq;
                    }
                    s_music_hold_until_ms = t_ms + 2000;
                    s_beat_energy = static_cast<uint8_t>(std::min<uint32_t>(100U, std::max<uint32_t>(rms_norm, 55U)));
                }
            }
        } else {
            s_beat_ts[0] = t_ms;
            s_beat_count = 1;
        }
    }
    if (t_ms <= s_music_hold_until_ms) {
        flags |= kAmbientFlagMusicBeat;
        s_beat_energy = static_cast<uint8_t>((static_cast<uint32_t>(s_beat_energy) * 88U) / 100U);
    } else {
        s_beat_energy = 0;
    }

    // 4C. Speech Chatter (VAD_SPEECH sustained 1.2s..4.5s without wake word)
    if (eff_vad) {
        if (!s_speech_active) {
            s_speech_active = true;
            s_speech_start_ms = t_ms;
        }
        s_speech_last_ms = t_ms;
    } else if (s_speech_active && (t_ms - s_speech_last_ms) > 380) {
        s_speech_active = false;
    }
    if (s_speech_active) {
        const int64_t dur = t_ms - s_speech_start_ms;
        if (dur >= 1200 && dur <= 4800) {
            flags |= kAmbientFlagSpeechChatter;
        }
    }

    // 4D. Sustained Loud Noise (> 2.2x floor continuously > 6s, not music beat)
    if (rms > loud_thr && !(flags & kAmbientFlagMusicBeat)) {
        if (!s_loud_active) {
            s_loud_active = true;
            s_loud_start_ms = t_ms;
        }
        s_loud_last_ms = t_ms;
    } else if (s_loud_active && (t_ms - s_loud_last_ms) > 450) {
        s_loud_active = false;
    }
    if (s_loud_active && (t_ms - s_loud_start_ms) >= 6000) {
        flags |= kAmbientFlagLoudNoise;
    }

    // 4E. Long Silence (> 45s without VAD or sound above floor)
    if ((t_ms - s_last_sound_ms) >= kLongSilenceMs) {
        flags |= kAmbientFlagLongSilence;
    }

    s_prev_rms2 = s_prev_rms1;
    s_prev_rms1 = rms;

    publish_snapshot(rms_norm, s_beat_energy, floor, eff_vad, flags, s_event_seq, s_last_sound_ms);
}

void ambient_audio_get_snapshot(AmbientAudioSnapshot* out) {
    if (!out) return;
    for (int attempt = 0; attempt < 3; ++attempt) {
        uint32_t seq1 = s_snap_seq.load(std::memory_order_acquire);
        if (seq1 & 1U) continue;
        AmbientAudioSnapshot copy = s_snap_buf;
        uint32_t seq2 = s_snap_seq.load(std::memory_order_acquire);
        if (seq1 == seq2) {
            *out = copy;
            return;
        }
    }
    // Fallback if writer was mid-update on all attempts (extremely rare)
    *out = s_snap_buf;
}

void ambient_audio_set_sensitivity(uint8_t sensitivity) {
    s_sensitivity.store(std::clamp<uint8_t>(sensitivity, 1U, 100U), std::memory_order_relaxed);
}

void ambient_audio_set_suppressed(bool suppressed) {
    s_suppressed.store(suppressed, std::memory_order_relaxed);
}

void ambient_audio_notify_activity(void) {
    s_activity_reset_ms.store(now_ms(), std::memory_order_relaxed);
}
