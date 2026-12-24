#include "xiaozhi_client.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "board_hal.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lab_mcp_tools.h"
#include "ota_manager.h"
#include "wake_word_engine.h"

#if __has_include("opus.h")
#include "opus.h"
#define XIAOZHI_USE_OPUS 1
#else
#define XIAOZHI_USE_OPUS 0
#endif

namespace {

constexpr const char* TAG = "xiaozhi_4b";
constexpr const char* DEFAULT_WS_URL = "wss://aclab-3.tail700392.ts.net/xiaozhi/v1/";
constexpr const char* DEFAULT_OTA_URL = "https://aclab-3.tail700392.ts.net/xiaozhi/ota/";
constexpr size_t PCM_FRAME_SAMPLES = 960;  // 60ms @ 16kHz
constexpr size_t OPUS_TX_PACKET_MAX = 512;
constexpr size_t MAX_OPUS_DECODE_SAMPLES = 1920;
constexpr size_t WS_TEXT_RX_MAX = 8192;
constexpr size_t WS_BIN_RX_MAX = 4096;

enum TaskBits : uint32_t {
    BIT_RECONNECT   = (1U << 0),
    BIT_WAKE_WORD   = (1U << 1),
    BIT_TOGGLE_CHAT = (1U << 2),
    BIT_VAD_SPEECH  = (1U << 3),
    BIT_TTS_DONE    = (1U << 4),
};

struct ClientCtx {
    XiaozhiReadOnlyCallbacks cbs = {};
    esp_websocket_client_handle_t ws = nullptr;
    TaskHandle_t worker_task = nullptr;
    SemaphoreHandle_t tx_mtx = nullptr;

    char ota_url[160] = {};
    char ws_url[160] = {};
    char session_id[64] = {};
    char device_mac[24] = {};
    char ws_headers[384] = {};

    std::atomic<XiaozhiState> state{XiaozhiState::Idle};
    std::atomic<bool> ws_connected{false};
    std::atomic<bool> hello_acked{false};
    std::atomic<bool> mic_streaming{false};
    std::atomic<bool> speaker_abort{false};
    std::atomic<bool> use_opus{false};

    bool wake_word_enabled = true;
    bool aec_enabled = true;
    uint8_t follow_up_sec = 8;
    bool ota_pending_retry = false;
    int64_t next_ota_retry_ms = 0;
    int64_t follow_up_until_ms = 0;
    int64_t guard_until_ms = 0;
    bool initialized = false;

    char* ws_rx_buf = nullptr;
    size_t ws_rx_len = 0;
    bool ws_rx_is_bin = false;
    uint8_t* ws_bin_buf = nullptr;
    size_t ws_bin_len = 0;

    // Accumulate 16kHz AEC-cleaned PCM into 60ms (960-sample) Opus frames
    int16_t* pcm_acc = nullptr;
    size_t pcm_acc_len = 0;

#if XIAOZHI_USE_OPUS
    OpusEncoder* opus_enc = nullptr;
    OpusDecoder* opus_dec = nullptr;
    int16_t* opus_rx_pcm = nullptr;
    uint8_t* opus_tx_buf = nullptr;
#endif
};

ClientCtx g_ctx;

int64_t now_ms() { return esp_timer_get_time() / 1000LL; }

void set_state_and_notify(XiaozhiState st, const char* subtitle) {
    g_ctx.state.store(st);
    if (g_ctx.cbs.on_state_change) {
        g_ctx.cbs.on_state_change(st, subtitle ? subtitle : "");
    }
}

void send_ws_json(cJSON* obj) {
    if (!obj || !g_ctx.ws || !esp_websocket_client_is_connected(g_ctx.ws)) return;
    char* text = cJSON_PrintUnformatted(obj);
    if (text) {
        if (g_ctx.tx_mtx) xSemaphoreTake(g_ctx.tx_mtx, pdMS_TO_TICKS(200));
        esp_websocket_client_send_text(g_ctx.ws, text, static_cast<int>(std::strlen(text)), pdMS_TO_TICKS(500));
        if (g_ctx.tx_mtx) xSemaphoreGive(g_ctx.tx_mtx);
        cJSON_free(text);
    }
}

void send_hello_message(void) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "hello");
    cJSON_AddNumberToObject(root, "version", 1);
    cJSON* features = cJSON_CreateObject();
    cJSON_AddBoolToObject(features, "mcp", 1);
    cJSON_AddItemToObject(root, "features", features);
    cJSON_AddStringToObject(root, "transport", "websocket");
    cJSON* audio = cJSON_CreateObject();
    cJSON_AddStringToObject(audio, "format", g_ctx.use_opus.load() ? "opus" : "pcm");
    cJSON_AddNumberToObject(audio, "sample_rate", 16000);
    cJSON_AddNumberToObject(audio, "channels", 1);
    cJSON_AddNumberToObject(audio, "frame_duration", 60);
    cJSON_AddItemToObject(root, "audio_params", audio);
    send_ws_json(root);
    cJSON_Delete(root);
}

