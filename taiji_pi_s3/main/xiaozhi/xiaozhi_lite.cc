#include "xiaozhi_lite.h"

#include <atomic>
#include <cstdio>
#include <cstring>

#include "board_config.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"
#include "nvs.h"
#include "opus.h"
#include "ota_manager.h"
#include "wifi_connect.h"

namespace {

constexpr const char* TAG = "xz_lite";
constexpr const char* NVS_NS = "taiji_cfg";
constexpr int SAMPLE_RATE = 16000;
constexpr int FRAME_MS = 60;
constexpr size_t FRAME_SAMPLES = (SAMPLE_RATE * FRAME_MS) / 1000;  // 960
constexpr size_t FRAME_BYTES = FRAME_SAMPLES * sizeof(int16_t);
constexpr size_t OPUS_PKT_MAX = 512;
constexpr size_t OPUS_TASK_STACK_BYTES = 36864;  // 36KB in PSRAM (prevents Opus stack overflow)

xz_lite_state_cb_t s_cb = nullptr;
char s_ota_url[160] = TAIJI_DEFAULT_OTA_URL;
char s_device_id[24] = {};
char s_client_id[48] = {};
char s_session_id[64] = {};

esp_websocket_client_handle_t s_ws = nullptr;
OpusEncoder* s_enc = nullptr;
RingbufHandle_t s_pcm_rb = nullptr;
StaticRingbuffer_t* s_pcm_rb_struct = nullptr;
uint8_t* s_pcm_rb_storage = nullptr;
StaticTask_t* s_opus_tcb = nullptr;
StackType_t* s_opus_stack = nullptr;

std::atomic<bool> s_ws_up{false};
std::atomic<bool> s_hello_ok{false};
std::atomic<bool> s_listening{false};
std::atomic<bool> s_want_listen{false};
std::atomic<bool> s_started{false};
std::atomic<bool> s_reconnect_req{false};

void log_heap(const char* where) {
    ESP_LOGI(TAG, "Heap[%s]: int=%u min_int=%u psram=%u",
             where,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
}

void notify(XzLiteState st, const char* text) {
    if (s_cb) s_cb(st, text);
}

void load_ota_url() {
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(s_ota_url);
    nvs_get_str(h, "ota_url", s_ota_url, &len);
    nvs_close(h);
}

void ws_send_json(cJSON* root) {
    if (!s_ws || !s_ws_up.load() || !root) return;
    char* s = cJSON_PrintUnformatted(root);
    if (s) {
        esp_websocket_client_send_text(s_ws, s, std::strlen(s), pdMS_TO_TICKS(1500));
        cJSON_free(s);
    }
}

void send_hello() {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "hello");
    cJSON_AddNumberToObject(root, "version", 1);
    cJSON_AddStringToObject(root, "transport", "websocket");
    cJSON* ap = cJSON_AddObjectToObject(root, "audio_params");
    cJSON_AddStringToObject(ap, "format", "opus");
    cJSON_AddNumberToObject(ap, "sample_rate", SAMPLE_RATE);
    cJSON_AddNumberToObject(ap, "channels", 1);
    cJSON_AddNumberToObject(ap, "frame_duration", FRAME_MS);
    ws_send_json(root);
    cJSON_Delete(root);
    ESP_LOGI(TAG, "Sent hello (opus 16kHz 60ms)");
}

void send_listen_cmd(const char* state) {
    cJSON* root = cJSON_CreateObject();
    if (s_session_id[0]) cJSON_AddStringToObject(root, "session_id", s_session_id);
    cJSON_AddStringToObject(root, "type", "listen");
    cJSON_AddStringToObject(root, "state", state);
    if (std::strcmp(state, "start") == 0) {
        cJSON_AddStringToObject(root, "mode", "auto");
    }
    ws_send_json(root);
    cJSON_Delete(root);
}

void handle_server_json(const char* data, int len) {
    cJSON* root = cJSON_ParseWithLength(data, len);
    if (!root) return;

    cJSON* type = cJSON_GetObjectItem(root, "type");
    if (!cJSON_IsString(type)) {
        cJSON_Delete(root);
        return;
    }

    if (std::strcmp(type->valuestring, "hello") == 0) {
        cJSON* sid = cJSON_GetObjectItem(root, "session_id");
        if (cJSON_IsString(sid)) {
            std::snprintf(s_session_id, sizeof(s_session_id), "%s", sid->valuestring);
        }
        s_hello_ok.store(true);
        ESP_LOGI(TAG, "WS hello OK (session=%s)", s_session_id);
        log_heap("ws_hello");
        if (s_want_listen.exchange(false)) {
            s_listening.store(true);
            send_listen_cmd("start");
            notify(XzLiteState::Listening, "DANG NGHE...");
        } else {
            notify(XzLiteState::Idle, "SAN SANG");
        }
    } else if (std::strcmp(type->valuestring, "stt") == 0) {
        cJSON* txt = cJSON_GetObjectItem(root, "text");
        if (cJSON_IsString(txt) && txt->valuestring[0]) {
            ESP_LOGI(TAG, "STT: %s", txt->valuestring);
            notify(XzLiteState::Listening, txt->valuestring);
        }
    } else if (std::strcmp(type->valuestring, "tts") == 0) {
        cJSON* st = cJSON_GetObjectItem(root, "state");
        if (cJSON_IsString(st)) {
            if (std::strcmp(st->valuestring, "start") == 0) {
                s_listening.store(false);
                notify(XzLiteState::Speaking, "DANG TRA LOI");
            } else if (std::strcmp(st->valuestring, "sentence_start") == 0) {
                cJSON* txt = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(txt) && txt->valuestring[0]) {
                    ESP_LOGI(TAG, "AI: %s", txt->valuestring);
                    notify(XzLiteState::Speaking, txt->valuestring);
                }
            } else if (std::strcmp(st->valuestring, "stop") == 0) {
                s_listening.store(false);
                notify(XzLiteState::Idle, "SAN SANG");
            }
        }
    } else if (std::strcmp(type->valuestring, "llm") == 0) {
        cJSON* emo = cJSON_GetObjectItem(root, "emotion");
        if (cJSON_IsString(emo)) {
            ESP_LOGI(TAG, "LLM emotion: %s", emo->valuestring);
        }
    }
    cJSON_Delete(root);
}

