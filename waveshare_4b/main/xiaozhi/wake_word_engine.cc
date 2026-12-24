#include "wake_word_engine.h"

#include <atomic>
#include <cstring>

#include "board_hal.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "model_path.h"

namespace {

constexpr const char* TAG = "wake_engine";

WakeWordCallbacks s_cbs = {};
srmodel_list_t* s_models = nullptr;
const esp_afe_sr_iface_t* s_afe_iface = nullptr;
esp_afe_sr_data_t* s_afe_data = nullptr;

std::atomic<bool> s_wake_enabled{true};
std::atomic<bool> s_aec_enabled{true};
std::atomic<bool> s_afe_ready{false};
bool s_started = false;

void afe_feed_task(void* /*arg*/) {
    const int chunk = s_afe_iface->get_feed_chunksize(s_afe_data);
    const int nch = s_afe_iface->get_feed_channel_num(s_afe_data);
    int16_t* buf = static_cast<int16_t*>(
        heap_caps_calloc(static_cast<size_t>(chunk * nch), sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) {
        buf = static_cast<int16_t*>(calloc(static_cast<size_t>(chunk * nch), sizeof(int16_t)));
    }
    ESP_LOGI(TAG, "AFE feed task running (chunk=%d frames, ch=%d)", chunk, nch);

    while (true) {
        size_t got = 0;
        if (nch == 2) {
            if (board_audio_read_ref_pcm(buf, static_cast<size_t>(chunk), &got, 100) == ESP_OK && got == static_cast<size_t>(chunk)) {
                if (!s_aec_enabled.load()) {
                    for (int i = 0; i < chunk; ++i) buf[i * 2 + 1] = 0;
                }
                s_afe_iface->feed(s_afe_data, buf);
            } else {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        } else {
            if (board_audio_read_pcm(buf, static_cast<size_t>(chunk), &got, 100) == ESP_OK && got == static_cast<size_t>(chunk)) {
                s_afe_iface->feed(s_afe_data, buf);
            } else {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
    }
}

void afe_fetch_task(void* /*arg*/) {
    ESP_LOGI(TAG, "AFE fetch task running (WakeNet9 + VAD + AEC)");
    bool prev_vad = false;
    while (true) {
        afe_fetch_result_t* res = s_afe_iface->fetch(s_afe_data);
        if (!res || res->ret_value == ESP_FAIL) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        if (s_wake_enabled.load() && res->wakeup_state == WAKENET_DETECTED) {
            const char* wn_name = "wake_word";
            if (s_models && res->wakenet_model_index > 0) {
                char* m = esp_srmodel_filter(s_models, ESP_WN_PREFIX, nullptr);
                if (m) wn_name = m;
            }
            ESP_LOGI(TAG, "WakeNet9 DETECTED! model=%d word=%d",
                     res->wakenet_model_index, res->wake_word_index);
            if (s_cbs.on_wake_word) {
                s_cbs.on_wake_word(wn_name);
            }
        }

        bool vad_speech = (res->vad_state == VAD_SPEECH);
        if (vad_speech != prev_vad) {
            prev_vad = vad_speech;
            if (s_cbs.on_vad_change) {
                s_cbs.on_vad_change(vad_speech);
            }
        }

        if (s_cbs.on_audio_pcm && res->data && res->data_size > 0) {
            s_cbs.on_audio_pcm(res->data, static_cast<size_t>(res->data_size) / sizeof(int16_t));
        }
    }
}

void fallback_raw_mic_task(void* /*arg*/) {
    ESP_LOGW(TAG, "ESP-SR models not found; running raw mic capture fallback (push-to-talk only)");
    int16_t pcm[512];
    while (true) {
        size_t got = 0;
        if (board_audio_read_pcm(pcm, 512, &got, 100) == ESP_OK && got > 0) {
            if (s_cbs.on_audio_pcm) {
                s_cbs.on_audio_pcm(pcm, got);
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(15));
        }
    }
}

}  // namespace

esp_err_t wake_word_engine_init(const WakeWordCallbacks* cbs, bool wake_enabled, bool aec_enabled) {
    if (s_started) {
        wake_word_engine_set_enabled(wake_enabled, aec_enabled);
        return ESP_OK;
    }
    if (cbs) s_cbs = *cbs;
    s_wake_enabled.store(wake_enabled);
    s_aec_enabled.store(aec_enabled);

    s_models = esp_srmodel_init("model");
    if (s_models && s_models->num > 0) {
        char* wn_model = esp_srmodel_filter(s_models, ESP_WN_PREFIX, nullptr);
        ESP_LOGI(TAG, "Loaded %d ESP-SR models from 'model' partition (WakeNet: %s)",
                 s_models->num, wn_model ? wn_model : "none");

        // "MR" = 1 Microphone channel + 1 Playback Reference channel (from ES7210 TDM!)
        afe_config_t* cfg = afe_config_init("MR", s_models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
        if (cfg) {
            cfg->aec_init = true;
            cfg->aec_mode = AEC_MODE_SR_LOW_COST;
            cfg->se_init = false;
            cfg->vad_init = true;
            cfg->vad_mode = VAD_MODE_2;
            cfg->wakenet_init = (wn_model != nullptr);
            cfg->wakenet_model_name = wn_model;
            cfg->wakenet_model_name_2 = nullptr;  // Single WakeNet9 keeps CPU headroom for Wi-Fi + RGB LCD
            cfg->wakenet_mode = DET_MODE_90;
            cfg->afe_perferred_core = 1;          // Keep Core 0 100% free for Wi-Fi/TLS/HTTP/RGB DMA
            cfg->afe_perferred_priority = 3;
            cfg->afe_ringbuf_size = 40;
            cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;

            s_afe_iface = esp_afe_handle_from_config(cfg);
            if (s_afe_iface) {
                s_afe_data = s_afe_iface->create_from_config(cfg);
            }
            afe_config_free(cfg);
        }
    }

    if (s_afe_iface && s_afe_data) {
        s_afe_ready.store(true);
        xTaskCreatePinnedToCoreWithCaps(afe_feed_task, "afe_feed", 4096, nullptr, 3, nullptr, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        xTaskCreatePinnedToCoreWithCaps(afe_fetch_task, "afe_fetch", 4096, nullptr, 3, nullptr, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    } else {
        s_afe_ready.store(false);
        xTaskCreatePinnedToCore(fallback_raw_mic_task, "raw_mic", 4096, nullptr, 3, nullptr, 1);
    }

    s_started = true;
    return ESP_OK;
}

void wake_word_engine_set_enabled(bool wake_enabled, bool aec_enabled) {
    s_wake_enabled.store(wake_enabled);
    s_aec_enabled.store(aec_enabled);
}

bool wake_word_engine_is_active(void) {
    return s_afe_ready.load() && s_wake_enabled.load();
}

void wake_word_engine_reset_afe(void) {
    if (s_afe_iface && s_afe_data) {
        s_afe_iface->reset_buffer(s_afe_data);
    }
}
