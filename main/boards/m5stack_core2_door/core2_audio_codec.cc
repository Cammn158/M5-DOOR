#include "core2_audio_codec.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "axp192_pmic.h"
#include "board_config.h"
#include "driver/gpio.h"
#include "driver/i2s_pdm.h"
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace {

constexpr char kTag[] = "core2_audio";
constexpr float kPi = 3.14159265358979323846f;
constexpr size_t kChunkSamples = 256;

SemaphoreHandle_t s_mutex = nullptr;
bool s_initialized = false;
AudioMode s_mode = AudioMode::Idle;
uint8_t s_volume = AUDIO_DEFAULT_VOLUME;

i2s_chan_handle_t s_tx_chan = nullptr;
i2s_chan_handle_t s_rx_chan = nullptr;

int16_t scale_sample(int16_t sample, uint8_t vol_percent) {
    if (vol_percent == 0) return 0;
    if (vol_percent >= 100) return sample;
    // Quadratic perceptual volume curve in integer math
    int32_t gain_q16 = (static_cast<int32_t>(vol_percent) * static_cast<int32_t>(vol_percent) * 65536) / 10000;
    int32_t scaled = (static_cast<int32_t>(sample) * gain_q16) >> 16;
    if (scaled > 32767) scaled = 32767;
    if (scaled < -32768) scaled = -32768;
    return static_cast<int16_t>(scaled);
}

void teardown_active_channel_locked(void) {
    if (s_tx_chan != nullptr) {
        axp192_set_spk_enable(false);
        i2s_channel_disable(s_tx_chan);
        i2s_del_channel(s_tx_chan);
        s_tx_chan = nullptr;
        gpio_reset_pin(AUDIO_SHARED_CLK_GPIO);
    }
    if (s_rx_chan != nullptr) {
        i2s_channel_disable(s_rx_chan);
        i2s_del_channel(s_rx_chan);
        s_rx_chan = nullptr;
        gpio_reset_pin(AUDIO_SHARED_CLK_GPIO);
    }
    s_mode = AudioMode::Idle;
}

esp_err_t init_tx_speaker_locked(void) {
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(AUDIO_I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx_chan, nullptr);
    if (err != ESP_OK) {
        s_tx_chan = nullptr;
        return err;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = AUDIO_I2S_BCLK_GPIO,
            .ws = AUDIO_SHARED_CLK_GPIO,
            .dout = AUDIO_I2S_DOUT_GPIO,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;

    err = i2s_channel_init_std_mode(s_tx_chan, &std_cfg);
    if (err != ESP_OK) {
        i2s_del_channel(s_tx_chan);
        s_tx_chan = nullptr;
        return err;
    }

    err = i2s_channel_enable(s_tx_chan);
    if (err != ESP_OK) {
        i2s_del_channel(s_tx_chan);
        s_tx_chan = nullptr;
        return err;
    }

    axp192_set_spk_enable(true);
    s_mode = AudioMode::TxSpeaker;
    return ESP_OK;
}

esp_err_t init_rx_mic_locked(void) {
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(AUDIO_I2S_PORT, I2S_ROLE_MASTER);
    esp_err_t err = i2s_new_channel(&chan_cfg, nullptr, &s_rx_chan);
    if (err != ESP_OK) {
        s_rx_chan = nullptr;
        return err;
    }

    i2s_pdm_rx_config_t pdm_cfg = {
        .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE_HZ),
        .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .clk = AUDIO_SHARED_CLK_GPIO,
            .din = AUDIO_PDM_DATA_GPIO,
            .invert_flags = {
                .clk_inv = false,
            },
        },
    };

    err = i2s_channel_init_pdm_rx_mode(s_rx_chan, &pdm_cfg);
    if (err != ESP_OK) {
        i2s_del_channel(s_rx_chan);
        s_rx_chan = nullptr;
        return err;
    }

    err = i2s_channel_enable(s_rx_chan);
    if (err != ESP_OK) {
        i2s_del_channel(s_rx_chan);
        s_rx_chan = nullptr;
        return err;
    }

    s_mode = AudioMode::RxMic;
    return ESP_OK;
}