void send_listen_state(const char* state_str, const char* mode = "auto") {
    cJSON* root = cJSON_CreateObject();
    if (g_ctx.session_id[0] != '\0') {
        cJSON_AddStringToObject(root, "session_id", g_ctx.session_id);
    }
    cJSON_AddStringToObject(root, "type", "listen");
    cJSON_AddStringToObject(root, "state", state_str);
    if (std::strcmp(state_str, "start") == 0) {
        cJSON_AddStringToObject(root, "mode", mode ? mode : "auto");
    }
    send_ws_json(root);
    cJSON_Delete(root);
}

void send_abort_message(const char* reason) {
    cJSON* root = cJSON_CreateObject();
    if (g_ctx.session_id[0] != '\0') {
        cJSON_AddStringToObject(root, "session_id", g_ctx.session_id);
    }
    cJSON_AddStringToObject(root, "type", "abort");
    cJSON_AddStringToObject(root, "reason", reason ? reason : "wake_word_detected");
    send_ws_json(root);
    cJSON_Delete(root);
}

void start_listening_turn(bool play_chime) {
    if (!g_ctx.ws_connected.load()) {
        set_state_and_notify(XiaozhiState::Idle, "Xiaozhi đang ngoại tuyến");
        return;
    }
    if (g_ctx.state.load() == XiaozhiState::Speaking) {
        g_ctx.speaker_abort.store(true);
        board_audio_flush_playback();
        send_abort_message("barge_in");
    }
    if (play_chime) {
        board_audio_play_chime(ChimeType::WakeWord);
    }
    g_ctx.pcm_acc_len = 0;
    g_ctx.follow_up_until_ms = 0;
    send_listen_state("start", "auto");
    g_ctx.mic_streaming.store(true);
    set_state_and_notify(XiaozhiState::Listening, "Đang nghe bạn nói...");
}

void stop_listening_turn(void) {
    g_ctx.mic_streaming.store(false);
    g_ctx.pcm_acc_len = 0;
    send_listen_state("stop");
    if (g_ctx.state.load() == XiaozhiState::Listening) {
        set_state_and_notify(XiaozhiState::Thinking, "Đang suy nghĩ...");
    }
}

