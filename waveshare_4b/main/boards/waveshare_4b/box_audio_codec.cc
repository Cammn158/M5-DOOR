#include "box_audio_codec.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iterator>

#include "board_config.h"
#include "speaker_sound.h"
#include "driver/i2s_std.h"
#include "driver/i2s_tdm.h"
#include "es7210_adc.h"
#include "es8311_codec.h"
#include "esp_attr.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace {

constexpr const char* TAG = "ws4b_audio";
constexpr float kPi = 3.14159265358979323846f;

// 160000 samples @ 16kHz = 10.0 seconds of jitter/burst buffer in PSRAM
constexpr size_t kRingCapacity = 160000;
constexpr size_t kPrebufferSamples = 4800;    // 300ms pre-buffer absorbs Wi-Fi/TLS jitter
constexpr int64_t kShortClipPrebufMs = 180;   // Flush short <300ms TTS clips promptly
constexpr size_t kOutChunkSamples = 240;      // 15ms per DMA write (exact divisor of 960 Opus frame)
constexpr size_t kFadeSamples = 240;          // 15ms fade-in/out eliminates pops

struct ChimeReq {
    bool is_tone;
    ChimeType chime;
    uint16_t freq_hz;
    uint32_t duration_ms;
};

i2s_chan_handle_t s_tx_chan = nullptr;
i2s_chan_handle_t s_rx_chan = nullptr;
const audio_codec_data_if_t* s_data_if = nullptr;
const audio_codec_ctrl_if_t* s_out_ctrl_if = nullptr;
const audio_codec_ctrl_if_t* s_in_ctrl_if = nullptr;
const audio_codec_gpio_if_t* s_gpio_if = nullptr;
const audio_codec_if_t* s_out_codec_if = nullptr;
const audio_codec_if_t* s_in_codec_if = nullptr;
esp_codec_dev_handle_t s_output_dev = nullptr;
esp_codec_dev_handle_t s_input_dev = nullptr;

bool s_initialized = false;
uint8_t s_volume = AUDIO_DEFAULT_VOLUME;

SemaphoreHandle_t s_ring_mtx = nullptr;
SemaphoreHandle_t s_rx_mtx = nullptr;
QueueHandle_t s_chime_q = nullptr;
TaskHandle_t s_play_task = nullptr;

int16_t* s_ring_buf = nullptr;
size_t s_ring_rd = 0;
size_t s_ring_wr = 0;
size_t s_ring_count = 0;
bool s_prebuffering = true;

std::atomic<uint8_t> s_playback_level{0};
SpeakerSound s_sound;                  // only for the playback task
std::atomic<float> s_ceiling{32000};  // see set_ceiling()

// Half volume is already well audible across a room; the codec's own straight line from -50 dB is not.
constexpr esp_codec_dev_vol_map_t kVolumeCurve[] = {{0, -50}, {30, -24}, {60, -11}, {100, 0}};
constexpr float kDacGainDb = 3.6f;  // hw_gain below: 5 V / 3.3 V

float volume_db(int percent) {
    for (size_t i = 1; i < std::size(kVolumeCurve); ++i) {
        const auto &a = kVolumeCurve[i - 1], &b = kVolumeCurve[i];
        if (percent <= b.vol) return a.db_value + (b.db_value - a.db_value) * (percent - a.vol) / (b.vol - a.vol);
    }
    return 0;
}
std::atomic<bool> s_is_playing{false};
std::atomic<bool> s_flush_req{false};
std::atomic<bool> s_background{false};  // music: chimes may cut in

void update_ceiling() {
    s_ceiling.store(32000 * std::min(1.0f, std::pow(10.0f, -(volume_db(s_volume) + kDacGainDb) / 20)));
}

