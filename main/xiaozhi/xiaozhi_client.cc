#include "xiaozhi_client.h"

#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board_hal.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lab_mcp_tools.h"
#include "ota_manager.h"

#if defined(__has_include)
#if __has_include("opus_encoder.h") && __has_include("opus.h")
#define XIAOZHI_USE_OPUS 1
#include "opus.h"
#else
#define XIAOZHI_USE_OPUS 0
#endif
#else
#define XIAOZHI_USE_OPUS 0
#endif

XiaozhiTouchOutcome XiaozhiTouchMachine::on_press(XiaozhiState current_state) {
    XiaozhiTouchOutcome out = {};
    out.next_state = current_state;
    if (pressed_) {
        return out;
    }
    pressed_ = true;
    hold_confirmed_ = false;
    ++generation_;

    if (current_state == XiaozhiState::Speaking) {
        out.barge_in_stopped = true;
        out.next_state = XiaozhiState::Idle;
        out.subtitle = "Đã ngắt phát — giữ để nói";
    }
    return out;
}

XiaozhiTouchOutcome XiaozhiTouchMachine::on_hold_timer(uint32_t gen, bool ws_connected) {
    XiaozhiTouchOutcome out = {};
    if (!pressed_ || gen != generation_ || hold_confirmed_) {
        return out;
    }
    hold_confirmed_ = true;
    out.play_touch_chime = true;
    if (ws_connected) {
        out.start_listening = true;
        out.next_state = XiaozhiState::Listening;
        out.subtitle = "Đang nghe...";
    } else {
        out.show_offline_notice = true;
        out.next_state = XiaozhiState::Idle;
        out.subtitle = "Chưa kết nối Xiaozhi (Offline)";
    }
    return out;
}

XiaozhiTouchOutcome XiaozhiTouchMachine::on_release(XiaozhiState current_state, bool ws_connected) {
    XiaozhiTouchOutcome out = {};
    out.next_state = current_state;
    if (!pressed_) {
        return out;
    }
    pressed_ = false;
    ++generation_;

    if (hold_confirmed_) {
        hold_confirmed_ = false;
        if (current_state == XiaozhiState::Listening) {
            out.stop_listening = true;
            out.next_state = XiaozhiState::Idle;
            out.subtitle = ws_connected ? "Đang xử lý..." : "Chưa kết nối Xiaozhi (Offline)";
        }
    }
    return out;
}

namespace {

constexpr const char* TAG = "xz_client";
constexpr size_t WS_TEXT_RX_MAX = 8192;
constexpr size_t WS_BIN_RX_MAX = 2048;
constexpr size_t PCM_FRAME_SAMPLES = 960;        // 60ms @ 16kHz mono
constexpr size_t MAX_OPUS_DECODE_SAMPLES = 1920;  // up to 120ms @ 16kHz mono
constexpr size_t OPUS_TX_PACKET_MAX = 1024;

enum TaskBits : uint32_t {
    BIT_HOLD_TIMER = (1u << 0),
    BIT_TOUCH_RELEASE = (1u << 1),
    BIT_CONFIG_UPDATE = (1u << 2),
};

struct ClientCtx {
    XiaozhiReadOnlyCallbacks cbs = {};
    XiaozhiState state = XiaozhiState::Idle;
    XiaozhiTouchMachine touch;

    SemaphoreHandle_t lock = nullptr;
    TaskHandle_t worker_task = nullptr;
    TaskHandle_t mic_task = nullptr;
    esp_timer_handle_t hold_timer = nullptr;
    esp_websocket_client_handle_t ws = nullptr;

    bool initialized = false;
    bool ws_connected = false;
    bool hello_acked = false;
    bool mic_streaming = false;
    bool speaker_abort = false;
    bool ota_pending_retry = false;
    std::atomic<bool> raw_touch_down{false};

    char ota_url[160] = {};
    char ws_url[160] = {};
    char ws_token[128] = {};
    char device_id[24] = {};
    char session_id[64] = {};
    uint8_t volume = 75;
    uint8_t brightness = 80;