void handle_ws_text_message(const char* json_str) {
    cJSON* root = cJSON_Parse(json_str);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return;
    }

    const cJSON* type_item = cJSON_GetObjectItemCaseSensitive(root, "type");
    const char* type = cJSON_IsString(type_item) ? type_item->valuestring : "";

    if (std::strcmp(type, "hello") == 0) {
        const cJSON* sid = cJSON_GetObjectItemCaseSensitive(root, "session_id");
        if (cJSON_IsString(sid) && sid->valuestring) {
            std::snprintf(g_ctx.session_id, sizeof(g_ctx.session_id), "%s", sid->valuestring);
        }
#if XIAOZHI_USE_OPUS
        bool opus_ready = (g_ctx.opus_enc && g_ctx.opus_dec && g_ctx.opus_rx_pcm && g_ctx.opus_tx_buf);
#else
        bool opus_ready = false;
#endif
        g_ctx.use_opus.store(opus_ready);
        const cJSON* ap = cJSON_GetObjectItemCaseSensitive(root, "audio_params");
        if (cJSON_IsObject(ap)) {
            const cJSON* fmt = cJSON_GetObjectItemCaseSensitive(ap, "format");
            if (cJSON_IsString(fmt) && fmt->valuestring) {
                if (std::strcmp(fmt->valuestring, "pcm") == 0) g_ctx.use_opus.store(false);
                else if (std::strcmp(fmt->valuestring, "opus") == 0 && opus_ready) g_ctx.use_opus.store(true);
            }
        }
        g_ctx.hello_acked.store(true);
        ESP_LOGI(TAG, "Xiaozhi hello ACKed! session=%s format=%s",
                 g_ctx.session_id, g_ctx.use_opus.load() ? "opus" : "pcm");
        set_state_and_notify(XiaozhiState::Idle, "Sẵn sàng • Gọi \"Hi ESP\" hoặc chạm màn hình");
    } else if (std::strcmp(type, "llm") == 0) {
        const cJSON* emo = cJSON_GetObjectItemCaseSensitive(root, "emotion");
        if (cJSON_IsString(emo) && emo->valuestring && g_ctx.cbs.on_emotion_change) {
            g_ctx.cbs.on_emotion_change(xiaozhi_parse_emotion(emo->valuestring));
        }
    } else if (std::strcmp(type, "tts") == 0) {
        const cJSON* st = cJSON_GetObjectItemCaseSensitive(root, "state");
        const char* st_str = cJSON_IsString(st) ? st->valuestring : "";
        if (std::strcmp(st_str, "start") == 0) {
            g_ctx.speaker_abort.store(false);
            g_ctx.mic_streaming.store(false);
#if XIAOZHI_USE_OPUS
            if (g_ctx.opus_dec) opus_decoder_ctl(g_ctx.opus_dec, OPUS_RESET_STATE);
#endif
            set_state_and_notify(XiaozhiState::Speaking, "Đang trả lời...");
        } else if (std::strcmp(st_str, "sentence_start") == 0) {
            const cJSON* txt = cJSON_GetObjectItemCaseSensitive(root, "text");
            const char* sub = (cJSON_IsString(txt) && txt->valuestring) ? txt->valuestring : "Đang trả lời...";
            set_state_and_notify(XiaozhiState::Speaking, sub);
        } else if (std::strcmp(st_str, "stop") == 0) {
            if (g_ctx.worker_task) {
                xTaskNotify(g_ctx.worker_task, BIT_TTS_DONE, eSetBits);
            }
        }
    } else if (std::strcmp(type, "stt") == 0) {
        const cJSON* txt = cJSON_GetObjectItemCaseSensitive(root, "text");
        if (cJSON_IsString(txt) && txt->valuestring) {
            set_state_and_notify(XiaozhiState::Thinking, txt->valuestring);
        }
    } else if (std::strcmp(type, "mcp") == 0) {
        const cJSON* payload = cJSON_GetObjectItemCaseSensitive(root, "payload");
        if (cJSON_IsObject(payload)) {
            char* req_str = cJSON_PrintUnformatted(payload);
            if (req_str) {
                char* resp_str = static_cast<char*>(malloc(4096));
                if (resp_str) {
                    if (lab_mcp_handle_rpc(req_str, resp_str, 4096)) {
                        cJSON* resp_payload = cJSON_Parse(resp_str);
                        if (resp_payload) {
                            cJSON* env = cJSON_CreateObject();
                            if (g_ctx.session_id[0]) cJSON_AddStringToObject(env, "session_id", g_ctx.session_id);
                            cJSON_AddStringToObject(env, "type", "mcp");
                            cJSON_AddItemToObject(env, "payload", resp_payload);
                            send_ws_json(env);
                            cJSON_Delete(env);
                        }
                    }
                    free(resp_str);
                }
                cJSON_free(req_str);
            }
        }
    }

    cJSON_Delete(root);
}