size_t ring_write_locked(const int16_t* src, size_t n) {
    size_t free_space = kRingCapacity - s_ring_count;
    size_t to_write = std::min(n, free_space);
    if (to_write == 0) return 0;
    size_t first = std::min(to_write, kRingCapacity - s_ring_wr);
    std::memcpy(s_ring_buf + s_ring_wr, src, first * sizeof(int16_t));
    size_t rem = to_write - first;
    if (rem > 0) {
        std::memcpy(s_ring_buf, src + first, rem * sizeof(int16_t));
    }
    s_ring_wr = (s_ring_wr + to_write) % kRingCapacity;
    s_ring_count += to_write;
    return to_write;
}

size_t ring_read_locked(int16_t* dst, size_t n) {
    size_t to_read = std::min(n, s_ring_count);
    if (to_read == 0) return 0;
    size_t first = std::min(to_read, kRingCapacity - s_ring_rd);
    std::memcpy(dst, s_ring_buf + s_ring_rd, first * sizeof(int16_t));
    size_t rem = to_read - first;
    if (rem > 0) {
        std::memcpy(dst + first, s_ring_buf, rem * sizeof(int16_t));
    }
    s_ring_rd = (s_ring_rd + to_read) % kRingCapacity;
    s_ring_count -= to_read;
    return to_read;
}

void update_level_from_pcm(const int16_t* buf, size_t samples) {
    if (samples == 0) {
        s_playback_level.store(0);
        return;
    }
    uint64_t sum_sq = 0;
    for (size_t i = 0; i < samples; ++i) {
        int32_t v = buf[i];
        sum_sq += static_cast<uint64_t>(v * v);
    }
    float rms = std::sqrt(static_cast<float>(sum_sq) / static_cast<float>(samples));
    int lvl = static_cast<int>((rms / 9000.0f) * 100.0f);
    if (lvl > 100) lvl = 100;
    if (lvl < 0) lvl = 0;
    // Smooth attack/decay
    uint8_t prev = s_playback_level.load();
    uint8_t next = static_cast<uint8_t>((prev * 2 + lvl * 3) / 5);
    s_playback_level.store(next);
}

void write_out_chunk(const int16_t* buf, size_t samples) {
    if (!s_output_dev || samples == 0) return;
    esp_codec_dev_write(s_output_dev, const_cast<int16_t*>(buf), static_cast<int>(samples * sizeof(int16_t)));
}

void play_note_direct(uint16_t freq_hz, uint32_t duration_ms, float peak_amp) {
    if (duration_ms == 0 || !s_output_dev) return;
    const size_t total = (static_cast<size_t>(AUDIO_SAMPLE_RATE_HZ) * duration_ms) / 1000U;
    if (total == 0) return;
    const size_t attack = std::min<size_t>(total / 4U, (AUDIO_SAMPLE_RATE_HZ * 6U) / 1000U);
    const size_t release = std::min<size_t>(total / 2U, (AUDIO_SAMPLE_RATE_HZ * 16U) / 1000U);

    int16_t chunk[kOutChunkSamples];
    float phase = 0.0f;
    const float step = (2.0f * kPi * static_cast<float>(freq_hz)) / static_cast<float>(AUDIO_SAMPLE_RATE_HZ);

    size_t idx = 0;
    while (idx < total) {
        size_t n = std::min(kOutChunkSamples, total - idx);
        for (size_t i = 0; i < n; ++i) {
            size_t pos = idx + i;
            float env = 1.0f;
            if (attack > 0 && pos < attack) {
                env = static_cast<float>(pos) / static_cast<float>(attack);
            } else if (release > 0 && pos >= (total - release)) {
                env = static_cast<float>(total - pos) / static_cast<float>(release);
            }
            float s = (freq_hz == 0) ? 0.0f : (std::sinf(phase) * peak_amp * env * 28000.0f);
            chunk[i] = static_cast<int16_t>(std::clamp(s, -32768.0f, 32767.0f));
            phase += step;
            if (phase >= 2.0f * kPi) phase -= 2.0f * kPi;
        }
        write_out_chunk(chunk, n);
        idx += n;
    }
}

