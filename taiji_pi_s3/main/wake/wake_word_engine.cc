#include "wake_word_engine.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "board_config.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "model_path.h"
#include "taiji_board.h"

namespace {

constexpr const char* TAG = "wake_engine";
constexpr const char* DEFAULT_WN_MODEL = TAIJI_WAKE_MODEL;

WakeWordCallbacks s_cbs = {};
srmodel_list_t* s_models = nullptr;
const esp_afe_sr_iface_t* s_afe_iface = nullptr;
esp_afe_sr_data_t* s_afe_data = nullptr;
char s_active_label[48] = "Hi ESP";
char s_labels[2][24] = {};
std::atomic<int> s_peak{0};
std::atomic<uint64_t> s_energy{0};
std::atomic<uint32_t> s_count{0};
std::atomic<bool> s_speech{false};
std::atomic<bool> s_enabled{true};
std::atomic<bool> s_paused{false};
std::atomic<bool> s_ready{false};
bool s_started = false;

float sens_to_thr(uint8_t sens) {
    if (sens == 0) sens = 60;
    sens = std::min<uint8_t>(sens, 100);
    return std::clamp(0.85f - (static_cast<float>(sens - 1) / 99.0f) * 0.45f, 0.40f, 0.95f);
}

void format_label(const char* name, char* out, size_t len) {
    if (!out || len == 0) return;
    if (!name) {
        std::snprintf(out, len, "Hi ESP");
    } else if (std::strstr(name, "hiesp")) {
        std::snprintf(out, len, "Hi ESP");
    } else if (std::strstr(name, "nihaoxiaozhi")) {
        std::snprintf(out, len, "Ni hao Xiaozhi");
    } else if (std::strstr(name, "jarvis")) {
        std::snprintf(out, len, "Jarvis");
    } else {
        std::snprintf(out, len, "%s", name);
    }
}

void feed_task(void*) {
    const int chunk = s_afe_iface->get_feed_chunksize(s_afe_data);
    int16_t* buf = static_cast<int16_t*>(heap_caps_malloc(chunk * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) buf = static_cast<int16_t*>(malloc(chunk * sizeof(int16_t)));
    if (!buf) {
        ESP_LOGE(TAG, "No memory for feed buffer");
        vTaskDelete(nullptr);
        return;
    }

    while (true) {
        size_t got = 0;
        if (taiji_board_mic_read(buf, chunk, &got, 100) == ESP_OK && got == static_cast<size_t>(chunk)) {
            int peak = 0;
            uint64_t energy = 0;
            for (int i = 0; i < chunk; ++i) {
                peak = std::max(peak, std::abs(static_cast<int>(buf[i])));
                energy += static_cast<int32_t>(buf[i]) * buf[i];
            }
            if (peak > s_peak.load()) s_peak.store(peak);
            s_energy.fetch_add(energy);
            s_count.fetch_add(chunk);
            if (s_enabled.load() && !s_paused.load()) {
                s_afe_iface->feed(s_afe_data, buf);
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}

void fetch_task(void*) {
    bool last_vad = false;
    while (true) {
        if (!s_enabled.load() || s_paused.load()) {
            vTaskDelay(pdMS_TO_TICKS(30));
            continue;
        }
        afe_fetch_result_t* res = s_afe_iface->fetch(s_afe_data);
        if (!res || res->ret_value == ESP_FAIL) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        bool speaking = (res->vad_state == VAD_SPEECH);
        if (speaking) s_speech.store(true);
        if (speaking != last_vad) {
            last_vad = speaking;
            if (s_cbs.on_vad_change) s_cbs.on_vad_change(speaking);
        }
        if (res->wakeup_state == WAKENET_DETECTED) {
            const char* word = s_labels[res->wakenet_model_index == 2 ? 1 : 0];
            ESP_LOGI(TAG, "WakeWord detected: %s", word);
            if (s_cbs.on_wake_word) s_cbs.on_wake_word(word);
        }
        if (s_cbs.on_audio_pcm && res->data && res->data_size > 0) {
            s_cbs.on_audio_pcm(res->data, res->data_size / sizeof(int16_t));
        }
    }
}

}  // namespace

esp_err_t wake_word_engine_init(const WakeWordCallbacks* cbs, bool wake_enabled, bool /*aec_enabled*/) {
    if (s_started) return ESP_OK;
    if (cbs) s_cbs = *cbs;
    s_enabled.store(wake_enabled);

    s_models = esp_srmodel_init("model");
    if (!s_models || s_models->num <= 0) {
        ESP_LOGW(TAG, "No SR models found in 'model' partition (wakeword disabled)");
        return ESP_ERR_NOT_FOUND;
    }

    char* wn = esp_srmodel_filter(s_models, ESP_WN_PREFIX, DEFAULT_WN_MODEL);
    if (!wn) wn = esp_srmodel_filter(s_models, ESP_WN_PREFIX, nullptr);
    if (!wn) {
        ESP_LOGW(TAG, "No WakeNet model available in 'model' partition");
        return ESP_ERR_NOT_FOUND;
    }

    // Single mic channel "M" — no speaker playback reference channel needed.
    afe_config_t* cfg = afe_config_init("M", s_models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
    if (!cfg) return ESP_ERR_NO_MEM;
    cfg->aec_init = false;
    cfg->se_init = false;
    cfg->vad_init = true;
    cfg->vad_mode = VAD_MODE_2;
    cfg->wakenet_init = true;
    cfg->wakenet_model_name = wn;
    char* wn2 = esp_srmodel_filter(s_models, ESP_WN_PREFIX, TAIJI_WAKE_MODEL_2);
    cfg->wakenet_model_name_2 = wn2;
    cfg->wakenet_mode = DET_MODE_90;
    cfg->afe_perferred_core = 1;
    cfg->afe_perferred_priority = 4;
    cfg->afe_ringbuf_size = 32;
    cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;

    s_afe_iface = esp_afe_handle_from_config(cfg);
    s_afe_data = s_afe_iface ? s_afe_iface->create_from_config(cfg) : nullptr;
    afe_config_free(cfg);
    if (!s_afe_iface || !s_afe_data) return ESP_FAIL;

    if (s_afe_iface->set_wakenet_threshold) {
        s_afe_iface->set_wakenet_threshold(s_afe_data, 1, sens_to_thr(60));
        if (wn2) s_afe_iface->set_wakenet_threshold(s_afe_data, 2, sens_to_thr(60));
    }
    format_label(wn, s_labels[0], sizeof(s_labels[0]));
    if (wn2) format_label(wn2, s_labels[1], sizeof(s_labels[1]));
    std::snprintf(s_active_label, sizeof(s_active_label), wn2 ? "%s / %s" : "%s", s_labels[0], s_labels[1]);
    s_ready.store(true);
    s_started = true;

    xTaskCreatePinnedToCore(feed_task, "ww_feed", 4096, nullptr, 5, nullptr, 0);
    xTaskCreatePinnedToCore(fetch_task, "ww_fetch", 6144, nullptr, 5, nullptr, 1);
    ESP_LOGI(TAG, "WakeNet9 ready: %s (%s)", s_active_label, wn);
    return ESP_OK;
}

void wake_word_engine_set_enabled(bool wake_enabled, bool /*aec_enabled*/) {
    s_enabled.store(wake_enabled);
}

esp_err_t wake_word_engine_apply_config(const WakeWordRuntimeConfig* cfg) {
    if (!cfg || !s_ready.load()) return ESP_ERR_INVALID_STATE;
    s_enabled.store(cfg->wake_enabled);
    if (s_afe_iface && s_afe_data && s_afe_iface->set_wakenet_threshold) {
        s_afe_iface->set_wakenet_threshold(s_afe_data, 1, sens_to_thr(cfg->wake_sensitivity));
    }
    return ESP_OK;
}

void wake_word_engine_get_active_label(char* out, size_t len) {
    if (out && len > 0) std::snprintf(out, len, "%s", s_active_label);
}

void wake_word_engine_set_paused(bool paused) {
    s_paused.store(paused);
}

bool wake_word_engine_is_active(void) {
    return s_ready.load() && s_enabled.load() && !s_paused.load();
}

void wake_word_engine_reset_afe(void) {
    if (s_afe_iface && s_afe_data && s_afe_iface->reset_buffer) {
        s_afe_iface->reset_buffer(s_afe_data);
    }
}

void wake_word_engine_mic_stats(int* peak, int* rms, bool* speech) {
    uint64_t energy = s_energy.exchange(0);
    uint32_t count = s_count.exchange(0);
    *peak = s_peak.exchange(0);
    *rms = count ? static_cast<int>(std::sqrt(static_cast<double>(energy) / count)) : 0;
    *speech = s_speech.exchange(false);
}