esp_err_t set_mode_locked(AudioMode target) {
    if (s_mode == target) {
        return ESP_OK;
    }
    teardown_active_channel_locked();
    switch (target) {
        case AudioMode::Idle:
            return ESP_OK;
        case AudioMode::RxMic:
            return init_rx_mic_locked();
        case AudioMode::TxSpeaker:
            return init_tx_speaker_locked();
        default:
            return ESP_ERR_INVALID_ARG;
    }
}

esp_err_t write_pcm_locked(const int16_t* src, size_t samples, uint32_t timeout_ms) {
    if (s_tx_chan == nullptr || s_mode != AudioMode::TxSpeaker) {
        return ESP_ERR_INVALID_STATE;
    }
    if (samples == 0) {
        return ESP_OK;
    }

    int16_t buf[kChunkSamples];
    size_t offset = 0;
    TickType_t wait_ticks = (timeout_ms == 0) ? 0 : pdMS_TO_TICKS(timeout_ms);

    while (offset < samples) {
        size_t chunk = std::min(kChunkSamples, samples - offset);
        for (size_t i = 0; i < chunk; ++i) {
            buf[i] = scale_sample(src[offset + i], s_volume);
        }
        size_t bytes_written = 0;
        esp_err_t err = i2s_channel_write(s_tx_chan, buf, chunk * sizeof(int16_t), &bytes_written, wait_ticks);
        if (err != ESP_OK) {
            return err;
        }
        size_t written_samples = bytes_written / sizeof(int16_t);
        if (written_samples == 0) {
            return ESP_ERR_TIMEOUT;
        }
        offset += written_samples;
    }
    return ESP_OK;
}

esp_err_t play_note_locked(uint16_t freq_hz, uint32_t duration_ms, float peak_amp) {
    if (duration_ms == 0) {
        return ESP_OK;
    }
    const size_t total_samples = (static_cast<size_t>(AUDIO_SAMPLE_RATE_HZ) * duration_ms) / 1000U;
    if (total_samples == 0) {
        return ESP_OK;
    }
    const size_t attack_samples = std::min<size_t>(total_samples / 4U, (AUDIO_SAMPLE_RATE_HZ * 6U) / 1000U);
    const size_t release_samples = std::min<size_t>(total_samples / 2U, (AUDIO_SAMPLE_RATE_HZ * 18U) / 1000U);

    int16_t chunk[kChunkSamples];
    float phase = 0.0f;
    const float phase_step = (2.0f * kPi * static_cast<float>(freq_hz)) / static_cast<float>(AUDIO_SAMPLE_RATE_HZ);

    size_t idx = 0;
    while (idx < total_samples) {
        size_t n = std::min(kChunkSamples, total_samples - idx);
        for (size_t i = 0; i < n; ++i) {
            size_t pos = idx + i;
            float env = 1.0f;
            if (attack_samples > 0 && pos < attack_samples) {
                env = static_cast<float>(pos) / static_cast<float>(attack_samples);
            } else if (release_samples > 0 && pos >= (total_samples - release_samples)) {
                env = static_cast<float>(total_samples - pos) / static_cast<float>(release_samples);
            }
            float s = (freq_hz == 0) ? 0.0f : (std::sinf(phase) * peak_amp * env * 32767.0f);
            if (s > 32767.0f) s = 32767.0f;
            if (s < -32768.0f) s = -32768.0f;
            chunk[i] = static_cast<int16_t>(s);
            phase += phase_step;
            if (phase >= 2.0f * kPi) {
                phase -= 2.0f * kPi;
            }
        }
        esp_err_t err = write_pcm_locked(chunk, n, 500);
        if (err != ESP_OK) {
            return err;
        }
        idx += n;
    }
    return ESP_OK;
}

esp_err_t play_silence_locked(uint32_t duration_ms) {
    return play_note_locked(0, duration_ms, 0.0f);
}

}  // namespace

esp_err_t core2_audio_init(void) {
    if (s_initialized) {
        return ESP_OK;
    }
    if (s_mutex == nullptr) {
        s_mutex = xSemaphoreCreateMutex();
        if (s_mutex == nullptr) {
            return ESP_ERR_NO_MEM;
        }
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    teardown_active_channel_locked();
    s_volume = AUDIO_DEFAULT_VOLUME;
    s_initialized = true;
    xSemaphoreGive(s_mutex);
    ESP_LOGI(kTag, "Half-duplex audio codec initialized (GPIO 0 shared, Idle)");
    return ESP_OK;
}

esp_err_t core2_audio_set_mode(AudioMode mode) {
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = set_mode_locked(mode);
    xSemaphoreGive(s_mutex);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to switch audio mode %d: %s", static_cast<int>(mode), esp_err_to_name(err));
    }
    return err;
}