void execute_chime(const ChimeReq& req) {
    s_is_playing.store(true);
    if (req.is_tone) {
        play_note_direct(req.freq_hz, req.duration_ms, 0.50f);
        play_note_direct(0, 20, 0.0f);
    } else {
        switch (req.chime) {
            case ChimeType::WakeWord:
                play_note_direct(587, 65, 0.48f);   // D5
                play_note_direct(880, 95, 0.55f);   // A5
                break;
            case ChimeType::TouchHold:
                play_note_direct(660, 45, 0.45f);
                play_note_direct(880, 70, 0.50f);
                break;
            case ChimeType::Doorbell:
                play_note_direct(784, 190, 0.65f);  // G5
                play_note_direct(0, 25, 0.0f);
                play_note_direct(659, 320, 0.60f);  // E5
                break;
            case ChimeType::UnlockOk:
                play_note_direct(523, 75, 0.55f);   // C5
                play_note_direct(659, 75, 0.55f);   // E5
                play_note_direct(784, 155, 0.60f);  // G5
                break;
            case ChimeType::AccessDenied:
                play_note_direct(311, 120, 0.60f);
                play_note_direct(0, 40, 0.0f);
                play_note_direct(233, 190, 0.60f);
                break;
        }
        play_note_direct(0, 25, 0.0f);
    }
    s_playback_level.store(0);
    s_is_playing.store(false);
}

void audio_playback_task(void* /*arg*/) {
    int16_t chunk[kOutChunkSamples];
    int16_t zeros[kOutChunkSamples] = {};
    bool was_streaming = false;
    int idle_silence_chunks = 0;
    int64_t prebuf_wait_start_ms = 0;

    while (true) {
        if (s_flush_req.exchange(false)) {
            xSemaphoreTake(s_ring_mtx, portMAX_DELAY);
            s_ring_rd = s_ring_wr = s_ring_count = 0;
            s_prebuffering = true;
            xSemaphoreGive(s_ring_mtx);
            prebuf_wait_start_ms = 0;
            if (was_streaming) {
                write_out_chunk(zeros, kOutChunkSamples);
                was_streaming = false;
            }
            s_playback_level.store(0);
            s_is_playing.store(false);
        }

        // Handle queued chimes promptly when not actively streaming TTS (or between chunks)
        ChimeReq creq{};
        if ((!was_streaming || s_background.load()) && s_chime_q && xQueueReceive(s_chime_q, &creq, 0) == pdTRUE) {
            execute_chime(creq);
            was_streaming = false;  // the music fades back in
            continue;
        }

        size_t got = 0;
        xSemaphoreTake(s_ring_mtx, portMAX_DELAY);
        if (s_prebuffering) {
            if (s_ring_count >= kPrebufferSamples) {
                s_prebuffering = false;
                prebuf_wait_start_ms = 0;
            } else if (s_ring_count > 0) {
                int64_t now_ms = esp_timer_get_time() / 1000LL;
                if (prebuf_wait_start_ms == 0) {
                    prebuf_wait_start_ms = now_ms;
                } else if ((now_ms - prebuf_wait_start_ms) >= kShortClipPrebufMs) {
                    s_prebuffering = false;
                    prebuf_wait_start_ms = 0;
                }
            } else {
                prebuf_wait_start_ms = 0;
            }
        }
        if (!s_prebuffering && s_ring_count > 0) {
            got = ring_read_locked(chunk, kOutChunkSamples);
        }
        xSemaphoreGive(s_ring_mtx);

        if (got > 0) {
            if (!was_streaming) s_sound.reset();
            s_sound.set_ceiling(s_ceiling.load());
            s_sound.process(chunk, got);
            if (!was_streaming) {
                // Smooth 16ms fade-in to eliminate click/pop
                size_t fn = std::min(got, kFadeSamples);
                for (size_t i = 0; i < fn; ++i) {
                    chunk[i] = static_cast<int16_t>((static_cast<int32_t>(chunk[i]) * static_cast<int32_t>(i)) / static_cast<int32_t>(fn));
                }
                was_streaming = true;
            }
            if (got < kOutChunkSamples) {
                // Fade out partial tail + pad silence
                for (size_t i = 0; i < got; ++i) {
                    chunk[i] = static_cast<int16_t>((static_cast<int32_t>(chunk[i]) * static_cast<int32_t>(got - i)) / static_cast<int32_t>(got));
                }
                std::memset(chunk + got, 0, (kOutChunkSamples - got) * sizeof(int16_t));
            }
            idle_silence_chunks = 0;
            s_is_playing.store(true);
            update_level_from_pcm(chunk, got);
            write_out_chunk(chunk, kOutChunkSamples);
        } else if (was_streaming) {
            // Brief underrun grace window (10 chunks = 150ms) emits clean silence before re-arming prebuffer
            write_out_chunk(zeros, kOutChunkSamples);
            s_playback_level.store(0);
            if (++idle_silence_chunks >= 10) {
                was_streaming = false;
                s_is_playing.store(false);
                prebuf_wait_start_ms = 0;
                xSemaphoreTake(s_ring_mtx, portMAX_DELAY);
                if (s_ring_count == 0) {
                    s_prebuffering = true;
                }
                xSemaphoreGive(s_ring_mtx);
            }
        } else {
            // Check chime queue with short wait
            if (s_chime_q && xQueueReceive(s_chime_q, &creq, pdMS_TO_TICKS(15)) == pdTRUE) {
                execute_chime(creq);
            } else {
                vTaskDelay(pdMS_TO_TICKS(5));
            }
        }
    }
}

}  // namespace

