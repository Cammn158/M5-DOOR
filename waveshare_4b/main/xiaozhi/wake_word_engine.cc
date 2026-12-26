#include "wake_word_engine.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "ambient_audio_observer.h"
#include "board_hal.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "model_path.h"

#if __has_include("esp_mn_iface.h") && __has_include("esp_mn_models.h") && __has_include("esp_mn_speech_commands.h")
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#define WAKE_ENGINE_HAS_MULTINET 1
#else
#define WAKE_ENGINE_HAS_MULTINET 0
#endif

namespace {

constexpr const char* TAG = "wake_engine";
constexpr const char* DEFAULT_WN_MODEL = "wn9_hiesp";
constexpr const char* DEFAULT_MN_PHRASE = "hey lab";
constexpr uint8_t DEFAULT_SENSITIVITY = 60;
constexpr int MN_DURATION_MS = 6000;

WakeWordCallbacks s_cbs = {};
srmodel_list_t* s_models = nullptr;
const esp_afe_sr_iface_t* s_afe_iface = nullptr;
esp_afe_sr_data_t* s_afe_data = nullptr;

#if WAKE_ENGINE_HAS_MULTINET
const esp_mn_iface_t* s_mn_iface = nullptr;
model_iface_data_t* s_mn_data = nullptr;
int16_t* s_mn_pcm_buf = nullptr;
size_t s_mn_chunksize = 0;
size_t s_mn_pcm_len = 0;
#endif

SemaphoreHandle_t s_cfg_mtx = nullptr;
WakeWordRuntimeConfig s_desired_cfg = {};
char s_applied_wn_model[48] = {};
char s_applied_phrase[48] = {};
char s_active_label[48] = "Hi ESP";

std::atomic<bool> s_wake_enabled{true};
std::atomic<bool> s_aec_enabled{true};
std::atomic<bool> s_paused{false};
std::atomic<bool> s_reconfig_pending{false};
std::atomic<bool> s_reconfig_hold{false};
std::atomic<bool> s_feed_idle{false};
std::atomic<bool> s_reset_pending{false};
std::atomic<bool> s_afe_ready{false};
std::atomic<bool> s_mn_active{false};
bool s_started = false;

uint8_t clamp_sensitivity(uint8_t sens) {
    if (sens == 0) return DEFAULT_SENSITIVITY;
    return std::min<uint8_t>(sens, 100);
}

// Higher sensitivity (1..100) maps to lower detection threshold.
float sensitivity_to_wn_threshold(uint8_t sens) {
    uint8_t s = clamp_sensitivity(sens);
    float thr = 0.85f - (static_cast<float>(s - 1) / 99.0f) * 0.45f;
    return std::clamp(thr, 0.40f, 0.95f);
}

float sensitivity_to_mn_threshold(uint8_t sens) {
    uint8_t s = clamp_sensitivity(sens);
    float thr = 0.85f - (static_cast<float>(s - 1) / 99.0f) * 0.70f;
    return std::clamp(thr, 0.15f, 0.85f);
}

void sanitize_mn_phrase(const char* in, char* out, size_t out_len) {
    if (!out || out_len == 0) return;
    size_t w = 0;
    bool prev_space = true;
    if (in) {
        for (size_t i = 0; in[i] != '\0' && w + 1 < out_len; ++i) {
            char c = in[i];
            if (c >= 'A' && c <= 'Z') {
                out[w++] = static_cast<char>(c - 'A' + 'a');
                prev_space = false;
            } else if (c >= 'a' && c <= 'z') {
                out[w++] = c;
                prev_space = false;
            } else if ((c == ' ' || c == '\t' || c == '-' || c == '_') && !prev_space) {
                out[w++] = ' ';
                prev_space = true;
            }
        }
    }
    while (w > 0 && out[w - 1] == ' ') {
        --w;
    }
    out[w] = '\0';
    if (w < 2) {
        std::snprintf(out, out_len, "%s", DEFAULT_MN_PHRASE);
    }
}

void format_wakenet_label(const char* model_name, char* out, size_t len) {
    if (!out || len == 0) return;
    if (!model_name || !model_name[0]) {
        std::snprintf(out, len, "Hi ESP");
        return;
    }
    if (std::strstr(model_name, "hiesp") != nullptr) {
        std::snprintf(out, len, "Hi ESP");
    } else if (std::strstr(model_name, "nihaoxiaozhi") != nullptr) {
        std::snprintf(out, len, "Ni hao Xiaozhi");
    } else if (std::strstr(model_name, "jarvis") != nullptr) {
        std::snprintf(out, len, "Jarvis");
    } else {
        std::snprintf(out, len, "%s", model_name);
    }
}

char* select_wakenet_model(const char* req_model) {
    if (!s_models || s_models->num <= 0) return nullptr;
    char* m = nullptr;
    if (req_model && req_model[0]) {
        m = esp_srmodel_filter(s_models, ESP_WN_PREFIX, req_model);
    }
    if (!m) {
        m = esp_srmodel_filter(s_models, ESP_WN_PREFIX, "hiesp");
    }
    if (!m) {
        m = esp_srmodel_filter(s_models, ESP_WN_PREFIX, nullptr);
    }
    return m;
}

void set_active_label(const char* label) {
    if (!label || !label[0]) return;
    if (s_cfg_mtx) xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    std::snprintf(s_active_label, sizeof(s_active_label), "%s", label);
    if (s_cfg_mtx) xSemaphoreGive(s_cfg_mtx);
}

bool create_afe_instance(char* wn_model, uint8_t sensitivity, bool enable_wn) {
    if (!s_models || s_models->num <= 0) return false;

    // "MR" = 1 Microphone channel + 1 Playback Reference channel (from ES7210 TDM)
    afe_config_t* cfg = afe_config_init("MR", s_models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
    if (!cfg) return false;

    cfg->aec_init = true;
    cfg->aec_mode = AEC_MODE_SR_LOW_COST;
    cfg->se_init = false;
    cfg->vad_init = true;
    cfg->vad_mode = VAD_MODE_2;
    cfg->vad_min_speech_ms = 128;
    cfg->vad_min_noise_ms = 350;
    cfg->wakenet_init = (wn_model != nullptr);
    cfg->wakenet_model_name = wn_model;
    cfg->wakenet_model_name_2 = nullptr;
    cfg->wakenet_mode = (sensitivity < 40) ? DET_MODE_95 : DET_MODE_90;
    cfg->afe_perferred_core = 1;
    cfg->afe_perferred_priority = 4;
    cfg->afe_ringbuf_size = 40;
    cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;

    const esp_afe_sr_iface_t* iface = esp_afe_handle_from_config(cfg);
    esp_afe_sr_data_t* data = iface ? iface->create_from_config(cfg) : nullptr;
    afe_config_free(cfg);

    if (!iface || !data) {
        ESP_LOGE(TAG, "Failed to create AFE instance (wn=%s)", wn_model ? wn_model : "none");
        return false;
    }

    s_afe_iface = iface;
    s_afe_data = data;

    if (wn_model) {
        std::snprintf(s_applied_wn_model, sizeof(s_applied_wn_model), "%s", wn_model);
        if (s_afe_iface->set_wakenet_threshold) {
            s_afe_iface->set_wakenet_threshold(s_afe_data, 1, sensitivity_to_wn_threshold(sensitivity));
        }
        if (!enable_wn && s_afe_iface->disable_wakenet) {
            s_afe_iface->disable_wakenet(s_afe_data);
        }
    } else {
        s_applied_wn_model[0] = '\0';
    }

    s_afe_ready.store(true);
    return true;
}

void destroy_afe_instance(void) {
    s_afe_ready.store(false);
    if (s_afe_iface && s_afe_data) {
        s_afe_iface->destroy(s_afe_data);
    }
    s_afe_data = nullptr;
    s_afe_iface = nullptr;
    s_applied_wn_model[0] = '\0';
}

#if WAKE_ENGINE_HAS_MULTINET
void teardown_multinet(void) {
    s_mn_active.store(false);
    if (s_mn_data) {
        esp_mn_commands_free();
        if (s_mn_iface) {
            s_mn_iface->destroy(s_mn_data);
        }
        s_mn_data = nullptr;
    }
    s_mn_iface = nullptr;
    if (s_mn_pcm_buf) {
        free(s_mn_pcm_buf);
        s_mn_pcm_buf = nullptr;
    }
    s_mn_chunksize = 0;
    s_mn_pcm_len = 0;
    s_applied_phrase[0] = '\0';
}

bool setup_multinet(const char* raw_phrase, uint8_t sensitivity) {
    if (!s_models || s_models->num <= 0) return false;
    char* mn_name = esp_srmodel_filter(s_models, ESP_MN_PREFIX, ESP_MN_ENGLISH);
    if (!mn_name) {
        ESP_LOGW(TAG, "MultiNet7 EN model not found in 'model' partition; falling back to WakeNet9");
        return false;
    }

    char clean_phrase[48] = {};
    sanitize_mn_phrase(raw_phrase, clean_phrase, sizeof(clean_phrase));

    if (!s_mn_data) {
        s_mn_iface = esp_mn_handle_from_name(mn_name);
        if (!s_mn_iface) {
            ESP_LOGE(TAG, "esp_mn_handle_from_name failed for %s", mn_name);
            return false;
        }
        s_mn_data = s_mn_iface->create(mn_name, MN_DURATION_MS);
        if (!s_mn_data) {
            ESP_LOGE(TAG, "MultiNet create failed for %s", mn_name);
            s_mn_iface = nullptr;
            return false;
        }
        if (esp_mn_commands_alloc(s_mn_iface, s_mn_data) != ESP_OK) {
            ESP_LOGE(TAG, "esp_mn_commands_alloc failed");
            s_mn_iface->destroy(s_mn_data);
            s_mn_data = nullptr;
            s_mn_iface = nullptr;
            return false;
        }
        int cs = s_mn_iface->get_samp_chunksize(s_mn_data);
        s_mn_chunksize = (cs > 0) ? static_cast<size_t>(cs) : 512;
        s_mn_pcm_buf = static_cast<int16_t*>(
            heap_caps_calloc(s_mn_chunksize, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!s_mn_pcm_buf) {
            s_mn_pcm_buf = static_cast<int16_t*>(calloc(s_mn_chunksize, sizeof(int16_t)));
        }
        if (!s_mn_pcm_buf) {
            teardown_multinet();
            return false;
        }
    }

    if (std::strcmp(s_applied_phrase, clean_phrase) != 0) {
        esp_mn_commands_clear();
        esp_err_t add_err = esp_mn_commands_add(1, clean_phrase);
        if (add_err != ESP_OK) {
            ESP_LOGW(TAG, "MultiNet7 rejected phrase \"%s\"; retrying default \"%s\"", clean_phrase, DEFAULT_MN_PHRASE);
            std::snprintf(clean_phrase, sizeof(clean_phrase), "%s", DEFAULT_MN_PHRASE);
            esp_mn_commands_clear();
            add_err = esp_mn_commands_add(1, clean_phrase);
        }
        if (add_err != ESP_OK) {
            teardown_multinet();
            return false;
        }

        esp_mn_error_t* upd_err = esp_mn_commands_update();
        if (upd_err != nullptr) {
            ESP_LOGW(TAG, "esp_mn_commands_update reported %d error(s) for \"%s\"", upd_err->num, clean_phrase);
            teardown_multinet();
            return false;
        }
        std::snprintf(s_applied_phrase, sizeof(s_applied_phrase), "%s", clean_phrase);
    }

    float thr = sensitivity_to_mn_threshold(sensitivity);
    if (s_mn_iface->set_det_threshold) {
        s_mn_iface->set_det_threshold(s_mn_data, thr);
    }
    if (s_mn_iface->clean) {
        s_mn_iface->clean(s_mn_data);
    }

    s_mn_pcm_len = 0;
    set_active_label(s_applied_phrase);
    s_mn_active.store(true);
    ESP_LOGI(TAG, "MultiNet7 EN active (%s): phrase=\"%s\" thr=%.2f chunk=%u",
             mn_name, s_applied_phrase, thr, static_cast<unsigned>(s_mn_chunksize));
    return true;
}
#endif

// Runs exclusively on afe_fetch_task; parks afe_feed_task before recreating AFE.
void apply_pending_reconfig(void) {
    WakeWordRuntimeConfig want = {};
    if (s_cfg_mtx) xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    want = s_desired_cfg;
    if (s_cfg_mtx) xSemaphoreGive(s_cfg_mtx);

    const uint8_t sens = clamp_sensitivity(want.wake_sensitivity);

#if WAKE_ENGINE_HAS_MULTINET
    if (want.wake_mode == 1) {
        if (setup_multinet(want.wake_phrase, sens)) {
            if (s_afe_iface && s_afe_data && s_afe_iface->disable_wakenet) {
                s_afe_iface->disable_wakenet(s_afe_data);
            }
            return;
        }
    }
    teardown_multinet();
#endif

    char* target_wn = select_wakenet_model(want.wake_model);
    const bool model_changed =
        (!s_afe_data) ||
        (target_wn == nullptr && s_applied_wn_model[0] != '\0') ||
        (target_wn != nullptr && std::strcmp(s_applied_wn_model, target_wn) != 0);

    if (model_changed) {
        s_reconfig_hold.store(true);
        for (int i = 0; i < 40 && !s_feed_idle.load(); ++i) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        destroy_afe_instance();
        create_afe_instance(target_wn, sens, want.wake_enabled);
        s_reconfig_hold.store(false);
    } else if (s_afe_iface && s_afe_data && target_wn) {
        if (s_afe_iface->set_wakenet_threshold) {
            s_afe_iface->set_wakenet_threshold(s_afe_data, 1, sensitivity_to_wn_threshold(sens));
        }
        if (want.wake_enabled) {
            if (s_afe_iface->enable_wakenet) s_afe_iface->enable_wakenet(s_afe_data);
        } else {
            if (s_afe_iface->disable_wakenet) s_afe_iface->disable_wakenet(s_afe_data);
        }
    }

    char label[48] = {};
    format_wakenet_label(s_applied_wn_model[0] ? s_applied_wn_model : target_wn, label, sizeof(label));
    set_active_label(label);
    ESP_LOGI(TAG, "WakeNet9 active: model=%s label=\"%s\" enabled=%d thr=%.2f",
             s_applied_wn_model[0] ? s_applied_wn_model : "none",
             label, want.wake_enabled ? 1 : 0, sensitivity_to_wn_threshold(sens));
}

void afe_feed_task(void* /*arg*/) {
    size_t buf_cap = 0;
    int16_t* buf = nullptr;
    int chunk = 0;
    int nch = 0;

    while (true) {
        if (s_paused.load() || s_reconfig_hold.load() || !s_afe_ready.load() || !s_afe_iface || !s_afe_data) {
            s_feed_idle.store(true);
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        if (s_feed_idle.load() || !buf) {
            chunk = s_afe_iface->get_feed_chunksize(s_afe_data);
            nch = s_afe_iface->get_feed_channel_num(s_afe_data);
            size_t needed = (chunk > 0 && nch > 0) ? static_cast<size_t>(chunk * nch) : 0;
            if (needed > buf_cap) {
                free(buf);
                buf = static_cast<int16_t*>(
                    heap_caps_calloc(needed, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (!buf) buf = static_cast<int16_t*>(calloc(needed, sizeof(int16_t)));
                buf_cap = buf ? needed : 0;
            }
            if (!buf || needed == 0) {
                s_feed_idle.store(true);
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            s_feed_idle.store(false);
        }

        size_t got = 0;
        if (nch == 2) {
            if (board_audio_read_ref_pcm(buf, static_cast<size_t>(chunk), &got, 80) == ESP_OK &&
                got == static_cast<size_t>(chunk)) {
                if (s_paused.load() || s_reconfig_hold.load()) continue;
                if (!s_aec_enabled.load()) {
                    for (int i = 0; i < chunk; ++i) buf[i * 2 + 1] = 0;
                }
                s_afe_iface->feed(s_afe_data, buf);
            } else {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        } else {
            if (board_audio_read_pcm(buf, static_cast<size_t>(chunk), &got, 80) == ESP_OK &&
                got == static_cast<size_t>(chunk)) {
                if (s_paused.load() || s_reconfig_hold.load()) continue;
                s_afe_iface->feed(s_afe_data, buf);
            } else {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
    }
}

void afe_fetch_task(void* /*arg*/) {
    ESP_LOGI(TAG, "AFE fetch task running (WakeNet9 + MultiNet7 + VAD + AEC)");
    bool prev_vad = false;
    uint8_t burst_frames = 0;

    while (true) {
        if (s_reconfig_pending.exchange(false)) {
            apply_pending_reconfig();
        }
        if (s_reset_pending.exchange(false)) {
            if (s_afe_iface && s_afe_data) {
                s_afe_iface->reset_buffer(s_afe_data);
            }
#if WAKE_ENGINE_HAS_MULTINET
            if (s_mn_iface && s_mn_data && s_mn_iface->clean) {
                s_mn_iface->clean(s_mn_data);
                s_mn_pcm_len = 0;
            }
#endif
        }

        if (s_paused.load() || !s_afe_iface || !s_afe_data) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        afe_fetch_result_t* res = s_afe_iface->fetch_with_delay
                                      ? s_afe_iface->fetch_with_delay(s_afe_data, pdMS_TO_TICKS(100))
                                      : s_afe_iface->fetch(s_afe_data);
        if (!res || res->ret_value == ESP_FAIL) {
            continue;
        }

        if (s_wake_enabled.load() && !s_paused.load()) {
            if (!s_mn_active.load()) {
                if (res->wakeup_state == WAKENET_DETECTED) {
                    char label[48] = {};
                    wake_word_engine_get_active_label(label, sizeof(label));
                    ESP_LOGI(TAG, "WakeNet9 DETECTED (%s)! model=%d word=%d",
                             label, res->wakenet_model_index, res->wake_word_index);
                    if (s_cbs.on_wake_word) {
                        s_cbs.on_wake_word(label);
                    }
                }
            }
#if WAKE_ENGINE_HAS_MULTINET
            else if (s_mn_iface && s_mn_data && s_mn_pcm_buf && s_mn_chunksize > 0 &&
                     res->data && res->data_size > 0) {
                const size_t in_samples = static_cast<size_t>(res->data_size) / sizeof(int16_t);
                size_t pos = 0;
                while (pos < in_samples) {
                    size_t take = std::min(s_mn_chunksize - s_mn_pcm_len, in_samples - pos);
                    std::memcpy(s_mn_pcm_buf + s_mn_pcm_len, res->data + pos, take * sizeof(int16_t));
                    s_mn_pcm_len += take;
                    pos += take;
                    if (s_mn_pcm_len == s_mn_chunksize) {
                        s_mn_pcm_len = 0;
                        esp_mn_state_t mn_state = s_mn_iface->detect(s_mn_data, s_mn_pcm_buf);
                        if (mn_state == ESP_MN_STATE_DETECTED) {
                            char phrase[48] = {};
                            wake_word_engine_get_active_label(phrase, sizeof(phrase));
                            ESP_LOGI(TAG, "MultiNet7 DETECTED: \"%s\"", phrase);
                            if (s_mn_iface->clean) s_mn_iface->clean(s_mn_data);
                            if (s_cbs.on_wake_word) {
                                s_cbs.on_wake_word(phrase);
                            }
                        } else if (mn_state == ESP_MN_STATE_TIMEOUT) {
                            if (s_mn_iface->clean) s_mn_iface->clean(s_mn_data);
                        }
                    }
                }
            }
#endif
        }

        bool vad_speech = (res->vad_state == VAD_SPEECH);
        if (vad_speech != prev_vad) {
            prev_vad = vad_speech;
            if (s_cbs.on_vad_change) {
                s_cbs.on_vad_change(vad_speech);
            }
        }

        if (res->data && res->data_size > 0) {
            const size_t n_samples = static_cast<size_t>(res->data_size) / sizeof(int16_t);
            if (!s_paused.load()) {
                ambient_audio_feed(res->data, n_samples, vad_speech, true);
            }
            if (s_cbs.on_audio_pcm) {
                s_cbs.on_audio_pcm(res->data, n_samples);
            }
        }

        // Prevent IDLE1 starvation during ringbuffer catch-up bursts
        if (++burst_frames >= 4) {
            burst_frames = 0;
            vTaskDelay(1);
        }
    }
}

void fallback_raw_mic_task(void* /*arg*/) {
    ESP_LOGW(TAG, "ESP-SR models not found; running raw mic capture fallback");
    int16_t pcm[512];
    while (true) {
        if (s_paused.load()) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        size_t got = 0;
        if (board_audio_read_pcm(pcm, 512, &got, 80) == ESP_OK && got > 0) {
            if (!s_paused.load()) {
                ambient_audio_feed(pcm, got, false, false);
                if (s_cbs.on_audio_pcm) {
                    s_cbs.on_audio_pcm(pcm, got);
                }
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(15));
        }
    }
}

}  // namespace

esp_err_t wake_word_engine_init(const WakeWordCallbacks* cbs, bool wake_enabled, bool aec_enabled) {
    if (!s_cfg_mtx) {
        s_cfg_mtx = xSemaphoreCreateMutex();
    }
    if (s_started) {
        wake_word_engine_set_enabled(wake_enabled, aec_enabled);
        return ESP_OK;
    }
    if (cbs) s_cbs = *cbs;

    if (s_cfg_mtx) xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    s_desired_cfg.wake_enabled = wake_enabled;
    s_desired_cfg.aec_enabled = aec_enabled;
    s_desired_cfg.wake_mode = 0;
    std::snprintf(s_desired_cfg.wake_model, sizeof(s_desired_cfg.wake_model), "%s", DEFAULT_WN_MODEL);
    std::snprintf(s_desired_cfg.wake_phrase, sizeof(s_desired_cfg.wake_phrase), "%s", DEFAULT_MN_PHRASE);
    s_desired_cfg.wake_sensitivity = DEFAULT_SENSITIVITY;
    if (s_cfg_mtx) xSemaphoreGive(s_cfg_mtx);

    s_wake_enabled.store(wake_enabled);
    s_aec_enabled.store(aec_enabled);
    ambient_audio_init();

    s_models = esp_srmodel_init("model");
    if (s_models && s_models->num > 0) {
        char* wn_model = select_wakenet_model(DEFAULT_WN_MODEL);
        ESP_LOGI(TAG, "Loaded %d ESP-SR models from 'model' partition (WakeNet: %s)",
                 s_models->num, wn_model ? wn_model : "none");
        if (create_afe_instance(wn_model, DEFAULT_SENSITIVITY, wake_enabled)) {
            char label[48] = {};
            format_wakenet_label(s_applied_wn_model, label, sizeof(label));
            set_active_label(label);
        }
    }

    if (s_afe_iface && s_afe_data) {
        xTaskCreatePinnedToCoreWithCaps(afe_feed_task, "afe_feed", 6144, nullptr, 5, nullptr, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        xTaskCreatePinnedToCoreWithCaps(afe_fetch_task, "afe_fetch", 12288, nullptr, 4, nullptr, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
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
    ambient_audio_init();
    if (s_cfg_mtx) {
        xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
        s_desired_cfg.wake_enabled = wake_enabled;
        s_desired_cfg.aec_enabled = aec_enabled;
        xSemaphoreGive(s_cfg_mtx);
    }
    if (s_started && s_afe_ready.load()) {
        s_reconfig_pending.store(true);
    }
}

esp_err_t wake_word_engine_apply_config(const WakeWordRuntimeConfig* cfg) {
    if (!cfg) return ESP_ERR_INVALID_ARG;
    if (!s_cfg_mtx) s_cfg_mtx = xSemaphoreCreateMutex();

    WakeWordRuntimeConfig next = {};
    next.wake_enabled = cfg->wake_enabled;
    next.aec_enabled = cfg->aec_enabled;
    next.wake_mode = (cfg->wake_mode == 1) ? 1 : 0;
    std::snprintf(next.wake_model, sizeof(next.wake_model), "%s",
                  cfg->wake_model[0] ? cfg->wake_model : DEFAULT_WN_MODEL);
    sanitize_mn_phrase(cfg->wake_phrase, next.wake_phrase, sizeof(next.wake_phrase));
    next.wake_sensitivity = clamp_sensitivity(cfg->wake_sensitivity);

    char preview_label[48] = {};
    bool mn_avail = false;
#if WAKE_ENGINE_HAS_MULTINET
    mn_avail = (s_models && esp_srmodel_filter(s_models, ESP_MN_PREFIX, ESP_MN_ENGLISH) != nullptr);
#endif
    if (next.wake_mode == 1 && mn_avail) {
        std::snprintf(preview_label, sizeof(preview_label), "%s", next.wake_phrase);
    } else {
        char* matched_wn = select_wakenet_model(next.wake_model);
        format_wakenet_label(matched_wn ? matched_wn : next.wake_model, preview_label, sizeof(preview_label));
    }

    if (s_cfg_mtx) xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    s_desired_cfg = next;
    std::snprintf(s_active_label, sizeof(s_active_label), "%s", preview_label);
    if (s_cfg_mtx) xSemaphoreGive(s_cfg_mtx);

    s_wake_enabled.store(next.wake_enabled);
    s_aec_enabled.store(next.aec_enabled);

    if (s_started && s_models && s_models->num > 0) {
        s_reconfig_pending.store(true);
    }
    return ESP_OK;
}

void wake_word_engine_get_active_label(char* out, size_t len) {
    if (!out || len == 0) return;
    if (s_cfg_mtx) xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    std::snprintf(out, len, "%s", s_active_label[0] ? s_active_label : "Hi ESP");
    if (s_cfg_mtx) xSemaphoreGive(s_cfg_mtx);
}

void wake_word_engine_set_paused(bool paused) {
    bool prev = s_paused.exchange(paused);
    if (prev && !paused) {
        s_reset_pending.store(true);
    }
    ESP_LOGI(TAG, "Wake word mic pipeline %s", paused ? "PAUSED (Intercom)" : "RESUMED");
}

bool wake_word_engine_is_active(void) {
    return s_afe_ready.load() && s_wake_enabled.load() && !s_paused.load();
}

void wake_word_engine_reset_afe(void) {
    s_reset_pending.store(true);
}
