// wake_word_engine.h for the ESP32. The panel's version runs Espressif's audio front end, which exists for the
// ESP32-S3 only (echo canceller, noise reduction, own phrases with MultiNet). Here the wake word model gets the sound of
// the microphone directly, and speech is told from noise by the small detector of WebRTC.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "ambient_audio_observer.h"
#include "board/core2_audio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vad.h"
#include "esp_wn_iface.h"
#include "esp_wn_models.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "model_path.h"
#include "wake_word_engine.h"
#include "xiaozhi_bridge.h"

namespace {

constexpr const char* TAG = "wake_engine";
constexpr const char* DEFAULT_MODEL = "wn9_hiesp";
constexpr uint8_t DEFAULT_SENSITIVITY = 60;
constexpr size_t MAX_CHUNK = 512;
constexpr size_t VAD_FRAME = 320;  // 20 ms
constexpr int FORGET_CHUNKS = 15;     // half a second

WakeWordCallbacks s_cbs = {};
srmodel_list_t* s_models = nullptr;
const esp_wn_iface_t* s_wakenet = nullptr;
model_iface_data_t* s_model = nullptr;
char s_model_name[48] = "";  // the one that is loaded
size_t s_chunk = MAX_CHUNK;

SemaphoreHandle_t s_cfg_mtx = nullptr;
WakeWordRuntimeConfig s_wanted = {};
char s_label[48] = "Hi ESP";
std::atomic<bool> s_enabled{true};
std::atomic<bool> s_paused{false};
std::atomic<bool> s_changed{false};
std::atomic<bool> s_restart{false};
std::atomic<bool> s_loaded{false};

float threshold(uint8_t sensitivity) {  // same scale as on the panel
    const int s = std::clamp<int>(sensitivity ? sensitivity : DEFAULT_SENSITIVITY, 1, 100);
    return std::clamp(0.85f - (s - 1) / 99.0f * 0.45f, 0.40f, 0.95f);
}

char* find_model(const char* name) {
    if (!s_models || s_models->num <= 0) return nullptr;
    char* found = name && name[0] ? esp_srmodel_filter(s_models, ESP_WN_PREFIX, name) : nullptr;
    if (!found) found = esp_srmodel_filter(s_models, ESP_WN_PREFIX, "hiesp");
    return found ? found : esp_srmodel_filter(s_models, ESP_WN_PREFIX, nullptr);
}

void label_of(const char* model, char* out, size_t len) {
    const char* label = !model                                ? "Hi ESP"
                        : std::strstr(model, "jarvis")        ? "Jarvis"
                        : std::strstr(model, "nihaoxiaozhi")  ? "Ni hao Xiaozhi"
                        : std::strstr(model, "hiesp")         ? "Hi ESP"
                                                              : model;
    std::snprintf(out, len, "%s", label);
}

void load_wanted_model() {
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    const WakeWordRuntimeConfig wanted = s_wanted;
    xSemaphoreGive(s_cfg_mtx);
    char* name = wanted.wake_enabled ? find_model(wanted.wake_model) : nullptr;
    if (!name || std::strcmp(name, s_model_name) != 0) {
        s_loaded.store(false);
        if (s_model) s_wakenet->destroy(s_model);
        s_model = nullptr;
        s_model_name[0] = 0;
    }
    if (!name) return;
    if (!s_model) {
        s_wakenet = esp_wn_handle_from_name(name);
        s_model = s_wakenet ? s_wakenet->create(name, DET_MODE_90) : nullptr;
        if (!s_model) {
            ESP_LOGE(TAG, "%s could not be started", name);
            return;
        }
        std::snprintf(s_model_name, sizeof(s_model_name), "%s", name);
        s_chunk = std::min<size_t>(s_wakenet->get_samp_chunksize(s_model), MAX_CHUNK);
    }
    s_wakenet->set_det_threshold(s_model, threshold(wanted.wake_sensitivity), 1);
    char label[48];
    label_of(name, label, sizeof(label));
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    std::snprintf(s_label, sizeof(s_label), "%s", label);
    xSemaphoreGive(s_cfg_mtx);
    s_loaded.store(true);
    ESP_LOGI(TAG, "Listening for \"%s\" (%s, %u samples, threshold %.2f), internal RAM left %u", label, name, static_cast<unsigned>(s_chunk),
             threshold(wanted.wake_sensitivity), static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
}

void tell_vad(bool speaking) {
    static bool s_before = false;
    if (speaking == s_before) return;
    s_before = speaking;
    if (s_cbs.on_vad_change) s_cbs.on_vad_change(speaking);
}

// The model must keep up with the sound: 512 samples are 32 ms.
void watch_time(int64_t took_us) {
    static int64_t s_sum = 0, s_most = 0;
    static int s_n = 0;
    s_sum += took_us;
    s_most = std::max(s_most, took_us);
    if (++s_n < 1000) return;
    ESP_LOGI(TAG, "Wake word: %.1f ms on average, %.1f at most, for %u ms of sound", s_sum / 1000.0 / s_n, s_most / 1000.0,
             static_cast<unsigned>(s_chunk / 16));
    s_sum = s_most = s_n = 0;
}

void mic_task(void*) {
    static int16_t pcm[MAX_CHUNK];          // in internal RAM, like everything static
    static int16_t frame[VAD_FRAME];
    size_t in_frame = 0;
    int deaf = 0;  // chunks whose result does not count
    bool speaking = false, was_open = true;
    vad_handle_t vad = vad_create_with_param(VAD_MODE_2, 16000, 20, 128, 350);
    while (true) {
        if (s_changed.exchange(false)) load_wanted_model();
        if (s_paused.load()) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        size_t got = 0;
        if (core2_audio_read(pcm, s_chunk, &got, 120) != ESP_OK || got < s_chunk || s_paused.load()) {
            if (!core2_audio_mic_is_open()) {
                was_open = false;
                in_frame = 0;
                tell_vad(speaking = false);
            }
            continue;
        }
        if (!was_open || s_restart.exchange(false)) {
            was_open = true;
            // The model still remembers what it heard before the pause. Its own clean() crashes on this chip (esp-sr 2.1).
            deaf = FORGET_CHUNKS;
            if (vad) vad_trigger_reset(vad->trigger);
        }
        for (size_t at = 0; vad && at < got;) {
            const size_t n = std::min(VAD_FRAME - in_frame, got - at);
            std::memcpy(frame + in_frame, pcm + at, n * sizeof(int16_t));
            in_frame += n;
            at += n;
            if (in_frame < VAD_FRAME) break;
            in_frame = 0;
            speaking = vad_process(vad, frame, 16000, 20) == VAD_SPEECH;
        }
        tell_vad(speaking);
        ambient_audio_feed(pcm, got, speaking, vad != nullptr);
        if (s_cbs.on_audio_pcm) s_cbs.on_audio_pcm(pcm, got);

        // In a conversation the time is needed for the voice link, and nobody calls the assistant then.
        const XiaozhiState state = xiaozhi_get_state();
        if (!s_model || !s_enabled.load() || (state != XiaozhiState::Idle && state != XiaozhiState::Error)) continue;
        const int64_t start = esp_timer_get_time();
        const bool heard = s_wakenet->detect(s_model, pcm) == WAKENET_DETECTED;
        watch_time(esp_timer_get_time() - start);
        if (deaf > 0) {
            --deaf;
        } else if (heard) {
            char label[48];
            wake_word_engine_get_active_label(label, sizeof(label));
            ESP_LOGI(TAG, "Heard \"%s\"", label);
            if (s_cbs.on_wake_word) s_cbs.on_wake_word(label);
        }
    }
}

}  // namespace

esp_err_t wake_word_engine_init(const WakeWordCallbacks* cbs, bool wake_enabled, bool aec_enabled) {
    if (s_cfg_mtx) {
        wake_word_engine_set_enabled(wake_enabled, aec_enabled);
        return ESP_OK;
    }
    s_cfg_mtx = xSemaphoreCreateMutex();
    if (!s_cfg_mtx) return ESP_ERR_NO_MEM;
    if (cbs) s_cbs = *cbs;
    s_wanted.wake_enabled = wake_enabled;
    std::snprintf(s_wanted.wake_model, sizeof(s_wanted.wake_model), "%s", DEFAULT_MODEL);
    s_wanted.wake_sensitivity = DEFAULT_SENSITIVITY;
    s_enabled.store(wake_enabled);
    ambient_audio_init();
    s_models = esp_srmodel_init("model");
    if (!s_models || s_models->num <= 0) ESP_LOGE(TAG, "No wake word models in flash: only touch starts a conversation");
    s_changed.store(true);
    return xTaskCreatePinnedToCoreWithCaps(mic_task, "mic", 8192, nullptr, 5, nullptr, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS
               ? ESP_OK
               : ESP_ERR_NO_MEM;
}

void wake_word_engine_set_enabled(bool wake_enabled, bool /*aec_enabled*/) {
    s_enabled.store(wake_enabled);
    if (!s_cfg_mtx) return;
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    s_wanted.wake_enabled = wake_enabled;
    xSemaphoreGive(s_cfg_mtx);
    s_changed.store(true);
}

esp_err_t wake_word_engine_apply_config(const WakeWordRuntimeConfig* cfg) {
    if (!cfg) return ESP_ERR_INVALID_ARG;
    if (!s_cfg_mtx) return ESP_ERR_INVALID_STATE;
    if (cfg->wake_mode == 1) ESP_LOGW(TAG, "Own wake phrases need the ESP32-S3; using a ready-made one");
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    s_wanted = *cfg;
    label_of(find_model(cfg->wake_model), s_label, sizeof(s_label));
    xSemaphoreGive(s_cfg_mtx);
    s_enabled.store(cfg->wake_enabled);
    s_changed.store(true);
    return ESP_OK;
}

void wake_word_engine_get_active_label(char* out, size_t len) {
    if (!out || !len) return;
    if (s_cfg_mtx) xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    std::snprintf(out, len, "%s", s_label);
    if (s_cfg_mtx) xSemaphoreGive(s_cfg_mtx);
}

// The intercom takes the microphone.
void wake_word_engine_set_paused(bool paused) {
    if (s_paused.exchange(paused) && !paused) s_restart.store(true);
    core2_audio_set_intercom(paused);
}

bool wake_word_engine_is_active(void) { return s_loaded.load() && s_enabled.load() && !s_paused.load(); }
void wake_word_engine_reset_afe(void) { s_restart.store(true); }