esp_err_t ws4b_audio_init(i2c_master_bus_handle_t i2c_bus) {
    if (s_initialized) return ESP_OK;
    if (!i2c_bus) return ESP_ERR_INVALID_ARG;

    s_ring_mtx = xSemaphoreCreateMutex();
    s_rx_mtx = xSemaphoreCreateMutex();
    s_chime_q = xQueueCreate(6, sizeof(ChimeReq));
    s_ring_buf = static_cast<int16_t*>(
        heap_caps_calloc(kRingCapacity, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_ring_buf) {
        s_ring_buf = static_cast<int16_t*>(calloc(kRingCapacity, sizeof(int16_t)));
    }
    if (!s_ring_mtx || !s_rx_mtx || !s_chime_q || !s_ring_buf) {
        return ESP_ERR_NO_MEM;
    }

    // 1. Create full-duplex I2S0 channels (STD TX for ES8311 + TDM 4-slot RX for ES7210)
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(AUDIO_I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 8;
    chan_cfg.dma_frame_num = 240;
    chan_cfg.auto_clear_after_cb = true;
    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx_chan, &s_rx_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel failed: %s", esp_err_to_name(err));
        return err;
    }

    i2s_std_config_t std_cfg = {};
    std_cfg.clk_cfg.sample_rate_hz = AUDIO_SAMPLE_RATE_HZ;
    std_cfg.clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    std_cfg.slot_cfg.data_bit_width = I2S_DATA_BIT_WIDTH_16BIT;
    std_cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO;
    std_cfg.slot_cfg.slot_mode = I2S_SLOT_MODE_STEREO;
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
    std_cfg.slot_cfg.ws_width = I2S_DATA_BIT_WIDTH_16BIT;
    std_cfg.slot_cfg.ws_pol = false;
    std_cfg.slot_cfg.bit_shift = true;
    std_cfg.slot_cfg.left_align = true;
    std_cfg.gpio_cfg.mclk = AUDIO_I2S_GPIO_MCLK;
    std_cfg.gpio_cfg.bclk = AUDIO_I2S_GPIO_BCLK;
    std_cfg.gpio_cfg.ws = AUDIO_I2S_GPIO_WS;
    std_cfg.gpio_cfg.dout = AUDIO_I2S_GPIO_DOUT;
    std_cfg.gpio_cfg.din = I2S_GPIO_UNUSED;

    i2s_tdm_config_t tdm_cfg = {};
    tdm_cfg.clk_cfg.sample_rate_hz = AUDIO_SAMPLE_RATE_HZ;
    tdm_cfg.clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
    tdm_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    tdm_cfg.clk_cfg.bclk_div = 8;
    tdm_cfg.slot_cfg.data_bit_width = I2S_DATA_BIT_WIDTH_16BIT;
    tdm_cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO;
    tdm_cfg.slot_cfg.slot_mode = I2S_SLOT_MODE_STEREO;
    tdm_cfg.slot_cfg.slot_mask = static_cast<i2s_tdm_slot_mask_t>(
        I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3);
    tdm_cfg.slot_cfg.ws_width = I2S_TDM_AUTO_WS_WIDTH;
    tdm_cfg.slot_cfg.ws_pol = false;
    tdm_cfg.slot_cfg.bit_shift = true;
    tdm_cfg.slot_cfg.left_align = false;
    tdm_cfg.slot_cfg.total_slot = I2S_TDM_AUTO_SLOT_NUM;
    tdm_cfg.gpio_cfg.mclk = AUDIO_I2S_GPIO_MCLK;
    tdm_cfg.gpio_cfg.bclk = AUDIO_I2S_GPIO_BCLK;
    tdm_cfg.gpio_cfg.ws = AUDIO_I2S_GPIO_WS;
    tdm_cfg.gpio_cfg.dout = I2S_GPIO_UNUSED;
    tdm_cfg.gpio_cfg.din = AUDIO_I2S_GPIO_DIN;

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_tx_chan, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_init_tdm_mode(s_rx_chan, &tdm_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(s_tx_chan));
    ESP_ERROR_CHECK(i2s_channel_enable(s_rx_chan));

    // 2. Bind esp_codec_dev interfaces for ES8311 (DAC) + ES7210 (4-ch ADC w/ AEC Ref)
    audio_codec_i2s_cfg_t i2s_cfg = {};
    i2s_cfg.port = AUDIO_I2S_PORT;
    i2s_cfg.rx_handle = s_rx_chan;
    i2s_cfg.tx_handle = s_tx_chan;
    s_data_if = audio_codec_new_i2s_data(&i2s_cfg);
    s_gpio_if = audio_codec_new_gpio();

    audio_codec_i2c_cfg_t out_i2c_cfg = {};
    out_i2c_cfg.port = WS4B_I2C_PORT;
    out_i2c_cfg.addr = ES8311_CODEC_DEFAULT_ADDR;
    out_i2c_cfg.bus_handle = i2c_bus;
    s_out_ctrl_if = audio_codec_new_i2c_ctrl(&out_i2c_cfg);

    es8311_codec_cfg_t es8311_cfg = {};
    es8311_cfg.ctrl_if = s_out_ctrl_if;
    es8311_cfg.gpio_if = s_gpio_if;
    es8311_cfg.codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC;
    es8311_cfg.pa_pin = AUDIO_CODEC_PA_PIN;
    es8311_cfg.use_mclk = true;
    es8311_cfg.hw_gain.pa_voltage = 5.0f;
    es8311_cfg.hw_gain.codec_dac_voltage = 3.3f;
    s_out_codec_if = es8311_codec_new(&es8311_cfg);

    esp_codec_dev_cfg_t out_dev_cfg = {};
    out_dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_OUT;
    out_dev_cfg.codec_if = s_out_codec_if;
    out_dev_cfg.data_if = s_data_if;
    s_output_dev = esp_codec_dev_new(&out_dev_cfg);

    audio_codec_i2c_cfg_t in_i2c_cfg = {};
    in_i2c_cfg.port = WS4B_I2C_PORT;
    in_i2c_cfg.addr = ES7210_CODEC_DEFAULT_ADDR;
    in_i2c_cfg.bus_handle = i2c_bus;
    s_in_ctrl_if = audio_codec_new_i2c_ctrl(&in_i2c_cfg);

    es7210_codec_cfg_t es7210_cfg = {};
    es7210_cfg.ctrl_if = s_in_ctrl_if;
    es7210_cfg.mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 | ES7210_SEL_MIC3 | ES7210_SEL_MIC4;
    s_in_codec_if = es7210_codec_new(&es7210_cfg);

    esp_codec_dev_cfg_t in_dev_cfg = {};
    in_dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_IN;
    in_dev_cfg.codec_if = s_in_codec_if;
    in_dev_cfg.data_if = s_data_if;
    s_input_dev = esp_codec_dev_new(&in_dev_cfg);

    // 3. Keep both TX & RX continuously open (true full-duplex, zero mode-switch pop!)
    esp_codec_dev_sample_info_t out_fs = {};
    out_fs.bits_per_sample = 16;
    out_fs.channel = 1;
    out_fs.sample_rate = AUDIO_SAMPLE_RATE_HZ;
    ESP_ERROR_CHECK(esp_codec_dev_open(s_output_dev, &out_fs));
    esp_codec_dev_vol_map_t vol_map[] = {
        {1, -45.0f},
        {40, -18.0f},
        {80, 2.0f},
        {100, 6.0f},
    };
    esp_codec_dev_vol_curve_t vol_curve = {};
    vol_curve.vol_map = vol_map;
    vol_curve.count = static_cast<int>(sizeof(vol_map) / sizeof(vol_map[0]));
    ESP_ERROR_CHECK(esp_codec_dev_set_vol_curve(s_output_dev, &vol_curve));
    esp_codec_dev_vol_curve_t curve = {const_cast<esp_codec_dev_vol_map_t*>(kVolumeCurve), static_cast<int>(std::size(kVolumeCurve))};
    ESP_ERROR_CHECK(esp_codec_dev_set_vol_curve(s_output_dev, &curve));
    ESP_ERROR_CHECK(esp_codec_dev_set_out_vol(s_output_dev, s_volume));
    update_ceiling();

    esp_codec_dev_sample_info_t in_fs = {};
    in_fs.bits_per_sample = 16;
    in_fs.channel = 4;
    in_fs.channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0) |
                         ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1) |
                         ESP_CODEC_DEV_MAKE_CHANNEL_MASK(2) |
                         ESP_CODEC_DEV_MAKE_CHANNEL_MASK(3);
    in_fs.sample_rate = AUDIO_SAMPLE_RATE_HZ;
    ESP_ERROR_CHECK(esp_codec_dev_open(s_input_dev, &in_fs));
    // Boost MIC1 (channel 0) to 30dB; MIC3 (channel 2) is ES8311 DAC loopback AEC ref
    int rc0 = esp_codec_dev_set_in_channel_gain(s_input_dev, ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0), 30.0f);
    int rc2 = esp_codec_dev_set_in_channel_gain(s_input_dev, ESP_CODEC_DEV_MAKE_CHANNEL_MASK(2), 18.0f);
    ESP_LOGI(TAG, "ES7210 gain set: ch0=30dB(rc=%d) ch2=18dB(rc=%d)", rc0, rc2);

    // 4. Launch dedicated high-priority audio playback task on Core 1 (PSRAM stack frees internal DRAM for WSS TLS)
    xTaskCreatePinnedToCoreWithCaps(audio_playback_task, "audio_out", 4096, nullptr, 6, &s_play_task, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    s_initialized = true;
    ESP_LOGI(TAG, "Full-duplex ES8311+ES7210 audio initialized (16kHz, AEC ref enabled)");
    return ESP_OK;
}