void ws_event_handler(void*, esp_event_base_t, int32_t event_id, void* event_data) {
    auto* data = static_cast<esp_websocket_event_data_t*>(event_data);
    switch (event_id) {
        case WEBSOCKET_EVENT_CONNECTED:
            s_ws_up.store(true);
            s_hello_ok.store(false);
            ESP_LOGI(TAG, "WS connected");
            send_hello();
            break;
        case WEBSOCKET_EVENT_DATA:
            if (data->op_code == 0x01 && data->payload_offset == 0 && data->data_ptr &&
                data->data_len > 0 && data->data_len <= data->payload_len && data->payload_len < 4096) {
                handle_server_json(data->data_ptr, data->data_len);
            }
            // Binary op_code (0x02 speaker Opus audio) is intentionally ignored (no speaker).
            break;
        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED:
            s_ws_up.store(false);
            s_hello_ok.store(false);
            s_listening.store(false);
            ESP_LOGW(TAG, "WS disconnected");
            notify(XzLiteState::Offline, "MAT KET NOI");
            break;
        case WEBSOCKET_EVENT_ERROR:
            ESP_LOGW(TAG, "WS error");
            break;
        default:
            break;
    }
}

void stop_ws() {
    if (s_ws) {
        esp_websocket_client_stop(s_ws);
        esp_websocket_client_destroy(s_ws);
        s_ws = nullptr;
    }
    s_ws_up.store(false);
    s_hello_ok.store(false);
    s_listening.store(false);
}