void ws_event_handler(void* /*args*/, esp_event_base_t /*base*/, int32_t event_id, void* event_data) {
    auto* data = static_cast<esp_websocket_event_data_t*>(event_data);
    switch (event_id) {
        case WEBSOCKET_EVENT_CONNECTED:
            g_ctx.ws_connected.store(true);
            g_ctx.hello_acked.store(false);
            send_hello_message();
            ESP_LOGI(TAG, "WS connected");
            break;
        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED:
            g_ctx.ws_connected.store(false);
            g_ctx.hello_acked.store(false);
            g_ctx.mic_streaming.store(false);
            board_audio_flush_playback();
            set_state_and_notify(XiaozhiState::Idle, "Mất kết nối Xiaozhi — đang thử lại...");
            if (g_ctx.ota_url[0]) {
                g_ctx.ota_pending_retry = true;
                g_ctx.next_ota_retry_ms = now_ms() + 6000;
            }
            break;
        case WEBSOCKET_EVENT_ERROR:
            g_ctx.ws_connected.store(false);
            set_state_and_notify(XiaozhiState::Error, "Lỗi kết nối Xiaozhi");
            break;
        case WEBSOCKET_EVENT_DATA:
            if (!data) break;
            if (data->op_code == 0x01 || (data->op_code == 0x00 && !g_ctx.ws_rx_is_bin)) {
                g_ctx.ws_rx_is_bin = false;
                if (g_ctx.ws_rx_buf && data->payload_offset == 0) g_ctx.ws_rx_len = 0;
                if (g_ctx.ws_rx_buf && data->data_len > 0) {
                    size_t avail = WS_TEXT_RX_MAX - 1 - g_ctx.ws_rx_len;
                    size_t n = std::min(static_cast<size_t>(data->data_len), avail);
                    if (n > 0) {
                        std::memcpy(g_ctx.ws_rx_buf + g_ctx.ws_rx_len, data->data_ptr, n);
                        g_ctx.ws_rx_len += n;
                        g_ctx.ws_rx_buf[g_ctx.ws_rx_len] = '\0';
                    }
                }
                if (data->fin && g_ctx.ws_rx_buf && g_ctx.ws_rx_len > 0) {
                    handle_ws_text_message(g_ctx.ws_rx_buf);
                    g_ctx.ws_rx_len = 0;
                }
            } else if (data->op_code == 0x02 || (data->op_code == 0x00 && g_ctx.ws_rx_is_bin)) {
                g_ctx.ws_rx_is_bin = !data->fin;
                if (g_ctx.state.load() != XiaozhiState::Speaking || g_ctx.speaker_abort.load()) {
                    if (data->fin) g_ctx.ws_bin_len = 0;
                    break;
                }
                // Decode Opus and enqueue into NON-BLOCKING PSRAM jitter ring buffer!
                if (g_ctx.use_opus.load()) {
#if XIAOZHI_USE_OPUS
                    const uint8_t* pkt_ptr = nullptr;
                    size_t pkt_len = 0;
                    if (data->payload_offset == 0 && data->fin && data->data_len > 0) {
                        pkt_ptr = reinterpret_cast<const uint8_t*>(data->data_ptr);
                        pkt_len = static_cast<size_t>(data->data_len);
                    } else if (g_ctx.ws_bin_buf) {
                        if (data->payload_offset == 0) g_ctx.ws_bin_len = 0;
                        size_t avail = WS_BIN_RX_MAX - g_ctx.ws_bin_len;
                        size_t n = std::min(static_cast<size_t>(data->data_len), avail);
                        if (n > 0) {
                            std::memcpy(g_ctx.ws_bin_buf + g_ctx.ws_bin_len, data->data_ptr, n);
                            g_ctx.ws_bin_len += n;
                        }
                        if (data->fin) {
                            pkt_ptr = g_ctx.ws_bin_buf;
                            pkt_len = g_ctx.ws_bin_len;
                            g_ctx.ws_bin_len = 0;
                        }
                    }
                    if (pkt_ptr && pkt_len > 0 && g_ctx.opus_dec && g_ctx.opus_rx_pcm) {
                        int decoded = opus_decode(g_ctx.opus_dec, pkt_ptr, static_cast<opus_int32>(pkt_len),
                                                  g_ctx.opus_rx_pcm, MAX_OPUS_DECODE_SAMPLES, 0);
                        if (decoded > 0) {
                            board_audio_write_pcm(g_ctx.opus_rx_pcm, static_cast<size_t>(decoded), 40);
                        }
                    }
#endif
                } else if (data->data_len >= 2) {
                    board_audio_write_pcm(reinterpret_cast<const int16_t*>(data->data_ptr),
                                          static_cast<size_t>(data->data_len) / sizeof(int16_t), 40);
                }
            }
            break;
        default:
            break;
    }
}