AudioMode core2_audio_get_mode(void) {
    return s_mode;
}

esp_err_t core2_audio_set_volume(uint8_t percent) {
    if (percent > 100) percent = 100;
    if (s_mutex != nullptr) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_volume = percent;
        xSemaphoreGive(s_mutex);
    } else {
        s_volume = percent;
    }
    return ESP_OK;
}

esp_err_t core2_audio_read_pcm(int16_t* dst, size_t samples, size_t* out_read, uint32_t timeout_ms) {
    if (dst == nullptr || out_read == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_read = 0;
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (samples == 0) {
        return ESP_OK;
    }

    TickType_t lock_ticks = (timeout_ms == 0) ? 0 : pdMS_TO_TICKS(timeout_ms);
    if (xSemaphoreTake(s_mutex, lock_ticks) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = ESP_OK;
    if (s_mode != AudioMode::RxMic || s_rx_chan == nullptr) {
        err = ESP_ERR_INVALID_STATE;
    } else {
        size_t bytes_read = 0;
        err = i2s_channel_read(s_rx_chan, dst, samples * sizeof(int16_t), &bytes_read, lock_ticks);
        *out_read = bytes_read / sizeof(int16_t);
    }
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t core2_audio_write_pcm(const int16_t* src, size_t samples, uint32_t timeout_ms) {
    if (src == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    TickType_t lock_ticks = (timeout_ms == 0) ? 0 : pdMS_TO_TICKS(timeout_ms);
    if (xSemaphoreTake(s_mutex, lock_ticks) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = write_pcm_locked(src, samples, timeout_ms);
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t core2_audio_play_chime(ChimeType chime) {
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    AudioMode prev_mode = s_mode;
    esp_err_t err = set_mode_locked(AudioMode::TxSpeaker);
    if (err == ESP_OK) {
        switch (chime) {
            case ChimeType::TouchHold:
                err = play_note_locked(660, 45, 0.45f);
                if (err == ESP_OK) err = play_note_locked(880, 70, 0.50f);
                break;

            case ChimeType::Doorbell:
                err = play_note_locked(784, 210, 0.65f);   // G5
                if (err == ESP_OK) err = play_silence_locked(25);
                if (err == ESP_OK) err = play_note_locked(659, 360, 0.60f);  // E5
                break;

            case ChimeType::UnlockOk:
                err = play_note_locked(523, 85, 0.55f);    // C5
                if (err == ESP_OK) err = play_note_locked(659, 85, 0.55f);   // E5
                if (err == ESP_OK) err = play_note_locked(784, 175, 0.60f);  // G5
                break;

            case ChimeType::AccessDenied:
                err = play_note_locked(311, 130, 0.60f);
                if (err == ESP_OK) err = play_silence_locked(45);
                if (err == ESP_OK) err = play_note_locked(233, 210, 0.60f);
                break;

            default:
                err = ESP_ERR_INVALID_ARG;
                break;
        }
        if (err == ESP_OK) {
            play_silence_locked(25);
        }
    }

    // Restore previous half-duplex mode safely (e.g. Idle or RxMic)
    esp_err_t restore_err = set_mode_locked(prev_mode);
    if (err == ESP_OK) {
        err = restore_err;
    }
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t core2_audio_play_tone(uint16_t freq_hz, uint32_t duration_ms) {
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (duration_ms == 0) {
        return ESP_OK;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    AudioMode prev_mode = s_mode;
    esp_err_t err = set_mode_locked(AudioMode::TxSpeaker);
    if (err == ESP_OK) {
        err = play_note_locked(freq_hz, duration_ms, 0.55f);
        if (err == ESP_OK) {
            play_silence_locked(20);
        }
    }
    esp_err_t restore_err = set_mode_locked(prev_mode);
    if (err == ESP_OK) {
        err = restore_err;
    }
    xSemaphoreGive(s_mutex);
    return err;
}