esp_err_t ws4b_audio_set_mode(AudioMode /*mode*/) {
    // Full-duplex hardware stays permanently open on both TX & RX (no teardown pops!)
    return s_initialized ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t ws4b_audio_set_volume(uint8_t percent) {
    if (percent > 100) percent = 100;
    if (percent != s_volume) ESP_LOGI(TAG, "Volume %u %%", percent);
    s_volume = percent;
    update_ceiling();
    if (s_initialized && s_output_dev) {
        return esp_codec_dev_set_out_vol(s_output_dev, s_volume);
    }
    return ESP_OK;
}

esp_err_t ws4b_audio_read_ref_pcm(int16_t* dst, size_t frames, size_t* out_frames, uint32_t timeout_ms) {
    if (!dst || !out_frames) return ESP_ERR_INVALID_ARG;
    *out_frames = 0;
    if (!s_initialized || !s_input_dev) return ESP_ERR_INVALID_STATE;
    if (frames == 0) return ESP_OK;

    if (xSemaphoreTake(s_rx_mtx, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    // ES7210 TDM outputs 4 channels per 16kHz frame: [MIC1, MIC2, MIC3(AEC Ref), MIC4].
    // Reading all 4 slots preserves exact 16kHz blocking cadence (32ms per 512 frames).
    static int16_t* s_tdm_buf = nullptr;
    static size_t s_tdm_cap_frames = 0;
    if (!s_tdm_buf || s_tdm_cap_frames < frames) {
        size_t alloc_frames = std::max<size_t>(frames, 512);
        int16_t* nb = static_cast<int16_t*>(
            heap_caps_malloc(alloc_frames * 4 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!nb) nb = static_cast<int16_t*>(malloc(alloc_frames * 4 * sizeof(int16_t)));
        if (!nb) {
            xSemaphoreGive(s_rx_mtx);
            return ESP_ERR_NO_MEM;
        }
        if (s_tdm_buf) free(s_tdm_buf);
        s_tdm_buf = nb;
        s_tdm_cap_frames = alloc_frames;
    }

    int bytes = static_cast<int>(frames * 4 * sizeof(int16_t));
    int rc = esp_codec_dev_read(s_input_dev, s_tdm_buf, bytes);
    if (rc == ESP_CODEC_DEV_OK) {
        static int32_t s_win_peak[4] = {};
        static int64_t s_last_probe_ms = 0;
        static bool s_baseline_logged = false;
        for (size_t i = 0; i < frames; ++i) {
            for (int ch = 0; ch < 4; ++ch) {
                int32_t v = s_tdm_buf[i * 4 + ch];
                if (v < 0) v = -v;
                if (v > s_win_peak[ch]) s_win_peak[ch] = v;
            }
            dst[i * 2]     = s_tdm_buf[i * 4 + 0];  // MIC1
            dst[i * 2 + 1] = s_tdm_buf[i * 4 + 2];  // ES8311 DAC AEC loopback ref
        }
        int64_t t_ms = esp_timer_get_time() / 1000LL;
        if (s_last_probe_ms == 0) {
            s_last_probe_ms = t_ms;
        } else if ((t_ms - s_last_probe_ms) >= 3000LL) {
            int32_t pmax = std::max(std::max(s_win_peak[0], s_win_peak[1]),
                                    std::max(s_win_peak[2], s_win_peak[3]));
            if (!s_baseline_logged || pmax >= 350) {
                s_baseline_logged = true;
                ESP_LOGI(TAG, "ES7210 raw peak (3s): ch0=%ld ch1=%ld ch2=%ld ch3=%ld",
                         static_cast<long>(s_win_peak[0]), static_cast<long>(s_win_peak[1]),
                         static_cast<long>(s_win_peak[2]), static_cast<long>(s_win_peak[3]));
            }
            s_win_peak[0] = s_win_peak[1] = s_win_peak[2] = s_win_peak[3] = 0;
            s_last_probe_ms = t_ms;
        }
    }
    xSemaphoreGive(s_rx_mtx);
    if (rc != ESP_CODEC_DEV_OK) {
        return ESP_FAIL;
    }
    *out_frames = frames;
    return ESP_OK;
}

esp_err_t ws4b_audio_read_pcm(int16_t* dst, size_t samples, size_t* out_read, uint32_t timeout_ms) {
    if (!dst || !out_read) return ESP_ERR_INVALID_ARG;
    *out_read = 0;
    if (!s_initialized || !s_input_dev) return ESP_ERR_INVALID_STATE;
    if (samples == 0) return ESP_OK;

    // Read 2-ch interleaved [mic, ref] and extract channel 0 (mic)
    EXT_RAM_BSS_ATTR static int16_t s_tmp[1024 * 2];
    size_t done = 0;
    while (done < samples) {
        size_t chunk = std::min<size_t>(1024, samples - done);
        size_t got = 0;
        esp_err_t err = ws4b_audio_read_ref_pcm(s_tmp, chunk, &got, timeout_ms);
        if (err != ESP_OK || got == 0) {
            *out_read = done;
            return (done > 0) ? ESP_OK : err;
        }
        for (size_t i = 0; i < got; ++i) {
            dst[done + i] = s_tmp[i * 2];
        }
        done += got;
    }
    *out_read = done;
    return ESP_OK;
}

esp_err_t ws4b_audio_write_pcm(const int16_t* src, size_t samples, uint32_t timeout_ms) {
    if (!src || !s_initialized || !s_ring_mtx) return ESP_ERR_INVALID_STATE;
    if (samples == 0) return ESP_OK;

    size_t written = 0;
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (written < samples) {
        if (s_flush_req.load()) {
            break;
        }
        xSemaphoreTake(s_ring_mtx, portMAX_DELAY);
        written += ring_write_locked(src + written, samples - written);
        xSemaphoreGive(s_ring_mtx);
        if (written < samples) {
            if (xTaskGetTickCount() >= deadline) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
    return ESP_OK;
}

void ws4b_audio_flush_playback(void) {
    if (!s_initialized) return;
    s_flush_req.store(true);
    if (s_ring_mtx && xSemaphoreTake(s_ring_mtx, pdMS_TO_TICKS(30)) == pdTRUE) {
        s_ring_rd = s_ring_wr = s_ring_count = 0;
        s_prebuffering = true;
        xSemaphoreGive(s_ring_mtx);
    }
    s_playback_level.store(0);
}

esp_err_t ws4b_audio_play_chime(ChimeType chime) {
    if (!s_initialized || !s_chime_q) return ESP_ERR_INVALID_STATE;
    ChimeReq req{};
    req.is_tone = false;
    req.chime = chime;
    // Non-blocking enqueue so HTTP / Door / UI tasks never stall!
    xQueueSend(s_chime_q, &req, 0);
    return ESP_OK;
}

esp_err_t ws4b_audio_play_tone(uint16_t freq_hz, uint32_t duration_ms) {
    if (!s_initialized || !s_chime_q) return ESP_ERR_INVALID_STATE;
    ChimeReq req{};
    req.is_tone = true;
    req.freq_hz = freq_hz;
    req.duration_ms = duration_ms;
    xQueueSend(s_chime_q, &req, 0);
    return ESP_OK;
}

void ws4b_audio_set_background(bool background) { s_background.store(background); }

size_t ws4b_audio_queued_samples(void) {
    if (!s_ring_mtx) return 0;
    xSemaphoreTake(s_ring_mtx, portMAX_DELAY);
    const size_t queued = s_ring_count;
    xSemaphoreGive(s_ring_mtx);
    return queued;
}

uint8_t ws4b_audio_get_playback_level(void) {
    return s_playback_level.load();
}

bool ws4b_audio_is_playing(void) {
    return s_is_playing.load();
}