esp_err_t start_ws(const char* url, const char* token) {
    stop_ws();
    char headers[384];
    if (token && token[0]) {
        std::snprintf(headers, sizeof(headers),
                      "Protocol-Version: 1\r\nDevice-Id: %s\r\nClient-Id: %s\r\nAuthorization: Bearer %s\r\n",
                      s_device_id, s_client_id, token);
    } else {
        std::snprintf(headers, sizeof(headers),
                      "Protocol-Version: 1\r\nDevice-Id: %s\r\nClient-Id: %s\r\n",
                      s_device_id, s_client_id);
    }

    esp_websocket_client_config_t cfg = {};
    cfg.uri = url;
    cfg.headers = headers;
    cfg.buffer_size = 4096;
    cfg.reconnect_timeout_ms = 5000;
    cfg.network_timeout_ms = 8000;
    cfg.task_stack = 8192;
    if (std::strncmp(url, "wss://", 6) == 0) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }
    s_ws = esp_websocket_client_init(&cfg);
    if (!s_ws) return ESP_FAIL;
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event_handler, nullptr);
    notify(XzLiteState::Connecting, "DANG NOI WS...");
    return esp_websocket_client_start(s_ws);
}

void opus_tx_task(void*) {
    int err = 0;
    s_enc = opus_encoder_create(SAMPLE_RATE, 1, OPUS_APPLICATION_VOIP, &err);
    if (!s_enc || err != OPUS_OK) {
        ESP_LOGE(TAG, "opus_encoder_create failed (%d)", err);
        vTaskDelete(nullptr);
        return;
    }
    opus_encoder_ctl(s_enc, OPUS_SET_BITRATE(24000));
    opus_encoder_ctl(s_enc, OPUS_SET_COMPLEXITY(0));
    opus_encoder_ctl(s_enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));

    int16_t* frame = static_cast<int16_t*>(heap_caps_malloc(FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    uint8_t* pkt = static_cast<uint8_t*>(heap_caps_malloc(OPUS_PKT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!frame || !pkt) {
        ESP_LOGE(TAG, "Failed to alloc opus TX buffers in PSRAM");
        vTaskDelete(nullptr);
        return;
    }
    log_heap("opus_ready");

    size_t acc = 0;
    uint32_t sent_pkts = 0;
    while (true) {
        size_t sz = 0;
        void* item = xRingbufferReceiveUpTo(s_pcm_rb, &sz, pdMS_TO_TICKS(50), FRAME_BYTES - acc);
        if (!item || sz == 0) continue;
        std::memcpy(reinterpret_cast<uint8_t*>(frame) + acc, item, sz);
        vRingbufferReturnItem(s_pcm_rb, item);
        acc += sz;
        if (acc >= FRAME_BYTES) {
            acc = 0;
            if (s_ws && s_ws_up.load() && s_hello_ok.load() && s_listening.load()) {
                opus_int32 n = opus_encode(s_enc, frame, FRAME_SAMPLES, pkt, OPUS_PKT_MAX);
                if (n > 0) {
                    esp_websocket_client_send_bin(s_ws, reinterpret_cast<const char*>(pkt), n, pdMS_TO_TICKS(500));
                    if (++sent_pkts == 1 || (sent_pkts % 50) == 0) {
                        ESP_LOGI(TAG, "Opus TX pkt#%u (%ld B) hwm=%u",
                                 static_cast<unsigned>(sent_pkts),
                                 static_cast<long>(n),
                                 static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
                    }
                }
            }
        }
    }
}

void xz_manager_task(void*) {
    while (true) {
        if (!wifi_connect_is_up()) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        if (s_reconnect_req.exchange(false)) {
            stop_ws();
        }
        if (s_ws && s_ws_up.load()) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        XiaozhiOtaInfo ota = {};
        notify(XzLiteState::Connecting, "KIEM TRA OTA...");
        esp_err_t err = ota_fetch_metadata(s_ota_url, s_device_id, s_client_id, &ota);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "OTA fetch failed (%s) url=%s", esp_err_to_name(err), s_ota_url);
            notify(XzLiteState::Error, "LOI OTA");
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        if (ota.has_activation && ota.activation_code[0]) {
            char msg[48];
            std::snprintf(msg, sizeof(msg), "MA: %s", ota.activation_code);
            ESP_LOGW(TAG, ">>> ACTIVATION CODE: %s (MAC=%s) <<<", ota.activation_code, s_device_id);
            notify(XzLiteState::Activating, msg);
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        if (ota.has_websocket && ota.ws_url[0]) {
            ESP_LOGI(TAG, "OTA WS URL: %s", ota.ws_url);
            start_ws(ota.ws_url, ota.ws_token);
            vTaskDelay(pdMS_TO_TICKS(6000));
            continue;
        }
        ESP_LOGW(TAG, "OTA response missing websocket URL");
        notify(XzLiteState::Error, "THIEU WS URL");
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

}  // namespace

esp_err_t xiaozhi_lite_init(xz_lite_state_cb_t cb) {
    if (s_started.exchange(true)) return ESP_OK;
    s_cb = cb;
    load_ota_url();
    ota_get_device_id(s_device_id, sizeof(s_device_id));
    ota_get_client_id(s_client_id, sizeof(s_client_id));
    ESP_LOGI(TAG, "Device-Id=%s Client-Id=%s OTA=%s", s_device_id, s_client_id, s_ota_url);

    // Put PCM ring buffer storage & Opus TX task stack in 8MB Octal PSRAM (save ~52KB internal SRAM).
    constexpr size_t rb_size = FRAME_BYTES * 8;
    s_pcm_rb_struct = static_cast<StaticRingbuffer_t*>(heap_caps_malloc(sizeof(StaticRingbuffer_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    s_pcm_rb_storage = static_cast<uint8_t*>(heap_caps_malloc(rb_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (s_pcm_rb_struct && s_pcm_rb_storage) {
        s_pcm_rb = xRingbufferCreateStatic(rb_size, RINGBUF_TYPE_BYTEBUF, s_pcm_rb_storage, s_pcm_rb_struct);
    } else {
        ESP_LOGE(TAG, "Failed to alloc PCM ring buffer in PSRAM");
        return ESP_ERR_NO_MEM;
    }

    s_opus_tcb = static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    s_opus_stack = static_cast<StackType_t*>(heap_caps_malloc(OPUS_TASK_STACK_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (s_opus_tcb && s_opus_stack) {
        xTaskCreateStaticPinnedToCore(
            opus_tx_task,
            "opus_tx",
            OPUS_TASK_STACK_BYTES / sizeof(StackType_t),
            nullptr,
            4,
            s_opus_stack,
            s_opus_tcb,
            1);
    } else {
        ESP_LOGE(TAG, "Failed to alloc Opus task stack in PSRAM");
        return ESP_ERR_NO_MEM;
    }

    xTaskCreate(xz_manager_task, "xz_mgr", 6144, nullptr, 4, nullptr);
    log_heap("xz_init");
    return ESP_OK;
}

esp_err_t xiaozhi_lite_set_ota_url(const char* url) {
    if (!url || !url[0]) return ESP_ERR_INVALID_ARG;
    std::snprintf(s_ota_url, sizeof(s_ota_url), "%s", url);
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        nvs_set_str(h, "ota_url", s_ota_url);
        err = nvs_commit(h);
        nvs_close(h);
    }
    s_reconnect_req.store(true);
    return err;
}

const char* xiaozhi_lite_get_ota_url(void) {
    return s_ota_url;
}

bool xiaozhi_lite_is_connected(void) {
    return s_ws_up.load() && s_hello_ok.load();
}

bool xiaozhi_lite_is_listening(void) {
    return s_listening.load();
}

void xiaozhi_lite_start_listening(void) {
    if (!s_ws_up.load() || !s_hello_ok.load()) {
        s_want_listen.store(true);
        notify(XzLiteState::Connecting, "DANG NOI XIAOZHI...");
        return;
    }
    if (!s_listening.exchange(true)) {
        log_heap("listen_start");
        send_listen_cmd("start");
        notify(XzLiteState::Listening, "DANG NGHE...");
    }
}

void xiaozhi_lite_stop_listening(void) {
    if (s_listening.exchange(false)) {
        send_listen_cmd("stop");
        notify(XzLiteState::Idle, "SAN SANG");
    }
}

void xiaozhi_lite_toggle(void) {
    if (s_listening.load()) {
        xiaozhi_lite_stop_listening();
    } else {
        xiaozhi_lite_start_listening();
    }
}

void xiaozhi_lite_feed_pcm(const int16_t* pcm, size_t samples) {
    if (!s_pcm_rb || !s_listening.load() || !pcm || samples == 0) return;
    xRingbufferSend(s_pcm_rb, pcm, samples * sizeof(int16_t), 0);
}