void on_afe_wake_word(const char* /*word*/) {
    if (now_ms() < g_ctx.guard_until_ms) return;
    if (g_ctx.worker_task) {
        xTaskNotify(g_ctx.worker_task, BIT_WAKE_WORD, eSetBits);
    }
}

void on_afe_vad_change(bool speaking) {
    if (!speaking) return;
    int64_t t = now_ms();
    if (t >= g_ctx.guard_until_ms && g_ctx.follow_up_until_ms > 0 && t < g_ctx.follow_up_until_ms &&
        g_ctx.state.load() == XiaozhiState::Idle) {
        if (g_ctx.worker_task) {
            xTaskNotify(g_ctx.worker_task, BIT_VAD_SPEECH, eSetBits);
        }
    }
}

void on_afe_audio_pcm(const int16_t* pcm, size_t samples) {
    if (!g_ctx.mic_streaming.load() || !g_ctx.ws_connected.load() || !g_ctx.ws || !g_ctx.pcm_acc) {
        return;
    }
    size_t idx = 0;
    while (idx < samples) {
        size_t take = std::min(PCM_FRAME_SAMPLES - g_ctx.pcm_acc_len, samples - idx);
        std::memcpy(g_ctx.pcm_acc + g_ctx.pcm_acc_len, pcm + idx, take * sizeof(int16_t));
        g_ctx.pcm_acc_len += take;
        idx += take;

        if (g_ctx.pcm_acc_len == PCM_FRAME_SAMPLES) {
            g_ctx.pcm_acc_len = 0;
            if (!g_ctx.mic_streaming.load() || !esp_websocket_client_is_connected(g_ctx.ws)) break;
#if XIAOZHI_USE_OPUS
            if (g_ctx.use_opus.load() && g_ctx.opus_enc && g_ctx.opus_tx_buf) {
                int enc_len = opus_encode(g_ctx.opus_enc, g_ctx.pcm_acc, PCM_FRAME_SAMPLES,
                                          g_ctx.opus_tx_buf, OPUS_TX_PACKET_MAX);
                if (enc_len > 0) {
                    if (g_ctx.tx_mtx) xSemaphoreTake(g_ctx.tx_mtx, pdMS_TO_TICKS(100));
                    esp_websocket_client_send_bin(g_ctx.ws, reinterpret_cast<const char*>(g_ctx.opus_tx_buf),
                                                  enc_len, pdMS_TO_TICKS(120));
                    if (g_ctx.tx_mtx) xSemaphoreGive(g_ctx.tx_mtx);
                }
            } else
#endif
            {
                if (g_ctx.tx_mtx) xSemaphoreTake(g_ctx.tx_mtx, pdMS_TO_TICKS(100));
                esp_websocket_client_send_bin(g_ctx.ws, reinterpret_cast<const char*>(g_ctx.pcm_acc),
                                              static_cast<int>(PCM_FRAME_SAMPLES * sizeof(int16_t)), pdMS_TO_TICKS(120));
                if (g_ctx.tx_mtx) xSemaphoreGive(g_ctx.tx_mtx);
            }
        }
    }
}