    char* ws_rx_buf = nullptr;
    size_t ws_rx_len = 0;
    uint8_t* ws_bin_buf = nullptr;
    size_t ws_bin_len = 0;
    bool ws_rx_is_bin = false;
    bool use_opus_audio = (XIAOZHI_USE_OPUS != 0);
#if XIAOZHI_USE_OPUS
    OpusEncoder* opus_enc = nullptr;
    OpusDecoder* opus_dec = nullptr;
    int16_t* opus_rx_pcm = nullptr;
    uint8_t* opus_tx_buf = nullptr;
#endif
};

ClientCtx g_ctx;

void set_state_and_notify(XiaozhiState new_state, const char* subtitle) {
    g_ctx.state = new_state;
    if (g_ctx.cbs.on_state_change != nullptr) {
        g_ctx.cbs.on_state_change(new_state, subtitle ? subtitle : "");
    }
}

void send_ws_json(cJSON* obj) {
    if (obj == nullptr || g_ctx.ws == nullptr || !esp_websocket_client_is_connected(g_ctx.ws)) {
        return;
    }
    char* text = cJSON_PrintUnformatted(obj);
    if (text != nullptr) {
        esp_websocket_client_send_text(g_ctx.ws, text, (int)strlen(text), pdMS_TO_TICKS(1000));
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
    cJSON_AddStringToObject(audio, "format", g_ctx.use_opus_audio ? "opus" : "pcm");
    cJSON_AddNumberToObject(audio, "sample_rate", 16000);
    cJSON_AddNumberToObject(audio, "channels", 1);
    cJSON_AddNumberToObject(audio, "frame_duration", 60);
    cJSON_AddItemToObject(root, "audio_params", audio);
    send_ws_json(root);
    cJSON_Delete(root);
}

void send_listen_state(const char* state_str) {
    cJSON* root = cJSON_CreateObject();
    if (g_ctx.session_id[0] != '\0') {
        cJSON_AddStringToObject(root, "session_id", g_ctx.session_id);
    }
    cJSON_AddStringToObject(root, "type", "listen");
    cJSON_AddStringToObject(root, "state", state_str);
    if (strcmp(state_str, "start") == 0) {
        cJSON_AddStringToObject(root, "mode", "manual");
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
    cJSON_AddStringToObject(root, "reason", reason ? reason : "barge_in");
    send_ws_json(root);
    cJSON_Delete(root);
}

void handle_ws_text_message(const char* json_str) {
    cJSON* root = cJSON_Parse(json_str);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return;
    }

    const cJSON* type_item = cJSON_GetObjectItemCaseSensitive(root, "type");
    const char* type = cJSON_IsString(type_item) ? type_item->valuestring : "";

    if (strcmp(type, "hello") == 0) {
        const cJSON* sid = cJSON_GetObjectItemCaseSensitive(root, "session_id");
        if (cJSON_IsString(sid) && sid->valuestring) {
            snprintf(g_ctx.session_id, sizeof(g_ctx.session_id), "%s", sid->valuestring);
        }
#if XIAOZHI_USE_OPUS
        const bool opus_ready = (g_ctx.opus_enc != nullptr && g_ctx.opus_dec != nullptr &&
                                 g_ctx.opus_rx_pcm != nullptr && g_ctx.opus_tx_buf != nullptr);
#else
        const bool opus_ready = false;
#endif
        g_ctx.use_opus_audio = opus_ready;
        const cJSON* ap = cJSON_GetObjectItemCaseSensitive(root, "audio_params");
        if (cJSON_IsObject(ap)) {
            const cJSON* fmt = cJSON_GetObjectItemCaseSensitive(ap, "format");
            if (cJSON_IsString(fmt) && fmt->valuestring) {
                if (strcmp(fmt->valuestring, "pcm") == 0) {
                    g_ctx.use_opus_audio = false;
                } else if (strcmp(fmt->valuestring, "opus") == 0 && opus_ready) {
                    g_ctx.use_opus_audio = true;
                }
            }
        }
        g_ctx.hello_acked = true;
        set_state_and_notify(XiaozhiState::Idle, "Xiaozhi đã sẵn sàng");
    } else if (strcmp(type, "tts") == 0) {
        const cJSON* st = cJSON_GetObjectItemCaseSensitive(root, "state");
        const char* st_str = cJSON_IsString(st) ? st->valuestring : "";
        if (strcmp(st_str, "start") == 0) {
            g_ctx.speaker_abort = false;
            g_ctx.mic_streaming = false;
#if XIAOZHI_USE_OPUS
            if (g_ctx.opus_dec != nullptr) {
                opus_decoder_ctl(g_ctx.opus_dec, OPUS_RESET_STATE);
            }
#endif
            board_audio_set_mode(AudioMode::TxSpeaker);
            set_state_and_notify(XiaozhiState::Speaking, "Đang trả lời...");
        } else if (strcmp(st_str, "sentence_start") == 0) {
            const cJSON* txt = cJSON_GetObjectItemCaseSensitive(root, "text");
            const char* sub = (cJSON_IsString(txt) && txt->valuestring) ? txt->valuestring : "Đang trả lời...";
            set_state_and_notify(XiaozhiState::Speaking, sub);
        } else if (strcmp(st_str, "stop") == 0) {
            board_audio_set_mode(AudioMode::Idle);
            if (g_ctx.state == XiaozhiState::Speaking) {
                set_state_and_notify(XiaozhiState::Idle, "Sẵn sàng");
            }
        }
    } else if (strcmp(type, "stt") == 0) {
        const cJSON* txt = cJSON_GetObjectItemCaseSensitive(root, "text");
        if (cJSON_IsString(txt) && txt->valuestring) {
            set_state_and_notify(g_ctx.state, txt->valuestring);
        }
    } else if (strcmp(type, "mcp") == 0) {
        const cJSON* payload = cJSON_GetObjectItemCaseSensitive(root, "payload");
        if (cJSON_IsObject(payload)) {
            char* req_str = cJSON_PrintUnformatted(payload);
            if (req_str != nullptr) {
                char* resp_str = static_cast<char*>(malloc(4096));
                if (resp_str != nullptr) {
                    if (lab_mcp_handle_rpc(req_str, resp_str, 4096)) {
                        cJSON* resp_payload = cJSON_Parse(resp_str);
                        if (resp_payload != nullptr) {
                            cJSON* env = cJSON_CreateObject();
                            if (g_ctx.session_id[0] != '\0') {
                                cJSON_AddStringToObject(env, "session_id", g_ctx.session_id);
                            }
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

void ws_event_handler(void* handler_args, esp_event_base_t base, int32_t event_id, void* event_data) {
    (void)handler_args;
    (void)base;
    auto* data = static_cast<esp_websocket_event_data_t*>(event_data);

    switch (event_id) {
        case WEBSOCKET_EVENT_CONNECTED:
            g_ctx.ws_connected = true;
            g_ctx.hello_acked = false;
            send_hello_message();
            ESP_LOGI(TAG, "WS connected");
            break;
        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED:
            g_ctx.ws_connected = false;
            g_ctx.hello_acked = false;
            g_ctx.mic_streaming = false;
            board_audio_set_mode(AudioMode::Idle);
            set_state_and_notify(XiaozhiState::Idle, "Mất kết nối Xiaozhi");
            break;
        case WEBSOCKET_EVENT_ERROR:
            g_ctx.ws_connected = false;
            ESP_LOGW(TAG, "WS error (type=%d, tls=0x%x, errno=%d)",
                     data ? (int)data->error_handle.error_type : -1,
                     data ? (unsigned)data->error_handle.esp_tls_last_esp_err : 0u,
                     data ? data->error_handle.esp_transport_sock_errno : 0);
            set_state_and_notify(XiaozhiState::Error, "Lỗi kết nối Xiaozhi");
            break;
        case WEBSOCKET_EVENT_DATA:
            if (data == nullptr) {
                break;
            }
            if (data->op_code == 0x01 || (data->op_code == 0x00 && !g_ctx.ws_rx_is_bin)) {
                // Text frame (or text continuation)
                g_ctx.ws_rx_is_bin = false;
                if (g_ctx.ws_rx_buf != nullptr && data->payload_offset == 0) {
                    g_ctx.ws_rx_len = 0;
                }
                if (g_ctx.ws_rx_buf != nullptr && data->data_len > 0) {
                    size_t avail = WS_TEXT_RX_MAX - 1 - g_ctx.ws_rx_len;
                    size_t copy_n = ((size_t)data->data_len < avail) ? (size_t)data->data_len : avail;
                    if (copy_n > 0) {
                        memcpy(g_ctx.ws_rx_buf + g_ctx.ws_rx_len, data->data_ptr, copy_n);
                        g_ctx.ws_rx_len += copy_n;
                        g_ctx.ws_rx_buf[g_ctx.ws_rx_len] = '\0';
                    }
                }
                if (data->fin && g_ctx.ws_rx_buf != nullptr && g_ctx.ws_rx_len > 0) {
                    handle_ws_text_message(g_ctx.ws_rx_buf);
                    g_ctx.ws_rx_len = 0;
                }
            } else if (data->op_code == 0x02 || (data->op_code == 0x00 && g_ctx.ws_rx_is_bin)) {
                g_ctx.ws_rx_is_bin = !data->fin;
                if (g_ctx.state != XiaozhiState::Speaking || g_ctx.speaker_abort) {
                    if (data->fin) {
                        g_ctx.ws_bin_len = 0;
                    }
                    break;
                }
                if (g_ctx.use_opus_audio) {
#if XIAOZHI_USE_OPUS
                    const uint8_t* pkt_ptr = nullptr;
                    size_t pkt_len = 0;
                    if (data->payload_offset == 0 && data->fin && data->data_len > 0) {
                        pkt_ptr = reinterpret_cast<const uint8_t*>(data->data_ptr);
                        pkt_len = (size_t)data->data_len;
                    } else if (g_ctx.ws_bin_buf != nullptr) {
                        if (data->payload_offset == 0) {
                            g_ctx.ws_bin_len = 0;
                        }
                        size_t avail = WS_BIN_RX_MAX - g_ctx.ws_bin_len;
                        size_t copy_n = ((size_t)data->data_len < avail) ? (size_t)data->data_len : avail;
                        if (copy_n > 0) {
                            memcpy(g_ctx.ws_bin_buf + g_ctx.ws_bin_len, data->data_ptr, copy_n);
                            g_ctx.ws_bin_len += copy_n;
                        }
                        if (data->fin) {
                            pkt_ptr = g_ctx.ws_bin_buf;
                            pkt_len = g_ctx.ws_bin_len;
                            g_ctx.ws_bin_len = 0;
                        }
                    }
                    if (pkt_ptr != nullptr && pkt_len > 0 &&
                        g_ctx.opus_dec != nullptr && g_ctx.opus_rx_pcm != nullptr) {
                        int decoded = opus_decode(g_ctx.opus_dec, pkt_ptr, (opus_int32)pkt_len,
                                                  g_ctx.opus_rx_pcm, MAX_OPUS_DECODE_SAMPLES, 0);
                        if (decoded > 0) {
                            board_audio_write_pcm(g_ctx.opus_rx_pcm, (size_t)decoded, 120);
                        }
                    }
#endif
                } else if (data->data_len >= 2) {
                    // Raw 16kHz PCM playback fallback
                    size_t samples = (size_t)data->data_len / sizeof(int16_t);
                    board_audio_write_pcm(reinterpret_cast<const int16_t*>(data->data_ptr),
                                          samples, 120);
                }
            }
            break;
        default:
            break;
    }
}

void hold_timer_cb(void* arg) {
    (void)arg;
    if (g_ctx.worker_task != nullptr) {
        xTaskNotify(g_ctx.worker_task, BIT_HOLD_TIMER, eSetBits);
    }
}

void mic_capture_task(void* arg) {
    (void)arg;
    int16_t* pcm = static_cast<int16_t*>(malloc(PCM_FRAME_SAMPLES * sizeof(int16_t)));
    while (true) {
        if (!g_ctx.mic_streaming || !g_ctx.ws_connected || g_ctx.ws == nullptr || pcm == nullptr) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        size_t out_read = 0;
        if (board_audio_read_pcm(pcm, PCM_FRAME_SAMPLES, &out_read, 80) == ESP_OK && out_read > 0) {
            if (g_ctx.mic_streaming && esp_websocket_client_is_connected(g_ctx.ws)) {
#if XIAOZHI_USE_OPUS
                if (g_ctx.use_opus_audio && g_ctx.opus_enc != nullptr && g_ctx.opus_tx_buf != nullptr) {
                    if (out_read < PCM_FRAME_SAMPLES) {
                        memset(pcm + out_read, 0, (PCM_FRAME_SAMPLES - out_read) * sizeof(int16_t));
                    }
                    int enc_len = opus_encode(g_ctx.opus_enc, pcm, PCM_FRAME_SAMPLES,
                                              g_ctx.opus_tx_buf, OPUS_TX_PACKET_MAX);
                    if (enc_len > 0) {
                        esp_websocket_client_send_bin(
                            g_ctx.ws, reinterpret_cast<const char*>(g_ctx.opus_tx_buf),
                            enc_len, pdMS_TO_TICKS(150));
                    }
                } else
#endif
                {
                    esp_websocket_client_send_bin(g_ctx.ws,
                                                  reinterpret_cast<const char*>(pcm),
                                                  (int)(out_read * sizeof(int16_t)),
                                                  pdMS_TO_TICKS(150));
                }
            }
        }
    }
}

void reconnect_websocket(void) {
    if (g_ctx.ws != nullptr) {
        esp_websocket_client_stop(g_ctx.ws);
        esp_websocket_client_destroy(g_ctx.ws);
        g_ctx.ws = nullptr;
        g_ctx.ws_connected = false;
        g_ctx.hello_acked = false;
    }

    char target_ws[160] = {};
    snprintf(target_ws, sizeof(target_ws), "%s", g_ctx.ws_url);
    if (g_ctx.ota_url[0] != '\0') {
        XiaozhiOtaInfo ota = {};
        esp_err_t ota_err = ota_fetch_metadata(g_ctx.ota_url, g_ctx.device_id, &ota);
        if (ota_err == ESP_OK) {
            if (ota.has_activation) {
                char msg[96] = {};
                snprintf(msg, sizeof(msg), "Mã kích hoạt: %s", ota.activation_code);
                ESP_LOGI(TAG, ">>> XIAOZHI ACTIVATION CODE: %s (Device-Id: %s) <<<",
                         ota.activation_code, g_ctx.device_id);
                set_state_and_notify(XiaozhiState::Idle, msg);
                g_ctx.ota_pending_retry = true;
                return;
            }
            if (ota.has_websocket) {
                snprintf(target_ws, sizeof(target_ws), "%s", ota.ws_url);
                snprintf(g_ctx.ws_token, sizeof(g_ctx.ws_token), "%s", ota.ws_token);
            }
        } else {
            ESP_LOGW(TAG, "OTA fetch failed (%s) for device %s",
                     esp_err_to_name(ota_err), g_ctx.device_id);
        }
    }

    if (target_ws[0] == '\0') {
        g_ctx.ota_pending_retry = (g_ctx.ota_url[0] != '\0');
        ESP_LOGI(TAG, "No WS endpoint configured yet; staying offline-ready");
        return;
    }
    g_ctx.ota_pending_retry = false;
    ESP_LOGI(TAG, "Connecting WS: %s (Device-Id: %s)", target_ws, g_ctx.device_id);

    char headers[320] = {};
    snprintf(headers, sizeof(headers),
             "Protocol-Version: 1\r\nDevice-Id: %s\r\nClient-Id: %s\r\n%s%s%s",
             g_ctx.device_id,
             g_ctx.device_id,
             (g_ctx.ws_token[0] != '\0') ? "Authorization: Bearer " : "",
             (g_ctx.ws_token[0] != '\0') ? g_ctx.ws_token : "",
             (g_ctx.ws_token[0] != '\0') ? "\r\n" : "");

    esp_websocket_client_config_t cfg = {};
    cfg.uri = target_ws;
    cfg.headers = headers;
    cfg.task_stack = 20480;
    cfg.reconnect_timeout_ms = 5000;
    cfg.network_timeout_ms = 8000;
    if (strncmp(target_ws, "wss://", 6) == 0) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }

    g_ctx.ws = esp_websocket_client_init(&cfg);
    if (g_ctx.ws != nullptr) {
        esp_websocket_register_events(g_ctx.ws, WEBSOCKET_EVENT_ANY, ws_event_handler, nullptr);
        esp_websocket_client_start(g_ctx.ws);
    }
}

void xiaozhi_worker_task(void* arg) {
    (void)arg;
    uint32_t bits = 0;
    while (true) {
        TickType_t wait_ticks = g_ctx.ota_pending_retry ? pdMS_TO_TICKS(10000) : portMAX_DELAY;
        BaseType_t got = xTaskNotifyWait(0, 0xFFFFFFFFu, &bits, wait_ticks);
        if (got == pdFALSE) {
            if (g_ctx.ota_pending_retry) {
                reconnect_websocket();
            }
            continue;
        }

        if ((bits & BIT_HOLD_TIMER) != 0 && g_ctx.raw_touch_down.load()) {
            xSemaphoreTake(g_ctx.lock, portMAX_DELAY);
            uint32_t gen = g_ctx.touch.generation();
            bool online = g_ctx.ws_connected && g_ctx.hello_acked;
            XiaozhiTouchOutcome out = g_ctx.touch.on_hold_timer(gen, online);
            xSemaphoreGive(g_ctx.lock);

            if (out.play_touch_chime) {
                board_audio_play_chime(ChimeType::TouchHold);
            }
            if (out.start_listening) {
#if XIAOZHI_USE_OPUS
                if (g_ctx.opus_enc != nullptr) {
                    opus_encoder_ctl(g_ctx.opus_enc, OPUS_RESET_STATE);
                }
#endif
                set_state_and_notify(XiaozhiState::Listening, out.subtitle);
                send_listen_state("start");
                board_audio_set_mode(AudioMode::RxMic);
                g_ctx.mic_streaming = true;
            } else if (out.show_offline_notice) {
                board_audio_set_mode(AudioMode::Idle);
                set_state_and_notify(XiaozhiState::Idle, out.subtitle);
            }
        }

        if ((bits & BIT_TOUCH_RELEASE) != 0) {
            xSemaphoreTake(g_ctx.lock, portMAX_DELAY);
            bool online = g_ctx.ws_connected && g_ctx.hello_acked;
            XiaozhiTouchOutcome out = g_ctx.touch.on_release(g_ctx.state, online);
            xSemaphoreGive(g_ctx.lock);

            if (out.stop_listening) {
                g_ctx.mic_streaming = false;
                board_audio_set_mode(AudioMode::Idle);
                send_listen_state("stop");
                set_state_and_notify(out.next_state, out.subtitle);
            }
        }

        if ((bits & BIT_CONFIG_UPDATE) != 0) {
            reconnect_websocket();
        }
    }
}

}  // namespace

bool xiaozhi_is_connected(void) {
    return g_ctx.ws_connected && g_ctx.hello_acked;
}

esp_err_t xiaozhi_bridge_init(const XiaozhiReadOnlyCallbacks* cbs) {
    if (g_ctx.initialized) {
        if (cbs != nullptr) {
            g_ctx.cbs = *cbs;
            lab_mcp_set_callbacks(cbs);
        }
        return ESP_OK;
    }

    if (cbs != nullptr) {
        g_ctx.cbs = *cbs;
    }
    lab_mcp_set_callbacks(&g_ctx.cbs);
    ota_get_device_id(g_ctx.device_id, sizeof(g_ctx.device_id));

    g_ctx.lock = xSemaphoreCreateMutex();
    g_ctx.ws_rx_buf = static_cast<char*>(calloc(1, WS_TEXT_RX_MAX));
    g_ctx.ws_bin_buf = static_cast<uint8_t*>(calloc(1, WS_BIN_RX_MAX));
    if (g_ctx.lock == nullptr || g_ctx.ws_rx_buf == nullptr || g_ctx.ws_bin_buf == nullptr) {
        return ESP_ERR_NO_MEM;
    }

#if XIAOZHI_USE_OPUS
    {
        int opus_err = OPUS_OK;
        g_ctx.opus_enc = opus_encoder_create(16000, 1, OPUS_APPLICATION_VOIP, &opus_err);
        if (g_ctx.opus_enc != nullptr && opus_err == OPUS_OK) {
            // Complexity 0 disables multi-state NSQ_del_dec (~10KB stack + >50% CPU saved on ESP32)
            opus_encoder_ctl(g_ctx.opus_enc, OPUS_SET_COMPLEXITY(0));
            opus_encoder_ctl(g_ctx.opus_enc, OPUS_SET_BITRATE(24000));
            opus_encoder_ctl(g_ctx.opus_enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
        }
        g_ctx.opus_dec = opus_decoder_create(16000, 1, &opus_err);
        g_ctx.opus_rx_pcm = static_cast<int16_t*>(calloc(MAX_OPUS_DECODE_SAMPLES, sizeof(int16_t)));
        g_ctx.opus_tx_buf = static_cast<uint8_t*>(calloc(1, OPUS_TX_PACKET_MAX));
        if (g_ctx.opus_enc == nullptr || g_ctx.opus_dec == nullptr ||
            g_ctx.opus_rx_pcm == nullptr || g_ctx.opus_tx_buf == nullptr) {
            ESP_LOGW(TAG, "Opus init incomplete, falling back to PCM");
            g_ctx.use_opus_audio = false;
        }
    }
#endif

    esp_timer_create_args_t targs = {};
    targs.callback = hold_timer_cb;
    targs.name = "xz_hold_150ms";
    esp_err_t err = esp_timer_create(&targs, &g_ctx.hold_timer);
    if (err != ESP_OK) {
        return err;
    }

    if (xTaskCreate(xiaozhi_worker_task, "xz_worker", 10240, nullptr, 5, &g_ctx.worker_task) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create xz_worker task");
        return ESP_ERR_NO_MEM;
    }

    const uint32_t mic_stack = (XIAOZHI_USE_OPUS && g_ctx.use_opus_audio) ? 32768 : 4096;
    BaseType_t mic_ok = xTaskCreate(mic_capture_task, "xz_mic", mic_stack, nullptr, 5, &g_ctx.mic_task);
#if XIAOZHI_USE_OPUS
    if (mic_ok != pdPASS && g_ctx.use_opus_audio) {
        ESP_LOGW(TAG, "xz_mic 32KB stack alloc failed; retrying 28KB");
        mic_ok = xTaskCreate(mic_capture_task, "xz_mic", 28672, nullptr, 5, &g_ctx.mic_task);
    }
    if (mic_ok != pdPASS && g_ctx.use_opus_audio) {
        ESP_LOGW(TAG, "xz_mic 28KB stack alloc failed; falling back to PCM (4KB)");
        g_ctx.use_opus_audio = false;
        if (g_ctx.opus_enc != nullptr) {
            opus_encoder_destroy(g_ctx.opus_enc);
            g_ctx.opus_enc = nullptr;
        }
        mic_ok = xTaskCreate(mic_capture_task, "xz_mic", 4096, nullptr, 5, &g_ctx.mic_task);
    }
#endif
    if (mic_ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create xz_mic task");
        return ESP_ERR_NO_MEM;
    }

    g_ctx.initialized = true;
    set_state_and_notify(XiaozhiState::Idle, "Nhấn giữ để nói với Xiaozhi");
    return ESP_OK;
}

XiaozhiState xiaozhi_get_state(void) {
    return g_ctx.state;
}

void xiaozhi_on_touch_press(void) {
    if (!g_ctx.initialized) {
        return;
    }
    g_ctx.raw_touch_down.store(true);
    xSemaphoreTake(g_ctx.lock, portMAX_DELAY);
    XiaozhiTouchOutcome out = g_ctx.touch.on_press(g_ctx.state);
    if (out.barge_in_stopped) {
        g_ctx.speaker_abort = true;
        g_ctx.mic_streaming = false;
        g_ctx.state = XiaozhiState::Idle;
    }
    xSemaphoreGive(g_ctx.lock);

    if (out.barge_in_stopped) {
        board_audio_set_mode(AudioMode::Idle);
        send_abort_message("barge_in");
        set_state_and_notify(XiaozhiState::Idle, out.subtitle);
    }

    esp_timer_stop(g_ctx.hold_timer);
    esp_timer_start_once(g_ctx.hold_timer, XiaozhiTouchMachine::kHoldThresholdMs * 1000ULL);
}

void xiaozhi_on_touch_release(void) {
    if (!g_ctx.initialized) {
        return;
    }
    g_ctx.raw_touch_down.store(false);
    esp_timer_stop(g_ctx.hold_timer);
    if (g_ctx.worker_task != nullptr) {
        xTaskNotify(g_ctx.worker_task, BIT_TOUCH_RELEASE, eSetBits);
    }
}

esp_err_t xiaozhi_apply_runtime_config(const char* ota_url,
                                       const char* ws_url,
                                       uint8_t volume,
                                       uint8_t brightness) {
    if (volume > 100) volume = 100;
    if (brightness > 100) brightness = 100;

    g_ctx.volume = volume;
    g_ctx.brightness = brightness;
    board_audio_set_volume(volume);
    board_lcd_set_brightness(brightness);

    g_ctx.ws_token[0] = '\0';
    if (ota_url != nullptr) {
        snprintf(g_ctx.ota_url, sizeof(g_ctx.ota_url), "%s", ota_url);
    }
    if (ws_url != nullptr) {
        snprintf(g_ctx.ws_url, sizeof(g_ctx.ws_url), "%s", ws_url);
    }

    if (g_ctx.initialized && g_ctx.worker_task != nullptr) {
        xTaskNotify(g_ctx.worker_task, BIT_CONFIG_UPDATE, eSetBits);
    }
    return ESP_OK;
}