void reconnect_websocket(void) {
    if (g_ctx.ws) {
        esp_websocket_client_stop(g_ctx.ws);
        esp_websocket_client_destroy(g_ctx.ws);
        g_ctx.ws = nullptr;
    }
    g_ctx.ws_connected.store(false);
    g_ctx.hello_acked.store(false);
    g_ctx.mic_streaming.store(false);

    char target_ws[160] = {};
    char target_token[128] = {};
    if (g_ctx.ota_url[0]) {
        XiaozhiOtaInfo ota = {};
        esp_err_t ota_err = ota_fetch_metadata(g_ctx.ota_url, g_ctx.device_mac, &ota);
        if (ota_err == ESP_OK) {
            if (ota.has_activation && ota.activation_code[0]) {
                char msg[160];
                std::snprintf(msg, sizeof(msg), "Mã kích hoạt AI: %s (MAC %s)",
                              ota.activation_code, g_ctx.device_mac);
                ESP_LOGW(TAG, ">>> XIAOZHI ACTIVATION CODE: %s (Device-Id: %s) <<<",
                         ota.activation_code, g_ctx.device_mac);
                set_state_and_notify(XiaozhiState::Idle, msg);
                g_ctx.ota_pending_retry = true;
                g_ctx.next_ota_retry_ms = now_ms() + 10000;
                return;  // Keep code on screen; retry OTA every 10s until bound!
            }
            if (ota.has_websocket && ota.ws_url[0]) {
                std::snprintf(target_ws, sizeof(target_ws), "%s", ota.ws_url);
                std::snprintf(target_token, sizeof(target_token), "%s", ota.ws_token);
            }
        } else {
            ESP_LOGW(TAG, "OTA fetch failed (%s) for %s; scheduling OTA retry in 5s",
                     esp_err_to_name(ota_err), g_ctx.device_mac);
            set_state_and_notify(XiaozhiState::Idle, "Đang kết nối lại máy chủ AI...");
            g_ctx.ota_pending_retry = true;
            g_ctx.next_ota_retry_ms = now_ms() + 5000;
            return;
        }
    }
    if (target_ws[0] == '\0') {
        std::snprintf(target_ws, sizeof(target_ws), "%s", g_ctx.ws_url[0] ? g_ctx.ws_url : DEFAULT_WS_URL);
    }
    g_ctx.ota_pending_retry = false;

    // Client-Id MUST match Device-Id (MAC) to match OTA registration on xiaozhi-esp32-server!
    if (target_token[0]) {
        std::snprintf(g_ctx.ws_headers, sizeof(g_ctx.ws_headers),
                      "Protocol-Version: 1\r\nDevice-Id: %s\r\nClient-Id: %s\r\nAuthorization: Bearer %s\r\n",
                      g_ctx.device_mac, g_ctx.device_mac, target_token);
    } else {
        std::snprintf(g_ctx.ws_headers, sizeof(g_ctx.ws_headers),
                      "Protocol-Version: 1\r\nDevice-Id: %s\r\nClient-Id: %s\r\n",
                      g_ctx.device_mac, g_ctx.device_mac);
    }

    esp_websocket_client_config_t cfg = {};
    cfg.uri = target_ws;
    cfg.headers = g_ctx.ws_headers;
    cfg.buffer_size = 4096;
    cfg.task_stack = 16384;  // Required for mbedTLS cert bundle + Opus decode in WS task
    cfg.reconnect_timeout_ms = 5000;
    cfg.network_timeout_ms = 8000;
    if (std::strncmp(target_ws, "wss://", 6) == 0) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }

    g_ctx.ws = esp_websocket_client_init(&cfg);
    if (!g_ctx.ws) {
        set_state_and_notify(XiaozhiState::Error, "Không tạo được WS client");
        return;
    }
    esp_websocket_register_events(g_ctx.ws, WEBSOCKET_EVENT_ANY, ws_event_handler, nullptr);
    esp_err_t serr = esp_websocket_client_start(g_ctx.ws);
    if (serr != ESP_OK) {
        ESP_LOGE(TAG, "esp_websocket_client_start failed: %s", esp_err_to_name(serr));
        set_state_and_notify(XiaozhiState::Error, "Lỗi khởi động WS task");
        return;
    }
    ESP_LOGI(TAG, "Connecting Xiaozhi WS: %s (Device-Id: %s)", target_ws, g_ctx.device_mac);
}

void xiaozhi_worker_task(void* /*arg*/) {
    while (true) {
        uint32_t bits = 0;
        xTaskNotifyWait(0, 0xFFFFFFFFU, &bits, pdMS_TO_TICKS(250));

        if (bits & BIT_RECONNECT) {
            reconnect_websocket();
        } else if (g_ctx.ota_pending_retry && now_ms() >= g_ctx.next_ota_retry_ms) {
            reconnect_websocket();
        }
        if (bits & BIT_WAKE_WORD) {
            ESP_LOGI(TAG, "Handling Wake Word -> start listening");
            start_listening_turn(true);
        }
        if (bits & BIT_VAD_SPEECH) {
            ESP_LOGI(TAG, "Follow-up VAD speech -> continuing conversation");
            start_listening_turn(false);
        }
        if (bits & BIT_TOGGLE_CHAT) {
            XiaozhiState cur = g_ctx.state.load();
            if (cur == XiaozhiState::Speaking) {
                g_ctx.speaker_abort.store(true);
                board_audio_flush_playback();
                send_abort_message("user_tap");
                set_state_and_notify(XiaozhiState::Idle, "Đã ngắt lời AI");
            } else if (cur == XiaozhiState::Listening) {
                stop_listening_turn();
            } else {
                start_listening_turn(true);
            }
        }
        if (bits & BIT_TTS_DONE) {
            // Wait briefly for jitter buffer to finish draining cleanly
            int wait_loops = 0;
            while (board_audio_is_playing() && !g_ctx.speaker_abort.load() && wait_loops < 60) {
                vTaskDelay(pdMS_TO_TICKS(30));
                ++wait_loops;
            }
            if (g_ctx.state.load() == XiaozhiState::Speaking) {
                set_state_and_notify(XiaozhiState::Idle,
                                     g_ctx.follow_up_sec > 0 ? "Đang chờ câu tiếp theo..." : "Sẵn sàng");
                g_ctx.guard_until_ms = now_ms() + 350;
                g_ctx.follow_up_until_ms =
                    (g_ctx.follow_up_sec > 0) ? (now_ms() + 350 + static_cast<int64_t>(g_ctx.follow_up_sec) * 1000LL) : 0;
            }
        }

        // Clear follow-up prompt text once follow-up window expires
        if (g_ctx.follow_up_until_ms > 0 && now_ms() >= g_ctx.follow_up_until_ms &&
            g_ctx.state.load() == XiaozhiState::Idle) {
            g_ctx.follow_up_until_ms = 0;
            set_state_and_notify(XiaozhiState::Idle, "Sẵn sàng • Gọi \"Hi ESP\" hoặc chạm màn hình");
        }
    }
}

}  // namespace

XiaozhiEmotion xiaozhi_parse_emotion(const char* name) {
    if (!name || !name[0]) return XiaozhiEmotion::Neutral;
    if (std::strcmp(name, "happy") == 0 || std::strcmp(name, "funny") == 0 || std::strcmp(name, "relaxed") == 0)
        return XiaozhiEmotion::Happy;
    if (std::strcmp(name, "laughing") == 0 || std::strcmp(name, "silly") == 0)
        return XiaozhiEmotion::Laughing;
    if (std::strcmp(name, "loving") == 0 || std::strcmp(name, "kissy") == 0 || std::strcmp(name, "delicious") == 0)
        return XiaozhiEmotion::Loving;
    if (std::strcmp(name, "winking") == 0) return XiaozhiEmotion::Winking;
    if (std::strcmp(name, "surprised") == 0 || std::strcmp(name, "shocked") == 0)
        return XiaozhiEmotion::Surprised;
    if (std::strcmp(name, "thinking") == 0) return XiaozhiEmotion::Thinking;
    if (std::strcmp(name, "sad") == 0 || std::strcmp(name, "crying") == 0) return XiaozhiEmotion::Sad;
    if (std::strcmp(name, "angry") == 0) return XiaozhiEmotion::Angry;
    if (std::strcmp(name, "sleepy") == 0) return XiaozhiEmotion::Sleepy;
    if (std::strcmp(name, "confused") == 0 || std::strcmp(name, "embarrassed") == 0)
        return XiaozhiEmotion::Confused;
    if (std::strcmp(name, "cool") == 0 || std::strcmp(name, "confident") == 0)
        return XiaozhiEmotion::Cool;
    return XiaozhiEmotion::Neutral;
}

bool xiaozhi_is_connected(void) { return g_ctx.ws_connected.load(); }
XiaozhiState xiaozhi_get_state(void) { return g_ctx.state.load(); }
bool xiaozhi_is_wake_word_active(void) { return wake_word_engine_is_active(); }

esp_err_t xiaozhi_bridge_init(const XiaozhiReadOnlyCallbacks* cbs) {
    if (g_ctx.initialized) {
        if (cbs) {
            g_ctx.cbs = *cbs;
            lab_mcp_set_callbacks(cbs);
        }
        return ESP_OK;
    }

    if (cbs) {
        g_ctx.cbs = *cbs;
        lab_mcp_set_callbacks(cbs);
    }

    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    std::snprintf(g_ctx.device_mac, sizeof(g_ctx.device_mac),
                  "%02x:%02x:%02x:%02x:%02x:%02x",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    std::snprintf(g_ctx.ota_url, sizeof(g_ctx.ota_url), "%s", DEFAULT_OTA_URL);
    std::snprintf(g_ctx.ws_url, sizeof(g_ctx.ws_url), "%s", DEFAULT_WS_URL);

    g_ctx.tx_mtx = xSemaphoreCreateMutex();
    g_ctx.ws_rx_buf = static_cast<char*>(heap_caps_malloc(WS_TEXT_RX_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    g_ctx.ws_bin_buf = static_cast<uint8_t*>(heap_caps_malloc(WS_BIN_RX_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    g_ctx.pcm_acc = static_cast<int16_t*>(heap_caps_calloc(PCM_FRAME_SAMPLES, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));

#if XIAOZHI_USE_OPUS
    int err_enc = OPUS_OK, err_dec = OPUS_OK;
    g_ctx.opus_enc = opus_encoder_create(16000, 1, OPUS_APPLICATION_VOIP, &err_enc);
    g_ctx.opus_dec = opus_decoder_create(16000, 1, &err_dec);
    g_ctx.opus_rx_pcm = static_cast<int16_t*>(heap_caps_malloc(MAX_OPUS_DECODE_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    g_ctx.opus_tx_buf = static_cast<uint8_t*>(heap_caps_malloc(OPUS_TX_PACKET_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (err_enc == OPUS_OK && err_dec == OPUS_OK && g_ctx.opus_enc && g_ctx.opus_dec) {
        opus_encoder_ctl(g_ctx.opus_enc, OPUS_SET_BITRATE(24000));
        opus_encoder_ctl(g_ctx.opus_enc, OPUS_SET_COMPLEXITY(3));
        opus_encoder_ctl(g_ctx.opus_enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
        g_ctx.use_opus.store(true);
        ESP_LOGI(TAG, "Opus 16kHz codec initialized");
    }
#endif

    xTaskCreatePinnedToCoreWithCaps(xiaozhi_worker_task, "xz_worker", 6144, nullptr, 4, &g_ctx.worker_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    WakeWordCallbacks ww_cbs = {};
    ww_cbs.on_wake_word = on_afe_wake_word;
    ww_cbs.on_vad_change = on_afe_vad_change;
    ww_cbs.on_audio_pcm = on_afe_audio_pcm;
    wake_word_engine_init(&ww_cbs, g_ctx.wake_word_enabled, g_ctx.aec_enabled);

    g_ctx.initialized = true;
    return ESP_OK;
}

void xiaozhi_on_touch_press(void) { xiaozhi_toggle_chat(); }
void xiaozhi_on_touch_release(void) {}

void xiaozhi_toggle_chat(void) {
    if (g_ctx.worker_task) {
        xTaskNotify(g_ctx.worker_task, BIT_TOGGLE_CHAT, eSetBits);
    }
}

esp_err_t xiaozhi_apply_runtime_config(const char* ota_url,
                                       const char* ws_url,
                                       uint8_t volume,
                                       uint8_t brightness,
                                       bool wake_word_enabled,
                                       bool aec_enabled,
                                       uint8_t follow_up_sec) {
    board_audio_set_volume(volume);
    board_lcd_set_brightness(brightness);

    g_ctx.wake_word_enabled = wake_word_enabled;
    g_ctx.aec_enabled = aec_enabled;
    g_ctx.follow_up_sec = (follow_up_sec > 30) ? 30 : follow_up_sec;
    wake_word_engine_set_enabled(wake_word_enabled, aec_enabled);

    if (ota_url && ota_url[0]) {
        std::snprintf(g_ctx.ota_url, sizeof(g_ctx.ota_url), "%s", ota_url);
    }
    if (ws_url && ws_url[0]) {
        std::snprintf(g_ctx.ws_url, sizeof(g_ctx.ws_url), "%s", ws_url);
    }
    if (g_ctx.worker_task) {
        xTaskNotify(g_ctx.worker_task, BIT_RECONNECT, eSetBits);
    }
    return ESP_OK;
}
