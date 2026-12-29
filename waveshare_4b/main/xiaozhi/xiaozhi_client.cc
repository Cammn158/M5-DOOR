#include "xiaozhi_client.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "ambient_audio_observer.h"
#include "board_hal.h"
#include "cJSON.h"
#include "contracts/assist_bridge.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_websocket_client.h"
#include "esp_wifi.h"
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
constexpr size_t PCM_FRAME_SAMPLES = 960;           // 60ms @ 16kHz
constexpr size_t TX_PCM_RING_SAMPLES = 98304;       // ~6.1s PSRAM backup TX ring buffer (192KB)
constexpr size_t TX_MAX_BACKLOG_FRAMES = 85;        // Keep up to 5.1s across Wi-Fi/TLS hiccups
constexpr size_t PRE_ROLL_DRAIN_MAX_FRAMES = 65;
constexpr uint32_t PRE_ROLL_DRAIN_PACE_MS = 22;
constexpr size_t FOLLOW_UP_PREROLL_SAMPLES = 9600;  // 600ms rolling pre-roll during follow-up
// Hands-free: a turn starts by itself after about 0.25 s of clear speech close to the panel, or less
// when it is loud, so that short commands count too.
constexpr size_t OPEN_MIC_PREROLL_SAMPLES = 19200;  // 1.2 s: what was said before the turn started
constexpr uint8_t OPEN_MIC_SCORE_START = 16;        // +2 per speech frame (32 ms), +4 if loud, -1 per other frame
constexpr uint8_t OPEN_MIC_SCORE_MAX = 40;
constexpr int16_t OPEN_MIC_MIN_PEAK = 900;          // speech from the far side of the room stays below
constexpr int64_t OPEN_MIC_HANGOVER_MS = 650LL;     // natural pauses must not cut the sentence
constexpr int64_t OPEN_MIC_NO_TEXT_MS = 12000LL;    // the server understood nothing (it needs 4-5 s for the text): go back quietly
constexpr int64_t OPEN_MIC_REST_MS[] = {2000, 6000, 15000, 30000};  // growing pause after empty turns
// Speech from half a meter away peaks at only 1000-3000 of 32767. Level it before encoding.
constexpr float MIC_TARGET_PEAK = 12000.0f;
constexpr float MIC_MAX_GAIN = 6.0f;
constexpr size_t OPUS_TX_PACKET_MAX = 512;
constexpr size_t MAX_OPUS_DECODE_SAMPLES = 1920;
constexpr size_t WS_TEXT_RX_MAX = 8192;
constexpr size_t WS_BIN_RX_MAX = 4096;
constexpr int64_t OTA_CACHE_TTL_MS = 30LL * 60LL * 1000LL;
constexpr int64_t OTA_BG_REFRESH_MS = 25LL * 60LL * 1000LL;
constexpr int64_t WS_CONNECT_TIMEOUT_MS = 18000LL;
// Always-on AI link: the socket stays open while idle and is reopened forever, with backoff on failures.
constexpr int64_t RELINK_CLEAN_MS = 1500LL;            // server recycled a healthy idle session
constexpr int64_t RELINK_AFTER_ERROR_MS = 4000LL;      // keep the error readable before retrying
constexpr int64_t RELINK_STABLE_MS = 20000LL;          // a session this old counts as healthy
constexpr int64_t RELINK_BACKOFF_MS[] = {2000, 5000, 10000, 20000, 40000, 60000};
constexpr uint8_t RELINK_OFFLINE_FAILS = 3;            // shown as offline from this many failures
constexpr size_t RELINK_MIN_FREE_INT = RELINK_MIN_FREE_INTERNAL;
constexpr int64_t REPLY_SILENCE_TIMEOUT_MS = 45000LL;  // no data this long while speaking = dead session
constexpr int64_t MIN_LISTEN_HOLD_MS = 650LL;
constexpr int64_t HANGOVER_SHORT_MS = 500LL;
constexpr int64_t HANGOVER_MED_MS = 600LL;
constexpr int64_t HANGOVER_LONG_MS = 650LL;
constexpr int64_t AUTO_TURN_MAX_MS = 22000LL;
constexpr int64_t LOCAL_VAD_NO_SPEECH_TIMEOUT_MS = 5000LL;
constexpr int64_t WAKE_SPEECH_SETTLE_MS = 750LL;
constexpr int64_t TTS_GUARD_MS = 650LL;
constexpr int64_t RESULT_TONES_MS = 330LL;     // the two tones after a command that was carried out here
constexpr int64_t NOTICE_MS = 5000LL;          // how long its result stays on the screen
constexpr int64_t FOLLOW_UP_MUSIC_MS = 4000LL; // do not keep the music waiting
constexpr size_t MCP_RESP_CAP = 16384;
constexpr int64_t LIGHT_ANSWER_MS = 5000LL;    // the lamp has obeyed: do not wait longer for the AI's comment
constexpr int16_t MIN_SPEECH_PEAK_THR = 450;
constexpr int16_t MAX_SPEECH_PEAK_THR = 2500;
constexpr uint8_t ENERGY_STREAK_MIN_FRAMES = 2;
constexpr uint16_t CROWD_NOISE_FLOOR_THR = 900;
constexpr uint32_t WS_SEND_BIN_TIMEOUT_MS = 8500;
constexpr uint32_t WS_SEND_JSON_MTX_MS = 9000;
constexpr uint32_t WS_NETWORK_TIMEOUT_MS = 12000;

enum TaskBits : uint32_t {
    BIT_OTA_REFRESH     = (1U << 0),
    BIT_WAKE_WORD       = (1U << 1),
    BIT_TOGGLE_CHAT     = (1U << 2),
    BIT_VAD_SPEECH      = (1U << 3),
    BIT_TTS_DONE        = (1U << 4),
    BIT_SEND_HELLO      = (1U << 5),
    BIT_WS_CLEANUP      = (1U << 6),
    BIT_WS_RECOVER_TURN = (1U << 7),
    BIT_PTT_START       = (1U << 8),
    BIT_PTT_STOP        = (1U << 9),
    BIT_CANCEL_TURN     = (1U << 10),
    BIT_LOCAL_COMMAND   = (1U << 11),  // the sentence is carried out here, see assist_bridge.h
    BIT_CUT_ANSWER      = (1U << 12),
};

struct ClientCtx {
    XiaozhiReadOnlyCallbacks cbs = {};
    esp_websocket_client_handle_t ws = nullptr;
    TaskHandle_t worker_task = nullptr;
    TaskHandle_t opus_tx_task = nullptr;
    SemaphoreHandle_t tx_mtx = nullptr;
    SemaphoreHandle_t tx_ring_mtx = nullptr;
    SemaphoreHandle_t info_mtx = nullptr;

    char ota_url[160] = {};
    char ws_url[160] = {};
    char cached_ws_url[160] = {};
    char cached_ws_token[128] = {};
    char session_id[64] = {};
    char device_mac[24] = {};
    char client_id[40] = {};
    char activation_code[16] = {};
    char activation_message[128] = {};
    char ws_headers[384] = {};

    std::atomic<XiaozhiState> state{XiaozhiState::Idle};
    std::atomic<bool> ota_ready{false};
    std::atomic<bool> activation_pending{false};
    std::atomic<bool> ws_connected{false};
    std::atomic<bool> ws_connecting{false};
    std::atomic<bool> ws_prewarming{false};
    std::atomic<bool> closing_turn{false};
    std::atomic<bool> hello_acked{false};
    std::atomic<bool> mic_streaming{false};
    std::atomic<bool> pre_roll_active{false};
    std::atomic<bool> pre_roll_draining{false};
    std::atomic<bool> follow_up_preroll{false};
    std::atomic<bool> hands_free{true};
    std::atomic<bool> open_mic{false};         // waiting for speech, follow_up_preroll is recording
    std::atomic<bool> auto_turn{false};        // this turn was started by hands-free
    std::atomic<bool> turn_got_text{false};
    std::atomic<uint8_t> open_mic_score{0};
    std::atomic<int16_t> open_mic_thr{OPEN_MIC_MIN_PEAK};
    std::atomic<uint8_t> open_mic_empty{0};
    int16_t open_mic_peak = 0;   // audio task only: loudest speech and best score since the last silence
    uint8_t open_mic_best = 0;
    int64_t open_mic_rest_until_ms = 0;
    bool hands_free_shown = false;
    std::atomic<bool> turn_recovering{false};
    std::atomic<bool> tail_draining{false};
    std::atomic<bool> wake_origin_turn{false};
    std::atomic<bool> saw_post_wake_silence{false};
    std::atomic<bool> mic_paused{false};
    std::atomic<bool> focus_mode{false};
    std::atomic<bool> ptt_manual_mode{false};
    std::atomic<bool> speaker_abort{false};
    std::atomic<bool> use_opus{false};
    std::atomic<bool> opus_enc_reset_req{false};
    std::atomic<bool> vad_speaking{false};
    std::atomic<bool> heard_speech_in_turn{false};
    std::atomic<int64_t> listen_started_ms{0};
    std::atomic<int64_t> silence_since_ms{0};
    std::atomic<int64_t> last_mic_energy_ms{0};
    std::atomic<int16_t> turn_speech_peak_thr{MIN_SPEECH_PEAK_THR};
    std::atomic<uint8_t> energy_streak_frames{0};
    std::atomic<int64_t> follow_up_until_atomic{0};
    std::atomic<uint32_t> follow_up_total_ms{0};
    std::atomic<int> last_ws_http_status{0};

    bool wake_word_enabled = true;
    bool aec_enabled = true;
    uint8_t follow_up_sec = 8;
    uint8_t ota_fail_count = 0;
    bool ota_retry_scheduled = false;
    bool pending_listen_after_hello = false;
    bool pending_listen_manual = false;
    bool pending_ptt_stop_after_hello = false;
    bool open_retried_after_ota = false;
    std::atomic<bool> turn_recovery_used{false};
    std::atomic<uint32_t> ws_gen{0};
    std::atomic<uint8_t> relink_fails{0};
    std::atomic<bool> drop_reply{false};     // user cancelled: ignore what is left of the old answer
    std::atomic<bool> local_turn{false};     // this sentence is done, the AI must not do it again
    std::atomic<bool> light_turn{false};     // the lamp is being switched while the AI answers
    std::atomic<bool> voiced{false};         // something of this answer was heard
    std::atomic<bool> name_required{false};  // hands-free turns only count when the panel is called by name
    int64_t notice_until_ms = 0;             // the idle subtitle shows a result until then
    std::atomic<int64_t> last_rx_ms{0};
    std::atomic<int64_t> link_up_since_ms{0};
    bool sta_was_online = false;
    uint8_t consecutive_tx_fails = 0;
    bool prev_preroll_draining = false;
    std::atomic<bool> turn_had_connected{false};
    int64_t next_ota_retry_ms = 0;
    int64_t next_relink_ms = 0;
    int64_t cached_ota_ms = 0;
    int64_t ws_connect_started_ms = 0;
    int64_t turn_req_ms = 0;
    int64_t ws_open_req_ms = 0;
    int64_t ws_ota_dur_ms = 0;
    int64_t ws_tls_dur_ms = 0;
    int64_t min_listen_hold_until_ms = 0;
    int64_t speech_active_ms = 0;
    int64_t last_worker_tick_ms = 0;
    int64_t follow_up_until_ms = 0;
    std::atomic<int64_t> guard_until_ms{0};
    int64_t thinking_since_ms = 0;
    uint32_t tx_frames_sent = 0;
    uint32_t tx_encode_us = 0;  // this turn, to see where a slow uplink loses its time
    uint32_t tx_send_us = 0;
    bool initialized = false;

    char* ws_rx_buf = nullptr;
    size_t ws_rx_len = 0;
    bool ws_rx_is_bin = false;
    uint8_t* ws_bin_buf = nullptr;
    size_t ws_bin_len = 0;

    int16_t* tx_ring = nullptr;
    size_t tx_ring_head = 0;
    size_t tx_ring_tail = 0;
    size_t tx_ring_count = 0;
    int16_t* pcm_acc = nullptr;

#if XIAOZHI_USE_OPUS
    OpusEncoder* opus_enc = nullptr;
    OpusDecoder* opus_dec = nullptr;
    int16_t* opus_rx_pcm = nullptr;
    uint8_t* opus_tx_buf = nullptr;
#endif
};

ClientCtx g_ctx;

int64_t now_ms() { return esp_timer_get_time() / 1000LL; }

bool is_sta_online() {
    return !g_ctx.cbs.is_sta_connected || g_ctx.cbs.is_sta_connected();
}

void set_activation_info(const char* code, const char* msg) {
    if (!g_ctx.info_mtx || xSemaphoreTake(g_ctx.info_mtx, pdMS_TO_TICKS(50)) != pdTRUE) return;
    std::snprintf(g_ctx.activation_code, sizeof(g_ctx.activation_code), "%s", code ? code : "");
    std::snprintf(g_ctx.activation_message, sizeof(g_ctx.activation_message), "%s", msg ? msg : "");
    xSemaphoreGive(g_ctx.info_mtx);
}

void clear_activation_info(void) {
    if (!g_ctx.info_mtx || xSemaphoreTake(g_ctx.info_mtx, pdMS_TO_TICKS(50)) != pdTRUE) return;
    g_ctx.activation_code[0] = '\0';
    g_ctx.activation_message[0] = '\0';
    xSemaphoreGive(g_ctx.info_mtx);
}

void get_activation_code_copy(char* out, size_t len) {
    if (!out || len == 0) return;
    out[0] = '\0';
    if (!g_ctx.info_mtx || xSemaphoreTake(g_ctx.info_mtx, pdMS_TO_TICKS(50)) != pdTRUE) return;
    std::snprintf(out, len, "%s", g_ctx.activation_code);
    xSemaphoreGive(g_ctx.info_mtx);
}

bool hands_free_live(void) {
    return g_ctx.hands_free.load() && !g_ctx.focus_mode.load() && !g_ctx.mic_paused.load() &&
           g_ctx.ws_connected.load() && g_ctx.hello_acked.load();
}

void format_idle_subtitle(char* out, size_t len) {
    if (!g_ctx.ws_connected.load() && g_ctx.activation_pending.load()) {
        char code[16] = {};
        get_activation_code_copy(code, sizeof(code));
        if (code[0] != '\0') {
            std::snprintf(out, len, "Mã AI: %s • MAC: %s", code, g_ctx.device_mac);
            return;
        }
    }
    if (g_ctx.focus_mode.load()) {
        std::snprintf(out, len, "Chế độ Họp • Đã tắt Wake Word (giữ tay để nói)");
        return;
    }
    if (hands_free_live()) {
        std::snprintf(out, len, g_ctx.name_required.load() ? "Gọi \"Trung ơi\" rồi nói • Mình đang nghe"
                                                           : "Cứ nói • Mình đang nghe nè");
        return;
    }
    if (!g_ctx.wake_word_enabled) {
        std::snprintf(out, len, "Sẵn sàng • Chạm màn hình để nói");
        return;
    }
    char label[48] = {};
    wake_word_engine_get_active_label(label, sizeof(label));
    if (!label[0]) std::snprintf(label, sizeof(label), "Hi ESP");
    std::snprintf(out, len, "Sẵn sàng • Gọi \"%s\" hoặc chạm màn hình", label);
}

void set_state_and_notify(XiaozhiState st, const char* subtitle) {
    g_ctx.state.store(st);
    assist_on_talk(st != XiaozhiState::Idle && st != XiaozhiState::Error);
    if (g_ctx.cbs.on_state_change) {
        g_ctx.cbs.on_state_change(st, subtitle ? subtitle : "");
    }
}

void tx_ring_flush(void) {
    if (!g_ctx.tx_ring_mtx) return;
    if (xSemaphoreTake(g_ctx.tx_ring_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        g_ctx.tx_ring_head = 0;
        g_ctx.tx_ring_tail = 0;
        g_ctx.tx_ring_count = 0;
        xSemaphoreGive(g_ctx.tx_ring_mtx);
    }
}

size_t tx_ring_size(void) {
    if (!g_ctx.tx_ring_mtx) return 0;
    size_t n = 0;
    if (xSemaphoreTake(g_ctx.tx_ring_mtx, pdMS_TO_TICKS(10)) == pdTRUE) {
        n = g_ctx.tx_ring_count;
        xSemaphoreGive(g_ctx.tx_ring_mtx);
    }
    return n;
}

void tx_ring_push(const int16_t* pcm, size_t samples, bool notify_tx, size_t cap_samples = TX_PCM_RING_SAMPLES) {
    if (!g_ctx.tx_ring || !g_ctx.tx_ring_mtx || !pcm || samples == 0) return;
    if (xSemaphoreTake(g_ctx.tx_ring_mtx, pdMS_TO_TICKS(5)) != pdTRUE) return;

    const size_t limit = std::min(cap_samples, TX_PCM_RING_SAMPLES);
    if (samples >= limit) {
        pcm += (samples - limit);
        samples = limit;
        g_ctx.tx_ring_head = 0;
        g_ctx.tx_ring_tail = 0;
        g_ctx.tx_ring_count = 0;
    } else if (g_ctx.tx_ring_count + samples > limit) {
        size_t drop = (g_ctx.tx_ring_count + samples) - limit;
        g_ctx.tx_ring_tail = (g_ctx.tx_ring_tail + drop) % TX_PCM_RING_SAMPLES;
        g_ctx.tx_ring_count -= drop;
    }

    size_t first = std::min(samples, TX_PCM_RING_SAMPLES - g_ctx.tx_ring_head);
    std::memcpy(g_ctx.tx_ring + g_ctx.tx_ring_head, pcm, first * sizeof(int16_t));
    size_t rem = samples - first;
    if (rem > 0) {
        std::memcpy(g_ctx.tx_ring, pcm + first, rem * sizeof(int16_t));
    }
    g_ctx.tx_ring_head = (g_ctx.tx_ring_head + samples) % TX_PCM_RING_SAMPLES;
    g_ctx.tx_ring_count += samples;

    bool has_frame = (g_ctx.tx_ring_count >= PCM_FRAME_SAMPLES);
    xSemaphoreGive(g_ctx.tx_ring_mtx);

    if (notify_tx && has_frame && g_ctx.opus_tx_task) {
        xTaskNotifyGive(g_ctx.opus_tx_task);
    }
}

bool tx_ring_peek_frame(int16_t* out_frame) {
    if (!g_ctx.tx_ring || !g_ctx.tx_ring_mtx || !out_frame) return false;
    if (xSemaphoreTake(g_ctx.tx_ring_mtx, pdMS_TO_TICKS(20)) != pdTRUE) return false;

    if (g_ctx.tx_ring_count < PCM_FRAME_SAMPLES) {
        xSemaphoreGive(g_ctx.tx_ring_mtx);
        return false;
    }

    if (g_ctx.pre_roll_draining.load()) {
        if (g_ctx.tx_ring_count <= 2 * PCM_FRAME_SAMPLES || g_ctx.tx_frames_sent >= PRE_ROLL_DRAIN_MAX_FRAMES) {
            g_ctx.pre_roll_draining.store(false);
        }
    } else {
        const size_t max_backlog_samples = TX_MAX_BACKLOG_FRAMES * PCM_FRAME_SAMPLES;
        if (g_ctx.tx_ring_count > max_backlog_samples) {
            size_t keep = max_backlog_samples;
            size_t drop = g_ctx.tx_ring_count - keep;
            g_ctx.tx_ring_tail = (g_ctx.tx_ring_tail + drop) % TX_PCM_RING_SAMPLES;
            g_ctx.tx_ring_count = keep;
        }
    }

    size_t first = std::min(PCM_FRAME_SAMPLES, TX_PCM_RING_SAMPLES - g_ctx.tx_ring_tail);
    std::memcpy(out_frame, g_ctx.tx_ring + g_ctx.tx_ring_tail, first * sizeof(int16_t));
    size_t rem = PCM_FRAME_SAMPLES - first;
    if (rem > 0) {
        std::memcpy(out_frame + first, g_ctx.tx_ring, rem * sizeof(int16_t));
    }
    xSemaphoreGive(g_ctx.tx_ring_mtx);
    return true;
}

void tx_ring_consume_frame(void) {
    if (!g_ctx.tx_ring_mtx) return;
    if (xSemaphoreTake(g_ctx.tx_ring_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        size_t drop = std::min(PCM_FRAME_SAMPLES, g_ctx.tx_ring_count);
        g_ctx.tx_ring_tail = (g_ctx.tx_ring_tail + drop) % TX_PCM_RING_SAMPLES;
        g_ctx.tx_ring_count -= drop;
        xSemaphoreGive(g_ctx.tx_ring_mtx);
    }
}

int send_ws_json(cJSON* obj) {
    if (!obj) return -1;
    char* text = cJSON_PrintUnformatted(obj);
    if (!text) return -1;
    int sent = -1;
    if (g_ctx.tx_mtx && xSemaphoreTake(g_ctx.tx_mtx, pdMS_TO_TICKS(WS_SEND_JSON_MTX_MS)) == pdTRUE) {
        if (g_ctx.ws && esp_websocket_client_is_connected(g_ctx.ws)) {
            sent = esp_websocket_client_send_text(
                g_ctx.ws, text, static_cast<int>(std::strlen(text)), pdMS_TO_TICKS(WS_SEND_BIN_TIMEOUT_MS));
        }
        xSemaphoreGive(g_ctx.tx_mtx);
    }
    cJSON_free(text);
    return sent;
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
    int sent = send_ws_json(root);
    cJSON_Delete(root);
    if (sent > 0) {
        ESP_LOGI(TAG, "Sent hello message (%d B, format=%s)", sent, g_ctx.use_opus.load() ? "opus" : "pcm");
    } else {
        ESP_LOGW(TAG, "Failed to send hello message (sent=%d, ws_connected=%d)",
                 sent, g_ctx.ws_connected.load() ? 1 : 0);
    }
}

int send_listen_state(const char* state_str, const char* mode = "auto") {
    cJSON* root = cJSON_CreateObject();
    if (g_ctx.session_id[0] != '\0') {
        cJSON_AddStringToObject(root, "session_id", g_ctx.session_id);
    }
    cJSON_AddStringToObject(root, "type", "listen");
    cJSON_AddStringToObject(root, "state", state_str);
    if (std::strcmp(state_str, "start") == 0) {
        cJSON_AddStringToObject(root, "mode", mode ? mode : "auto");
    }
    int sent = send_ws_json(root);
    cJSON_Delete(root);
    return sent;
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

void freeze_turn_noise_threshold(void) {
    AmbientAudioSnapshot snap{};
    ambient_audio_get_snapshot(&snap);
    int32_t nf = std::clamp<int32_t>(static_cast<int32_t>(snap.noise_floor), 100, 2000);
    int32_t thr = std::clamp<int32_t>((nf * 20) / 10, MIN_SPEECH_PEAK_THR, MAX_SPEECH_PEAK_THR);
    g_ctx.turn_speech_peak_thr.store(static_cast<int16_t>(thr));
    g_ctx.energy_streak_frames.store(0);
}

// Plans the next background connection. Never gives up: a panel nobody touches must recover by itself.
void schedule_relink(const char* reason, bool was_healthy, int64_t min_delay_ms = 0) {
    int64_t delay_ms = RELINK_CLEAN_MS;
    if (was_healthy) {
        g_ctx.relink_fails.store(0);
    } else {
        constexpr size_t kSteps = sizeof(RELINK_BACKOFF_MS) / sizeof(RELINK_BACKOFF_MS[0]);
        const uint8_t fails = g_ctx.relink_fails.load();
        delay_ms = RELINK_BACKOFF_MS[std::min<size_t>(fails, kSteps - 1)] +
                   static_cast<int64_t>(esp_random() % 1000U);
        if (fails < 250) g_ctx.relink_fails.store(static_cast<uint8_t>(fails + 1));
    }
    delay_ms = std::max(delay_ms, min_delay_ms);
    g_ctx.next_relink_ms = now_ms() + delay_ms;
    ESP_LOGI(TAG, "AI link down (%s, fails=%u) -> reconnect in %lldms", reason,
             static_cast<unsigned>(g_ctx.relink_fails.load()), static_cast<long long>(delay_ms));
}

bool link_was_healthy(void) {
    const int64_t up = g_ctx.link_up_since_ms.load();
    return up > 0 && (now_ms() - up) >= RELINK_STABLE_MS;
}

bool open_audio_channel(bool allow_ota_refresh, bool silent_prewarm = false);
void close_audio_channel(bool update_idle_ui, bool preserve_ring = false);

void start_listening_turn(bool play_chime, bool from_wake_word = false, bool manual_ptt = false) {
    if (g_ctx.mic_paused.load()) {
        set_state_and_notify(XiaozhiState::Idle, "Mic đang bận (Intercom)");
        return;
    }
    assist_on_talk(true);  // quiet before the chime
    g_ctx.ws_prewarming.store(false);
    g_ctx.relink_fails.store(0);
    g_ctx.next_relink_ms = 0;
    g_ctx.drop_reply.store(false);
    g_ctx.local_turn.store(false);
    g_ctx.light_turn.store(false);
    g_ctx.notice_until_ms = 0;
    g_ctx.closing_turn.store(false);
    g_ctx.consecutive_tx_fails = 0;
    g_ctx.speech_active_ms = 0;
    g_ctx.last_worker_tick_ms = now_ms();
    const bool by_touch_or_name = play_chime || from_wake_word || manual_ptt;
    const bool was_open_mic = g_ctx.open_mic.exchange(false);
    g_ctx.auto_turn.store(was_open_mic && !by_touch_or_name);
    g_ctx.turn_got_text.store(false);
    if (was_open_mic && by_touch_or_name) g_ctx.follow_up_preroll.store(false);  // only noise and the wake word in it
    const bool had_followup_preroll = g_ctx.follow_up_preroll.exchange(false) && (tx_ring_size() >= PCM_FRAME_SAMPLES);
    if (!g_ctx.ws_connected.load() || !g_ctx.hello_acked.load()) {
        g_ctx.turn_req_ms = now_ms();
        g_ctx.turn_had_connected.store(false);
        g_ctx.pending_listen_after_hello = true;
        g_ctx.pending_listen_manual = manual_ptt;
        g_ctx.pending_ptt_stop_after_hello = false;
        g_ctx.ptt_manual_mode.store(manual_ptt);
        g_ctx.open_retried_after_ota = false;
        if (play_chime) {
            board_audio_play_chime(ChimeType::WakeWord);
        }
        if (!g_ctx.pre_roll_active.load()) {
            if (!had_followup_preroll) {
                tx_ring_flush();
            }
            freeze_turn_noise_threshold();
            g_ctx.wake_origin_turn.store(from_wake_word);
            g_ctx.saw_post_wake_silence.store(!from_wake_word || !g_ctx.vad_speaking.load());
            g_ctx.heard_speech_in_turn.store(had_followup_preroll || manual_ptt);
            g_ctx.silence_since_ms.store(0);
            g_ctx.listen_started_ms.store(now_ms());
            g_ctx.pre_roll_active.store(true);
            ESP_LOGI(TAG, "Pre-roll buffering started (6s PSRAM) while opening WSS (manual=%d)", manual_ptt ? 1 : 0);
        }
        set_state_and_notify(XiaozhiState::Connecting,
                             manual_ptt ? "Đang giữ để nói — thả ra để gửi" : "Đang nghe (kết nối AI)...");
        if (!g_ctx.ws_connecting.load() && (!g_ctx.ws_connected.load() || g_ctx.ws == nullptr)) {
            if (!open_audio_channel(true, false)) {
                g_ctx.pending_listen_after_hello = false;
                g_ctx.pending_listen_manual = false;
                g_ctx.pending_ptt_stop_after_hello = false;
                g_ctx.ptt_manual_mode.store(false);
                g_ctx.pre_roll_active.store(false);
                g_ctx.listen_started_ms.store(0);
                tx_ring_flush();
            }
        }
        return;
    }
    if (g_ctx.state.load() == XiaozhiState::Speaking) {
        g_ctx.speaker_abort.store(true);
        board_audio_flush_playback();
        send_abort_message("barge_in");
    } else if (g_ctx.state.load() == XiaozhiState::Listening) {
        g_ctx.mic_streaming.store(false);
        tx_ring_flush();
        send_abort_message("wake_word_detected");
    } else if (g_ctx.state.load() == XiaozhiState::Thinking) {
        send_abort_message("new_question");
    }
    if (play_chime) {
        board_audio_play_chime(ChimeType::WakeWord);
    }
    const int64_t t_listen = now_ms();
    bool preserve_preroll = g_ctx.pre_roll_active.exchange(false) || had_followup_preroll;
    if (preserve_preroll) {
        g_ctx.pre_roll_draining.store(true);
        g_ctx.prev_preroll_draining = true;
        if (g_ctx.listen_started_ms.load() == 0) {
            g_ctx.listen_started_ms.store(t_listen);
        }
        g_ctx.silence_since_ms.store(0);
        g_ctx.min_listen_hold_until_ms = t_listen + MIN_LISTEN_HOLD_MS;
        if (had_followup_preroll || manual_ptt || (!g_ctx.wake_origin_turn.load() && g_ctx.vad_speaking.load())) {
            g_ctx.heard_speech_in_turn.store(true);
        }
    } else {
        tx_ring_flush();
        freeze_turn_noise_threshold();
        g_ctx.pre_roll_draining.store(false);
        g_ctx.prev_preroll_draining = false;
        g_ctx.wake_origin_turn.store(from_wake_word);
        g_ctx.saw_post_wake_silence.store(!from_wake_word || !g_ctx.vad_speaking.load());
        g_ctx.heard_speech_in_turn.store(manual_ptt);
        g_ctx.silence_since_ms.store(0);
        g_ctx.min_listen_hold_until_ms = t_listen + MIN_LISTEN_HOLD_MS;
        g_ctx.listen_started_ms.store(t_listen);
        g_ctx.turn_recovery_used.store(false);
    }
    g_ctx.ptt_manual_mode.store(manual_ptt);
    g_ctx.turn_recovering.store(false);
    g_ctx.tail_draining.store(false);
    g_ctx.opus_enc_reset_req.store(true);
    g_ctx.tx_frames_sent = 0;
    g_ctx.tx_encode_us = 0;
    g_ctx.tx_send_us = 0;
    g_ctx.follow_up_until_ms = 0;
    g_ctx.follow_up_until_atomic.store(0, std::memory_order_relaxed);
    g_ctx.follow_up_total_ms.store(0, std::memory_order_relaxed);
    g_ctx.thinking_since_ms = 0;
    send_listen_state("start", manual_ptt ? "manual" : "auto");
    g_ctx.mic_streaming.store(true);
    if (preserve_preroll && g_ctx.opus_tx_task) {
        xTaskNotifyGive(g_ctx.opus_tx_task);
    }
    ESP_LOGI(TAG, "Listening started (session=%s, mode=%s, opus=%d, preroll=%d, queued=%u, thr=%d)",
             g_ctx.session_id, manual_ptt ? "manual" : "auto",
             g_ctx.use_opus.load() ? 1 : 0,
             preserve_preroll ? 1 : 0, static_cast<unsigned>(tx_ring_size()),
             static_cast<int>(g_ctx.turn_speech_peak_thr.load()));
    set_state_and_notify(XiaozhiState::Listening,
                         manual_ptt ? "Đang giữ để nói — thả ra để gửi" : "Đang nghe bạn nói...");
}

void stop_listening_turn(bool play_earcon = true) {
    g_ctx.mic_streaming.store(false);
    g_ctx.closing_turn.store(false);
    g_ctx.pre_roll_active.store(false);
    g_ctx.pre_roll_draining.store(false);
    g_ctx.prev_preroll_draining = false;
    g_ctx.follow_up_preroll.store(false);
    g_ctx.turn_recovering.store(false);
    g_ctx.ptt_manual_mode.store(false);
    g_ctx.pending_listen_manual = false;
    g_ctx.pending_ptt_stop_after_hello = false;

    // Drain buffered speech tail (up to 3.5s) so uplink hiccups do not clip sentence endings
    if (g_ctx.ws_connected.load() && tx_ring_size() >= PCM_FRAME_SAMPLES) {
        const size_t pending_frames = tx_ring_size() / PCM_FRAME_SAMPLES;
        const int64_t drain_budget_ms = std::clamp<int64_t>(
            360LL + static_cast<int64_t>(pending_frames) * 45LL, 400LL, 3500LL);
        g_ctx.tail_draining.store(true);
        if (g_ctx.opus_tx_task) {
            xTaskNotifyGive(g_ctx.opus_tx_task);
        }
        int64_t deadline = now_ms() + drain_budget_ms;
        while (g_ctx.ws_connected.load() && tx_ring_size() >= PCM_FRAME_SAMPLES && now_ms() < deadline) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        g_ctx.tail_draining.store(false);
        if (tx_ring_size() >= PCM_FRAME_SAMPLES) {
            ESP_LOGW(TAG, "Tail drain budget (%lldms) hit with %u samples left",
                     static_cast<long long>(drain_budget_ms), static_cast<unsigned>(tx_ring_size()));
        }
    }

    g_ctx.heard_speech_in_turn.store(false);
    g_ctx.wake_origin_turn.store(false);
    g_ctx.saw_post_wake_silence.store(false);
    g_ctx.listen_started_ms.store(0);
    g_ctx.silence_since_ms.store(0);
    g_ctx.turn_recovery_used.store(false);
    tx_ring_flush();

    int sent = send_listen_state("stop");
    if (sent <= 0 && g_ctx.ws_connected.load()) {
        vTaskDelay(pdMS_TO_TICKS(50));
        sent = send_listen_state("stop");
    }
    if (play_earcon && !g_ctx.auto_turn.load()) {
        board_audio_play_tone(1100, 30);
    }
    const uint32_t sent_frames = std::max<uint32_t>(g_ctx.tx_frames_sent, 1);
    ESP_LOGI(TAG, "Listening stopped (tx_frames=%u, stop_sent=%d, per 60ms frame: encode %.1fms, send %.1fms)",
             static_cast<unsigned>(g_ctx.tx_frames_sent), sent,
             g_ctx.tx_encode_us / 1000.0f / sent_frames, g_ctx.tx_send_us / 1000.0f / sent_frames);
    if (g_ctx.state.load() == XiaozhiState::Listening) {
        g_ctx.thinking_since_ms = now_ms();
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
        g_ctx.ws_prewarming.store(false);
        const int64_t t_ack = now_ms();
        g_ctx.link_up_since_ms.store(t_ack);
        const int64_t hello_ms = (g_ctx.ws_connect_started_ms > 0) ? (t_ack - g_ctx.ws_connect_started_ms) : 0;
        const int64_t total_ms = (g_ctx.turn_req_ms > 0) ? (t_ack - g_ctx.turn_req_ms) : (g_ctx.ws_ota_dur_ms + g_ctx.ws_tls_dur_ms + hello_ms);
        g_ctx.ws_connect_started_ms = 0;
        g_ctx.turn_req_ms = 0;
        g_ctx.open_retried_after_ota = false;
        ESP_LOGI(TAG, "Xiaozhi hello ACKed! session=%s format=%s",
                 g_ctx.session_id, g_ctx.use_opus.load() ? "opus" : "pcm");
        ESP_LOGI(TAG, "Latency: ota=%lldms ws_tls=%lldms hello=%lldms total=%lldms free_int=%u largest_int=%u",
                 static_cast<long long>(g_ctx.ws_ota_dur_ms),
                 static_cast<long long>(g_ctx.ws_tls_dur_ms),
                 static_cast<long long>(hello_ms),
                 static_cast<long long>(total_ms),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        if (g_ctx.pending_listen_after_hello) {
            g_ctx.pending_listen_after_hello = false;
            if (g_ctx.worker_task) {
                xTaskNotify(g_ctx.worker_task, BIT_VAD_SPEECH, eSetBits);
            }
        } else {
            ESP_LOGI(TAG, "AI link up (always-on)");
            if (g_ctx.state.load() == XiaozhiState::Error) {
                char idle_sub[112] = {};
                format_idle_subtitle(idle_sub, sizeof(idle_sub));
                set_state_and_notify(XiaozhiState::Idle, idle_sub);
            }
        }
    } else if (std::strcmp(type, "llm") == 0) {
        const cJSON* emo = cJSON_GetObjectItemCaseSensitive(root, "emotion");
        if (cJSON_IsString(emo) && emo->valuestring && g_ctx.cbs.on_emotion_change) {
            g_ctx.cbs.on_emotion_change(xiaozhi_parse_emotion(emo->valuestring));
        }
    } else if (std::strcmp(type, "tts") == 0) {
        const cJSON* st = cJSON_GetObjectItemCaseSensitive(root, "state");
        const char* st_str = cJSON_IsString(st) ? st->valuestring : "";
        if (g_ctx.drop_reply.load()) {
            ESP_LOGI(TAG, "TTS %s ignored (cancelled by user)", st_str);
        } else if (std::strcmp(st_str, "start") == 0) {
            g_ctx.speaker_abort.store(false);
            g_ctx.mic_streaming.store(false);
            g_ctx.closing_turn.store(false);
            g_ctx.thinking_since_ms = 0;
            tx_ring_flush();
#if XIAOZHI_USE_OPUS
            if (g_ctx.opus_dec) opus_decoder_ctl(g_ctx.opus_dec, OPUS_RESET_STATE);
#endif
            ESP_LOGI(TAG, "TTS start");
            g_ctx.voiced.store(false);
            set_state_and_notify(XiaozhiState::Speaking, "Đang trả lời...");
        } else if (std::strcmp(st_str, "sentence_start") == 0) {
            const cJSON* txt = cJSON_GetObjectItemCaseSensitive(root, "text");
            const char* sub = (cJSON_IsString(txt) && txt->valuestring) ? txt->valuestring : "Đang trả lời...";
            ESP_LOGI(TAG, "TTS sentence: %s", sub);
            if (assist_is_code(sub)) {  // the AI reads a tool call aloud instead of making it
                g_ctx.speaker_abort.store(true);
                g_ctx.drop_reply.store(true);
                board_audio_flush_playback();
                if (g_ctx.worker_task) xTaskNotify(g_ctx.worker_task, BIT_CUT_ANSWER, eSetBits);
            } else {
                set_state_and_notify(XiaozhiState::Speaking, sub);
            }
        } else if (std::strcmp(st_str, "stop") == 0) {
            ESP_LOGI(TAG, "TTS stop");
            if (g_ctx.worker_task) {
                xTaskNotify(g_ctx.worker_task, BIT_TTS_DONE, eSetBits);
            }
        }
    } else if (std::strcmp(type, "stt") == 0) {
        const cJSON* txt = cJSON_GetObjectItemCaseSensitive(root, "text");
        // "% name" is the server announcing a tool call, not something the user said.
        if (cJSON_IsString(txt) && txt->valuestring && txt->valuestring[0] != '%' && !g_ctx.drop_reply.load()) {
            g_ctx.turn_got_text.store(true);
            g_ctx.open_mic_empty.store(0);
            const AssistKind kind = assist_understand(txt->valuestring);
            if (kind == AssistKind::Command) {
                ESP_LOGI(TAG, "STT, for the panel itself: %s", txt->valuestring);
                g_ctx.drop_reply.store(true);
                g_ctx.local_turn.store(true);
                g_ctx.mic_streaming.store(false);
                g_ctx.thinking_since_ms = 0;
                set_state_and_notify(XiaozhiState::Thinking, txt->valuestring);
                if (g_ctx.worker_task) xTaskNotify(g_ctx.worker_task, BIT_LOCAL_COMMAND, eSetBits);
            } else if (kind == AssistKind::None && g_ctx.auto_turn.load() && g_ctx.name_required.load() &&
                       !assist_called_by_name(txt->valuestring)) {
                ESP_LOGI(TAG, "STT, not talking to us: %s", txt->valuestring);
                g_ctx.drop_reply.store(true);
                g_ctx.local_turn.store(true);
                if (g_ctx.worker_task) xTaskNotify(g_ctx.worker_task, BIT_CANCEL_TURN, eSetBits);
            } else if (g_ctx.state.load() == XiaozhiState::Listening && g_ctx.mic_streaming.load()) {
                ESP_LOGI(TAG, "STT (interim while listening): %s", txt->valuestring);
                if (g_ctx.cbs.on_state_change) {
                    g_ctx.cbs.on_state_change(XiaozhiState::Listening, txt->valuestring);
                }
            } else {
                ESP_LOGI(TAG, "STT: %s", txt->valuestring);
                g_ctx.thinking_since_ms = now_ms();
                set_state_and_notify(XiaozhiState::Thinking, txt->valuestring);
            }
            if (kind == AssistKind::Light) {
                g_ctx.light_turn.store(true);
                assist_start_light();
            }
        }
    } else if (std::strcmp(type, "mcp") == 0) {
        const cJSON* payload = cJSON_GetObjectItemCaseSensitive(root, "payload");
        if (cJSON_IsObject(payload)) {
            const cJSON* m = cJSON_GetObjectItemCaseSensitive(payload, "method");
            const char* m_str = (cJSON_IsString(m) && m->valuestring) ? m->valuestring : "?";
            const bool done_here = g_ctx.local_turn.load() && std::strcmp(m_str, "tools/call") == 0;
            if (done_here) ESP_LOGI(TAG, "Tool call ignored: already done here, or not meant for us");
            char* req_str = done_here ? nullptr : cJSON_PrintUnformatted(payload);
            if (req_str) {
                char* resp_str = static_cast<char*>(heap_caps_malloc(MCP_RESP_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (!resp_str) resp_str = static_cast<char*>(malloc(MCP_RESP_CAP));
                if (resp_str) {
                    if (lab_mcp_handle_rpc(req_str, resp_str, MCP_RESP_CAP)) {
                        const size_t rlen = std::strlen(resp_str);
                        cJSON* resp_payload = cJSON_Parse(resp_str);
                        if (resp_payload) {
                            cJSON* env = cJSON_CreateObject();
                            if (g_ctx.session_id[0]) cJSON_AddStringToObject(env, "session_id", g_ctx.session_id);
                            cJSON_AddStringToObject(env, "type", "mcp");
                            cJSON_AddItemToObject(env, "payload", resp_payload);
                            int sent = send_ws_json(env);
                            cJSON_Delete(env);
                            ESP_LOGI(TAG, "MCP %s -> resp=%uB, ws_sent=%d",
                                     m_str, static_cast<unsigned>(rlen), sent);
                        } else {
                            ESP_LOGE(TAG, "MCP %s -> JSON parse failed (resp=%uB)",
                                     m_str, static_cast<unsigned>(rlen));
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

void ws_event_handler(void* args, esp_event_base_t /*base*/, int32_t event_id, void* event_data) {
    const uint32_t evt_gen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(args));
    if (evt_gen == 0 || evt_gen != g_ctx.ws_gen.load()) {
        return;
    }
    auto* data = static_cast<esp_websocket_event_data_t*>(event_data);
    switch (event_id) {
        case WEBSOCKET_EVENT_CONNECTED: {
            if (g_ctx.ws == nullptr) {
                break;
            }
            clear_activation_info();
            g_ctx.ws_connecting.store(false);
            g_ctx.ws_connected.store(true);
            g_ctx.turn_had_connected.store(true);
            g_ctx.hello_acked.store(false);
            g_ctx.ws_connect_started_ms = now_ms();
            g_ctx.ws_tls_dur_ms = (g_ctx.ws_open_req_ms > 0) ? (g_ctx.ws_connect_started_ms - g_ctx.ws_open_req_ms) : 0;
            wifi_ap_record_t ap = {};
            wifi_mode_t wmode = WIFI_MODE_NULL;
            int8_t tx_pwr = 0;
            esp_wifi_get_mode(&wmode);
            esp_wifi_get_max_tx_power(&tx_pwr);
            int rssi = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? static_cast<int>(ap.rssi) : 0;
            ESP_LOGI(TAG, "WS connected in %lldms (rssi=%d ch=%u mode=%d pwr=%.1fdBm free_int=%u largest_int=%u)",
                     static_cast<long long>(g_ctx.ws_tls_dur_ms),
                     rssi, static_cast<unsigned>(ap.primary), static_cast<int>(wmode), tx_pwr * 0.25f,
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
            if (g_ctx.worker_task) {
                xTaskNotify(g_ctx.worker_task, BIT_SEND_HELLO, eSetBits);
            }
            break;
        }
        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED: {
            ESP_LOGI(TAG, "WS %s (close_code=%d, free_int=%u)",
                     (event_id == WEBSOCKET_EVENT_CLOSED) ? "closed" : "disconnected",
                     data ? data->close_status_code : 0,
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
            bool active_listen = g_ctx.mic_streaming.load() ||
                                 g_ctx.pre_roll_active.load() ||
                                 g_ctx.state.load() == XiaozhiState::Listening;
            g_ctx.ws_connecting.store(false);
            g_ctx.ws_connected.store(false);
            g_ctx.hello_acked.store(false);
            g_ctx.mic_streaming.store(false);
            g_ctx.tail_draining.store(false);
            if (g_ctx.state.load() != XiaozhiState::Idle) board_audio_flush_playback();  // idle: that is music
            if (active_listen && !g_ctx.mic_paused.load() && is_sta_online() &&
                g_ctx.turn_had_connected.load() && !g_ctx.turn_recovery_used.load()) {
                if (!g_ctx.turn_recovering.exchange(true) && g_ctx.worker_task) {
                    xTaskNotify(g_ctx.worker_task, BIT_WS_RECOVER_TURN, eSetBits);
                }
            } else if (!g_ctx.turn_recovering.load()) {
                tx_ring_flush();
                if (g_ctx.worker_task) {
                    xTaskNotify(g_ctx.worker_task, BIT_WS_CLEANUP, eSetBits);
                }
            }
            break;
        }
        case WEBSOCKET_EVENT_ERROR: {
            if (data) {
                wifi_ap_record_t ap = {};
                int rssi = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? static_cast<int>(ap.rssi) : 0;
                if (data->error_handle.esp_ws_handshake_status_code > 0) {
                    g_ctx.last_ws_http_status.store(data->error_handle.esp_ws_handshake_status_code);
                }
                if (data->error_handle.error_type == WEBSOCKET_ERROR_TYPE_TCP_TRANSPORT) {
                    ESP_LOGE(TAG, "WS tcp error: tls=0x%x stack=0x%x http=%d sock_errno=%d rssi=%d free_int=%u",
                             static_cast<unsigned>(data->error_handle.esp_tls_last_esp_err),
                             static_cast<unsigned>(data->error_handle.esp_tls_stack_err),
                             data->error_handle.esp_ws_handshake_status_code,
                             data->error_handle.esp_transport_sock_errno,
                             rssi,
                             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
                } else {
                    ESP_LOGW(TAG, "WS error: type=%d http=%d rssi=%d free_int=%u",
                             static_cast<int>(data->error_handle.error_type),
                             data->error_handle.esp_ws_handshake_status_code,
                             rssi,
                             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
                }
            }
            bool active_listen = g_ctx.mic_streaming.load() ||
                                 g_ctx.pre_roll_active.load() ||
                                 g_ctx.state.load() == XiaozhiState::Listening;
            g_ctx.ws_connecting.store(false);
            g_ctx.ws_connected.store(false);
            g_ctx.hello_acked.store(false);
            g_ctx.mic_streaming.store(false);
            g_ctx.tail_draining.store(false);
            if (active_listen && !g_ctx.mic_paused.load() && is_sta_online() &&
                g_ctx.turn_had_connected.load() && !g_ctx.turn_recovery_used.load()) {
                if (!g_ctx.turn_recovering.exchange(true) && g_ctx.worker_task) {
                    xTaskNotify(g_ctx.worker_task, BIT_WS_RECOVER_TURN, eSetBits);
                }
            } else if (!g_ctx.turn_recovering.load()) {
                tx_ring_flush();
                if (g_ctx.worker_task) {
                    xTaskNotify(g_ctx.worker_task, BIT_WS_CLEANUP, eSetBits);
                }
            }
            break;
        }
        case WEBSOCKET_EVENT_DATA:
            if (!data) break;
            if (data->op_code <= 0x02) g_ctx.last_rx_ms.store(now_ms());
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
                    if (pkt_ptr && pkt_len > 0 && g_ctx.opus_dec && g_ctx.opus_rx_pcm && !g_ctx.speaker_abort.load()) {
                        int decoded = opus_decode(g_ctx.opus_dec, pkt_ptr, static_cast<opus_int32>(pkt_len),
                                                  g_ctx.opus_rx_pcm, MAX_OPUS_DECODE_SAMPLES, 0);
                        if (decoded > 0 && !g_ctx.speaker_abort.load()) {
                            // 250ms timeout (>60ms frame) applies clean TCP backpressure instead of chopping music
                            board_audio_write_pcm(g_ctx.opus_rx_pcm, static_cast<size_t>(decoded), 250);
                            g_ctx.voiced.store(true);
                        }
                    }
#endif
                } else if (data->data_len >= 2 && !g_ctx.speaker_abort.load()) {
                    board_audio_write_pcm(reinterpret_cast<const int16_t*>(data->data_ptr),
                                          static_cast<size_t>(data->data_len) / sizeof(int16_t), 250);
                    g_ctx.voiced.store(true);
                }
            }
            break;
        default:
            break;
    }
}

void on_afe_wake_word(const char* /*word*/) {
    if (g_ctx.mic_paused.load() || g_ctx.focus_mode.load() || now_ms() < g_ctx.guard_until_ms.load()) return;
    if (g_ctx.worker_task) {
        xTaskNotify(g_ctx.worker_task, BIT_WAKE_WORD, eSetBits);
    }
}

void on_afe_vad_change(bool speaking) {
    int64_t t = now_ms();
    XiaozhiState st = g_ctx.state.load();
    if (speaking && (st == XiaozhiState::Speaking || t < g_ctx.guard_until_ms.load())) {
        return;
    }
    g_ctx.vad_speaking.store(speaking);
    if (!speaking && g_ctx.open_mic.load() && g_ctx.open_mic_peak > 0) {
        ESP_LOGI(TAG, "Hands-free: speech ignored (peak=%d, need %d, score %u/%u)",
                 static_cast<int>(g_ctx.open_mic_peak), static_cast<int>(g_ctx.open_mic_thr.load()),
                 static_cast<unsigned>(g_ctx.open_mic_best), static_cast<unsigned>(OPEN_MIC_SCORE_START));
    }
    if (!speaking) {
        g_ctx.open_mic_peak = 0;
        g_ctx.open_mic_best = 0;
    }
    if (g_ctx.mic_paused.load()) return;

    bool preroll = g_ctx.pre_roll_active.load() || g_ctx.turn_recovering.load();
    if (st == XiaozhiState::Listening || preroll || (g_ctx.follow_up_until_ms > 0 && t < g_ctx.follow_up_until_ms)) {
        ESP_LOGI(TAG, "Local VAD: %s (state=%d, preroll=%d)",
                 speaking ? "SPEECH" : "SILENCE", static_cast<int>(st), preroll ? 1 : 0);
    }
    if (speaking) {
        if (st == XiaozhiState::Listening || preroll) {
            g_ctx.heard_speech_in_turn.store(true);
            g_ctx.silence_since_ms.store(0);
        } else if (t >= g_ctx.guard_until_ms.load() && g_ctx.follow_up_until_ms > 0 &&
                   t < g_ctx.follow_up_until_ms &&
                   (st == XiaozhiState::Idle || st == XiaozhiState::FollowUp) &&
                   g_ctx.energy_streak_frames.load() >= ENERGY_STREAK_MIN_FRAMES) {
            if (g_ctx.worker_task) {
                xTaskNotify(g_ctx.worker_task, BIT_VAD_SPEECH, eSetBits);
            }
        }
    } else {
        if (st == XiaozhiState::Listening || preroll) {
            if (g_ctx.wake_origin_turn.load()) {
                g_ctx.saw_post_wake_silence.store(true);
            }
            if (g_ctx.heard_speech_in_turn.load() && g_ctx.silence_since_ms.load() == 0) {
                g_ctx.silence_since_ms.store(t);
            }
        }
    }
}

void on_afe_audio_pcm(const int16_t* pcm, size_t samples) {
    if (g_ctx.mic_paused.load() || !pcm || samples == 0) {
        return;
    }

    const int64_t t = now_ms();
    const XiaozhiState st = g_ctx.state.load();
    const bool in_tts_guard = (st == XiaozhiState::Speaking) || (t < g_ctx.guard_until_ms.load());
    if (in_tts_guard) {
        g_ctx.energy_streak_frames.store(0);
        g_ctx.open_mic_score.store(0);
    } else {
        int16_t peak = 0;
        for (size_t i = 0; i < samples; ++i) {
            int32_t v = pcm[i];
            if (v < 0) v = -v;
            if (v > peak) peak = static_cast<int16_t>(v);
        }
        if (g_ctx.open_mic.load()) {
            const uint8_t s = g_ctx.open_mic_score.load();
            if (g_ctx.vad_speaking.load()) g_ctx.open_mic_peak = std::max(g_ctx.open_mic_peak, peak);
            g_ctx.open_mic_best = std::max(g_ctx.open_mic_best, s);
            const bool near_speech = g_ctx.vad_speaking.load() && peak >= g_ctx.open_mic_thr.load();
            const bool loud = peak >= g_ctx.open_mic_thr.load() * 5 / 2;
            g_ctx.open_mic_score.store(near_speech ? std::min<uint8_t>(s + (loud ? 4 : 2), OPEN_MIC_SCORE_MAX)
                                                   : static_cast<uint8_t>(s > 0 ? s - 1 : 0));
        }
        const int16_t thr = g_ctx.turn_speech_peak_thr.load();
        if (peak >= thr) {
            uint8_t s = g_ctx.energy_streak_frames.load();
            if (s < 100) s = static_cast<uint8_t>(s + 1);
            g_ctx.energy_streak_frames.store(s);
            if (s >= ENERGY_STREAK_MIN_FRAMES) {
                g_ctx.last_mic_energy_ms.store(t);
                if (st == XiaozhiState::Listening) {
                    g_ctx.silence_since_ms.store(0);
                    g_ctx.closing_turn.store(false);
                }
            }
        } else {
            g_ctx.energy_streak_frames.store(0);
        }
    }

    const bool active_tx = g_ctx.mic_streaming.load() && g_ctx.ws_connected.load();
    const bool backup_rec = g_ctx.pre_roll_active.load() || g_ctx.turn_recovering.load();
    if (active_tx || backup_rec) {
        tx_ring_push(pcm, samples, active_tx);
    } else if (g_ctx.follow_up_preroll.load()) {
        // Rolling PSRAM buffer so the first syllables are not lost
        tx_ring_push(pcm, samples, false,
                     g_ctx.open_mic.load() ? OPEN_MIC_PREROLL_SAMPLES : FOLLOW_UP_PREROLL_SAMPLES);
    }
}

// Dedicated 32KB-stack PSRAM task for Opus encoding + WS binary TX (keeps AFE task lightweight)
// Slow automatic gain: follows the loudest speech, never clips, and does not pump up the pauses.
void level_mic_frame(int16_t* pcm, size_t n, float& envelope, float& gain) {
    int32_t peak = 0;
    for (size_t i = 0; i < n; ++i) peak = std::max<int32_t>(peak, std::abs(static_cast<int32_t>(pcm[i])));
    envelope = std::max(static_cast<float>(peak), envelope * 0.985f);
    const float want = std::clamp(MIC_TARGET_PEAK / std::max(envelope, 1.0f), 1.0f, MIC_MAX_GAIN);
    const float step = (want - gain) / static_cast<float>(n);
    for (size_t i = 0; i < n; ++i) {
        gain += step;
        pcm[i] = static_cast<int16_t>(std::clamp(pcm[i] * gain, -32000.0f, 32000.0f));
    }
    gain = want;
}

void xiaozhi_opus_tx_task(void* /*arg*/) {
    float mic_envelope = 0.0f;
    float mic_gain = 1.0f;
    ESP_LOGI(TAG, "Xiaozhi Opus TX task started (32KB PSRAM stack, Core 0)");
    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(30));

        if ((!g_ctx.mic_streaming.load() && !g_ctx.tail_draining.load()) ||
            g_ctx.mic_paused.load() || !g_ctx.ws_connected.load()) {
            continue;
        }

#if XIAOZHI_USE_OPUS
        if (g_ctx.opus_enc_reset_req.exchange(false) && g_ctx.opus_enc) {
            opus_encoder_ctl(g_ctx.opus_enc, OPUS_RESET_STATE);
            mic_envelope = MIC_TARGET_PEAK / 4.0f;  // typical speech: x4 until this turn's level is known
            mic_gain = 4.0f;
        }
#else
        g_ctx.opus_enc_reset_req.store(false);
#endif

        while ((g_ctx.mic_streaming.load() || g_ctx.tail_draining.load()) &&
               !g_ctx.mic_paused.load() && g_ctx.ws_connected.load() &&
               g_ctx.pcm_acc && tx_ring_peek_frame(g_ctx.pcm_acc)) {
            int16_t peak = 0;
            if (g_ctx.tx_frames_sent == 0 || (g_ctx.tx_frames_sent % 25U) == 0U) {
                for (size_t i = 0; i < PCM_FRAME_SAMPLES; ++i) {
                    int32_t v = g_ctx.pcm_acc[i];
                    if (v < 0) v = -v;
                    if (v > peak) peak = static_cast<int16_t>(v);
                }
            }
#if XIAOZHI_USE_OPUS
            if (g_ctx.use_opus.load() && g_ctx.opus_enc && g_ctx.opus_tx_buf) {
                const int64_t enc_t0 = esp_timer_get_time();
                level_mic_frame(g_ctx.pcm_acc, PCM_FRAME_SAMPLES, mic_envelope, mic_gain);
                int enc_len = opus_encode(g_ctx.opus_enc, g_ctx.pcm_acc, PCM_FRAME_SAMPLES,
                                          g_ctx.opus_tx_buf, OPUS_TX_PACKET_MAX);
                const int64_t enc_t1 = esp_timer_get_time();
                g_ctx.tx_encode_us += static_cast<uint32_t>(enc_t1 - enc_t0);
                if (enc_len > 0 && g_ctx.tx_mtx &&
                    xSemaphoreTake(g_ctx.tx_mtx, pdMS_TO_TICKS(300)) == pdTRUE) {
                    const uint32_t tx_gen = g_ctx.ws_gen.load();
                    int sent = -1;
                    bool still_conn = false;
                    int64_t t0 = now_ms();
                    if (g_ctx.ws && esp_websocket_client_is_connected(g_ctx.ws)) {
                        sent = esp_websocket_client_send_bin(
                            g_ctx.ws, reinterpret_cast<const char*>(g_ctx.opus_tx_buf),
                            enc_len, pdMS_TO_TICKS(WS_SEND_BIN_TIMEOUT_MS));
                        still_conn = (g_ctx.ws && esp_websocket_client_is_connected(g_ctx.ws));
                    }
                    int64_t dt_ms = now_ms() - t0;
                    xSemaphoreGive(g_ctx.tx_mtx);
                    g_ctx.tx_send_us += static_cast<uint32_t>(esp_timer_get_time() - enc_t1);
                    if (sent > 0) {
                        g_ctx.consecutive_tx_fails = 0;
                        tx_ring_consume_frame();
                        if (dt_ms >= 250) {
                            ESP_LOGW(TAG, "Opus TX #%u slow: %lld ms (%d B, backlog=%u)",
                                     static_cast<unsigned>(g_ctx.tx_frames_sent),
                                     static_cast<long long>(dt_ms), enc_len,
                                     static_cast<unsigned>(tx_ring_size()));
                        }
                        if (g_ctx.tx_frames_sent == 0 || (g_ctx.tx_frames_sent % 25U) == 0U) {
                            ESP_LOGI(TAG, "Opus TX #%u: %d B, mic_peak=%d, gain x%.1f",
                                     static_cast<unsigned>(g_ctx.tx_frames_sent), enc_len, static_cast<int>(peak), mic_gain);
                        }
                        ++g_ctx.tx_frames_sent;
                        if (g_ctx.pre_roll_draining.load()) {
                            vTaskDelay(pdMS_TO_TICKS(PRE_ROLL_DRAIN_PACE_MS));
                        }
                    } else {
                        if (tx_gen != g_ctx.ws_gen.load()) {
                            break;
                        }
                        ++g_ctx.consecutive_tx_fails;
                        if (g_ctx.consecutive_tx_fails < 2 && still_conn) {
                            ESP_LOGW(TAG, "Opus TX transient stall (sent=%d, dt=%lldms) -> dropping 1 frame without reconnect",
                                     sent, static_cast<long long>(dt_ms));
                            tx_ring_consume_frame();
                            continue;
                        }
                        ESP_LOGW(TAG, "Opus TX stalled/failed (sent=%d, fails=%u, dt=%lldms, backup=%u); triggering recovery",
                                 sent, static_cast<unsigned>(g_ctx.consecutive_tx_fails),
                                 static_cast<long long>(dt_ms),
                                 static_cast<unsigned>(tx_ring_size()));
                        g_ctx.mic_streaming.store(false);
                        g_ctx.closing_turn.store(false);
                        g_ctx.pre_roll_draining.store(false);
                        g_ctx.tail_draining.store(false);
                        if (!g_ctx.turn_recovery_used.load() && !g_ctx.turn_recovering.exchange(true) &&
                            g_ctx.worker_task) {
                            xTaskNotify(g_ctx.worker_task, BIT_WS_RECOVER_TURN, eSetBits);
                        }
                        break;
                    }
                }
            } else
#endif
            {
                if (g_ctx.tx_mtx && xSemaphoreTake(g_ctx.tx_mtx, pdMS_TO_TICKS(300)) == pdTRUE) {
                    const uint32_t tx_gen = g_ctx.ws_gen.load();
                    int sent = -1;
                    bool still_conn = false;
                    if (g_ctx.ws && esp_websocket_client_is_connected(g_ctx.ws)) {
                        sent = esp_websocket_client_send_bin(
                            g_ctx.ws, reinterpret_cast<const char*>(g_ctx.pcm_acc),
                            static_cast<int>(PCM_FRAME_SAMPLES * sizeof(int16_t)),
                            pdMS_TO_TICKS(WS_SEND_BIN_TIMEOUT_MS));
                        still_conn = (g_ctx.ws && esp_websocket_client_is_connected(g_ctx.ws));
                    }
                    xSemaphoreGive(g_ctx.tx_mtx);
                    if (sent > 0) {
                        g_ctx.consecutive_tx_fails = 0;
                        tx_ring_consume_frame();
                        ++g_ctx.tx_frames_sent;
                        if (g_ctx.pre_roll_draining.load()) {
                            vTaskDelay(pdMS_TO_TICKS(PRE_ROLL_DRAIN_PACE_MS));
                        }
                    } else {
                        if (tx_gen != g_ctx.ws_gen.load()) {
                            break;
                        }
                        ++g_ctx.consecutive_tx_fails;
                        if (g_ctx.consecutive_tx_fails < 2 && still_conn) {
                            ESP_LOGW(TAG, "PCM TX transient stall (sent=%d) -> dropping 1 frame without reconnect", sent);
                            tx_ring_consume_frame();
                            continue;
                        }
                        ESP_LOGW(TAG, "PCM TX stalled/failed (sent=%d, fails=%u, backup=%u); triggering recovery",
                                 sent, static_cast<unsigned>(g_ctx.consecutive_tx_fails),
                                 static_cast<unsigned>(tx_ring_size()));
                        g_ctx.mic_streaming.store(false);
                        g_ctx.closing_turn.store(false);
                        g_ctx.pre_roll_draining.store(false);
                        g_ctx.tail_draining.store(false);
                        if (!g_ctx.turn_recovery_used.load() && !g_ctx.turn_recovering.exchange(true) &&
                            g_ctx.worker_task) {
                            xTaskNotify(g_ctx.worker_task, BIT_WS_RECOVER_TURN, eSetBits);
                        }
                        break;
                    }
                }
            }
        }
    }
}

void close_audio_channel(bool update_idle_ui, bool preserve_ring) {
    // Invalidate ws_gen first so any events emitted during destroy() are ignored
    g_ctx.ws_gen.fetch_add(1);
    g_ctx.ws_connecting.store(false);
    g_ctx.ws_connected.store(false);
    g_ctx.ws_prewarming.store(false);
    g_ctx.closing_turn.store(false);
    g_ctx.hello_acked.store(false);
    g_ctx.mic_streaming.store(false);
    g_ctx.pre_roll_draining.store(false);
    g_ctx.prev_preroll_draining = false;
    g_ctx.consecutive_tx_fails = 0;
    g_ctx.tail_draining.store(false);
    g_ctx.follow_up_preroll.store(false);
    g_ctx.ws_connect_started_ms = 0;
    g_ctx.follow_up_until_ms = 0;
    g_ctx.follow_up_until_atomic.store(0, std::memory_order_relaxed);
    g_ctx.follow_up_total_ms.store(0, std::memory_order_relaxed);
    g_ctx.link_up_since_ms.store(0);
    g_ctx.thinking_since_ms = 0;
    g_ctx.session_id[0] = '\0';
    if (!preserve_ring) {
        g_ctx.pre_roll_active.store(false);
        g_ctx.turn_recovering.store(false);
        g_ctx.heard_speech_in_turn.store(false);
        g_ctx.wake_origin_turn.store(false);
        g_ctx.saw_post_wake_silence.store(false);
        g_ctx.listen_started_ms.store(0);
        g_ctx.silence_since_ms.store(0);
        g_ctx.turn_recovery_used.store(false);
        g_ctx.turn_had_connected.store(false);
        tx_ring_flush();
    }

    esp_websocket_client_handle_t old_ws = nullptr;
    if (g_ctx.tx_mtx && xSemaphoreTake(g_ctx.tx_mtx, pdMS_TO_TICKS(500)) == pdTRUE) {
        old_ws = g_ctx.ws;
        g_ctx.ws = nullptr;
        xSemaphoreGive(g_ctx.tx_mtx);
    } else {
        old_ws = g_ctx.ws;
        g_ctx.ws = nullptr;
    }
    if (old_ws) {
        esp_websocket_client_destroy(old_ws);
        ESP_LOGI(TAG, "Audio channel closed (preserve_ring=%d, free_int=%u)",
                 preserve_ring ? 1 : 0,
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
    }
    g_ctx.ws_connecting.store(false);
    g_ctx.ws_connected.store(false);
    g_ctx.hello_acked.store(false);
    g_ctx.mic_streaming.store(false);
    if (update_idle_ui) {
        char idle_sub[112] = {};
        format_idle_subtitle(idle_sub, sizeof(idle_sub));
        set_state_and_notify(XiaozhiState::Idle, idle_sub);
    }
}

bool fetch_ota_config(void) {
    if (g_ctx.ota_url[0] == '\0') {
        std::snprintf(g_ctx.cached_ws_url, sizeof(g_ctx.cached_ws_url), "%s",
                      g_ctx.ws_url[0] ? g_ctx.ws_url : DEFAULT_WS_URL);
        g_ctx.cached_ws_token[0] = '\0';
        g_ctx.cached_ota_ms = now_ms();
        g_ctx.ota_ready.store(true);
        g_ctx.activation_pending.store(false);
        g_ctx.ota_retry_scheduled = false;
        g_ctx.ota_fail_count = 0;
        clear_activation_info();
        if (g_ctx.state.load() == XiaozhiState::Idle) {
            char idle_sub[112] = {};
            format_idle_subtitle(idle_sub, sizeof(idle_sub));
            set_state_and_notify(XiaozhiState::Idle, idle_sub);
        }
        return true;
    }

    XiaozhiOtaInfo ota = {};
    esp_err_t ota_err = ota_fetch_metadata(g_ctx.ota_url, g_ctx.device_mac, g_ctx.client_id, &ota);
    if (ota_err == ESP_OK) {
        g_ctx.ota_fail_count = 0;
        if (ota.has_activation && ota.activation_code[0]) {
            g_ctx.ota_ready.store(false);
            g_ctx.activation_pending.store(true);
            set_activation_info(ota.activation_code, ota.activation_message);
            char msg[160];
            std::snprintf(msg, sizeof(msg), "Mã AI: %s | MAC: %s",
                          ota.activation_code, g_ctx.device_mac);
            ESP_LOGW(TAG, ">>> XIAOZHI ACTIVATION CODE: %s (MAC: %s, Client-Id: %s) %s <<<",
                     ota.activation_code, g_ctx.device_mac, g_ctx.client_id, ota.activation_message);
            set_state_and_notify(XiaozhiState::Idle, msg);
            g_ctx.next_ota_retry_ms = now_ms() + 10000;
            g_ctx.ota_retry_scheduled = true;
            return false;
        }

        clear_activation_info();
        g_ctx.activation_pending.store(false);
        if (ota.has_websocket && ota.ws_url[0]) {
            std::snprintf(g_ctx.cached_ws_url, sizeof(g_ctx.cached_ws_url), "%s", ota.ws_url);
            std::snprintf(g_ctx.cached_ws_token, sizeof(g_ctx.cached_ws_token), "%s", ota.ws_token);
        } else {
            std::snprintf(g_ctx.cached_ws_url, sizeof(g_ctx.cached_ws_url), "%s",
                          g_ctx.ws_url[0] ? g_ctx.ws_url : DEFAULT_WS_URL);
            g_ctx.cached_ws_token[0] = '\0';
        }
        g_ctx.cached_ota_ms = now_ms();
        g_ctx.ota_ready.store(true);
        g_ctx.ota_retry_scheduled = false;
        ESP_LOGI(TAG, "Xiaozhi standby ready (ws=%s, token_len=%u, free_int=%u)",
                 g_ctx.cached_ws_url,
                 static_cast<unsigned>(std::strlen(g_ctx.cached_ws_token)),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
        if (g_ctx.state.load() == XiaozhiState::Idle && !g_ctx.pending_listen_after_hello) {
            char idle_sub[112] = {};
            format_idle_subtitle(idle_sub, sizeof(idle_sub));
            set_state_and_notify(XiaozhiState::Idle, idle_sub);
        }
        return true;
    }

    static constexpr int64_t kBackoffMs[] = {5000, 15000, 30000, 60000};
    const int64_t delay_ms = kBackoffMs[std::min<size_t>(g_ctx.ota_fail_count, 3)];
    if (g_ctx.ota_fail_count < 250) ++g_ctx.ota_fail_count;
    ESP_LOGW(TAG, "OTA fetch failed (%s, attempt %u); retry in %llds",
             esp_err_to_name(ota_err), static_cast<unsigned>(g_ctx.ota_fail_count),
             static_cast<long long>(delay_ms / 1000));
    g_ctx.next_ota_retry_ms = now_ms() + delay_ms;
    g_ctx.ota_retry_scheduled = true;
    return false;
}

bool open_audio_channel(bool allow_ota_refresh, bool silent_prewarm) {
    if (g_ctx.ws_connected.load() && g_ctx.hello_acked.load()) {
        return true;
    }
    if (g_ctx.ws_connecting.load()) {
        return true;
    }
    if (!is_sta_online()) {
        if (!silent_prewarm) {
            set_state_and_notify(XiaozhiState::Error, "Chưa kết nối Wi-Fi • Kiểm tra mạng");
        }
        return false;
    }

    if (g_ctx.ws) {
        bool keep_preroll = g_ctx.pre_roll_active.load() || g_ctx.turn_recovering.load();
        close_audio_channel(false, keep_preroll);
        if (keep_preroll) {
            g_ctx.pre_roll_active.store(true);
        }
    }

    g_ctx.ws_ota_dur_ms = 0;
    g_ctx.ws_tls_dur_ms = 0;
    bool cache_stale = (g_ctx.cached_ws_url[0] == '\0') ||
                       (g_ctx.ota_url[0] != '\0' && (now_ms() - g_ctx.cached_ota_ms) > OTA_CACHE_TTL_MS);
    if (cache_stale || g_ctx.activation_pending.load()) {
        int64_t t_ota0 = now_ms();
        bool ota_ok = allow_ota_refresh && fetch_ota_config();
        g_ctx.ws_ota_dur_ms = now_ms() - t_ota0;
        if (!ota_ok) {
            if (!silent_prewarm && !g_ctx.activation_pending.load()) {
                set_state_and_notify(XiaozhiState::Error, "Không lấy được cấu hình AI");
            }
            return false;
        }
    }

    if (g_ctx.cbs.on_prepare_network) {
        g_ctx.cbs.on_prepare_network();
    }

    const char* target_ws = g_ctx.cached_ws_url[0] ? g_ctx.cached_ws_url
                                                   : (g_ctx.ws_url[0] ? g_ctx.ws_url : DEFAULT_WS_URL);
    if (g_ctx.cached_ws_token[0]) {
        std::snprintf(g_ctx.ws_headers, sizeof(g_ctx.ws_headers),
                      "Protocol-Version: 1\r\nDevice-Id: %s\r\nClient-Id: %s\r\nAuthorization: Bearer %s\r\n",
                      g_ctx.device_mac, g_ctx.client_id, g_ctx.cached_ws_token);
    } else {
        std::snprintf(g_ctx.ws_headers, sizeof(g_ctx.ws_headers),
                      "Protocol-Version: 1\r\nDevice-Id: %s\r\nClient-Id: %s\r\n",
                      g_ctx.device_mac, g_ctx.client_id);
    }

    esp_websocket_client_config_t cfg = {};
    cfg.uri = target_ws;
    cfg.headers = g_ctx.ws_headers;
    cfg.buffer_size = 8192;
    cfg.task_stack = 16384;
    cfg.task_core_id_set = true;
    cfg.task_core_id = 0;
    cfg.task_prio = 5;
    cfg.disable_auto_reconnect = true;
    cfg.network_timeout_ms = WS_NETWORK_TIMEOUT_MS;
    cfg.keep_alive_enable = true;
    cfg.keep_alive_idle = 15;
    cfg.keep_alive_interval = 5;
    cfg.keep_alive_count = 3;
    cfg.ping_interval_sec = 45;
    cfg.pingpong_timeout_sec = 90;
    if (std::strncmp(target_ws, "wss://", 6) == 0) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }

    esp_websocket_client_handle_t new_ws = esp_websocket_client_init(&cfg);
    if (!new_ws) {
        if (!silent_prewarm) {
            set_state_and_notify(XiaozhiState::Idle, "Không tạo được WS client");
        }
        return false;
    }
    if (g_ctx.tx_mtx && xSemaphoreTake(g_ctx.tx_mtx, pdMS_TO_TICKS(500)) == pdTRUE) {
        g_ctx.ws = new_ws;
        xSemaphoreGive(g_ctx.tx_mtx);
    } else {
        g_ctx.ws = new_ws;
    }
    const uint32_t new_gen = g_ctx.ws_gen.fetch_add(1) + 1U;
    esp_websocket_register_events(new_ws, WEBSOCKET_EVENT_ANY, ws_event_handler,
                                  reinterpret_cast<void*>(static_cast<uintptr_t>(new_gen)));
    g_ctx.last_ws_http_status.store(0);
    g_ctx.ws_prewarming.store(silent_prewarm);
    g_ctx.ws_connecting.store(true);
    g_ctx.ws_open_req_ms = now_ms();
    g_ctx.ws_connect_started_ms = g_ctx.ws_open_req_ms;
    wifi_ap_record_t open_ap = {};
    wifi_mode_t open_mode = WIFI_MODE_NULL;
    int8_t open_pwr = 0;
    esp_wifi_get_mode(&open_mode);
    esp_wifi_get_max_tx_power(&open_pwr);
    int open_rssi = (esp_wifi_sta_get_ap_info(&open_ap) == ESP_OK) ? static_cast<int>(open_ap.rssi) : 0;
    ESP_LOGI(TAG, "Opening audio channel (%s): %s (token_len=%u, rssi=%d, ch=%u, mode=%d, pwr=%.1fdBm, free_int=%u, largest_int=%u)",
             silent_prewarm ? "prewarm" : "turn",
             target_ws,
             static_cast<unsigned>(std::strlen(g_ctx.cached_ws_token)),
             open_rssi, static_cast<unsigned>(open_ap.primary), static_cast<int>(open_mode), open_pwr * 0.25f,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
    esp_err_t serr = esp_websocket_client_start(new_ws);
    if (serr != ESP_OK) {
        g_ctx.ws_connecting.store(false);
        g_ctx.ws_prewarming.store(false);
        g_ctx.ws_connect_started_ms = 0;
        ESP_LOGE(TAG, "esp_websocket_client_start failed: %s", esp_err_to_name(serr));
        close_audio_channel(false);
        if (!silent_prewarm) {
            set_state_and_notify(XiaozhiState::Idle, "Lỗi khởi động WS task");
        }
        return false;
    }
    return true;
}

// Hands-free: records a rolling 1.2 s while idle and starts a turn when somebody talks to the panel.
void poll_open_mic(void) {
    const bool live = hands_free_live();
    const bool idle = g_ctx.state.load() == XiaozhiState::Idle && g_ctx.follow_up_until_ms == 0;
    if (live != g_ctx.hands_free_shown && idle) {
        g_ctx.hands_free_shown = live;
        char idle_sub[112] = {};
        format_idle_subtitle(idle_sub, sizeof(idle_sub));
        set_state_and_notify(XiaozhiState::Idle, idle_sub);
    }
    const int64_t t = now_ms();
    if (board_audio_is_playing() || assist_is_ringing()) {  // chime, music, alarm or door alert: not somebody talking
        g_ctx.open_mic_rest_until_ms = std::max(g_ctx.open_mic_rest_until_ms, t + 600);
    }
    if (!live || !idle || g_ctx.pending_listen_after_hello || t < g_ctx.guard_until_ms.load() ||
        t < g_ctx.open_mic_rest_until_ms) {
        if (g_ctx.open_mic.exchange(false)) {
            g_ctx.follow_up_preroll.store(false);
            tx_ring_flush();
        }
        return;
    }
    if (!g_ctx.open_mic.load()) {
        tx_ring_flush();
        g_ctx.open_mic_score.store(0);
        g_ctx.open_mic.store(true);
        g_ctx.follow_up_preroll.store(true);
    }
    AmbientAudioSnapshot snap{};
    ambient_audio_get_snapshot(&snap);
    const int16_t thr = static_cast<int16_t>(
        std::clamp<int32_t>(static_cast<int32_t>(snap.noise_floor) * 4, OPEN_MIC_MIN_PEAK, 6000));
    g_ctx.open_mic_thr.store(thr);
    if (g_ctx.open_mic_score.load() < OPEN_MIC_SCORE_START) return;
    ESP_LOGI(TAG, "Hands-free: speech near the panel (nf=%u, thr=%d) -> listening",
             static_cast<unsigned>(snap.noise_floor), static_cast<int>(thr));
    freeze_turn_noise_threshold();
    start_listening_turn(false);
}

void play_result(bool ok) {
    board_audio_play_tone(660, 120);
    board_audio_play_tone(ok ? 990 : 440, 160);
}

// The answer is over: wait for a next sentence, or go back to rest. A result that was carried out here is shown.
void end_answer(const AssistResult* shown, bool end) {
    const int64_t t = now_ms();
    const int64_t guard = TTS_GUARD_MS + (shown ? RESULT_TONES_MS : 0);
    g_ctx.vad_speaking.store(false);
    g_ctx.last_mic_energy_ms.store(0);
    g_ctx.energy_streak_frames.store(0);
    g_ctx.guard_until_ms.store(t + guard);
    if (!end && g_ctx.follow_up_sec > 0 && g_ctx.ws_connected.load()) {
        int64_t window_ms = static_cast<int64_t>(g_ctx.follow_up_sec) * 1000LL;
        if (assist_music_active()) window_ms = std::min(window_ms, FOLLOW_UP_MUSIC_MS);
        tx_ring_flush();
        g_ctx.follow_up_preroll.store(true);
        g_ctx.follow_up_until_ms = t + guard + window_ms;
        g_ctx.follow_up_until_atomic.store(g_ctx.follow_up_until_ms, std::memory_order_relaxed);
        g_ctx.follow_up_total_ms.store(static_cast<uint32_t>(guard + window_ms), std::memory_order_relaxed);
        set_state_and_notify(XiaozhiState::FollowUp, shown ? shown->text : "Đang chờ bạn nói tiếp...");
        return;
    }
    g_ctx.follow_up_until_ms = 0;
    g_ctx.follow_up_until_atomic.store(0, std::memory_order_relaxed);
    g_ctx.follow_up_total_ms.store(0, std::memory_order_relaxed);
    g_ctx.follow_up_preroll.store(false);
    if (!g_ctx.ws_connected.load()) close_audio_channel(false);
    char idle_sub[112] = {};
    format_idle_subtitle(idle_sub, sizeof(idle_sub));
    set_state_and_notify(XiaozhiState::Idle, shown ? shown->text : idle_sub);
    g_ctx.notice_until_ms = shown ? t + NOTICE_MS : 0;
}

void xiaozhi_worker_task(void* /*arg*/) {
    while (true) {
        uint32_t bits = 0;
        xTaskNotifyWait(0, 0xFFFFFFFFU, &bits, pdMS_TO_TICKS(40));

        const bool sta_online = is_sta_online();
        if (sta_online != g_ctx.sta_was_online) {
            g_ctx.sta_was_online = sta_online;
            if (sta_online) {
                g_ctx.relink_fails.store(0);
                g_ctx.next_relink_ms = now_ms() + RELINK_CLEAN_MS;
                g_ctx.next_ota_retry_ms = 0;
            } else if (g_ctx.ws && g_ctx.state.load() == XiaozhiState::Idle) {
                close_audio_channel(false);  // the socket cannot survive losing Wi-Fi
            }
        }

        if (bits & BIT_OTA_REFRESH) {
            const XiaozhiState st = g_ctx.state.load();
            close_audio_channel(false);
            g_ctx.pending_listen_after_hello = false;
            g_ctx.ota_fail_count = 0;
            g_ctx.relink_fails.store(0);
            g_ctx.next_relink_ms = 0;
            g_ctx.cached_ws_url[0] = '\0';
            g_ctx.cached_ws_token[0] = '\0';
            if (st == XiaozhiState::Error) {
                set_state_and_notify(XiaozhiState::Error, "Đang thử kết nối lại...");
            } else if (st != XiaozhiState::Idle) {
                char idle_sub[112] = {};
                format_idle_subtitle(idle_sub, sizeof(idle_sub));
                set_state_and_notify(XiaozhiState::Idle, idle_sub);
            }
            fetch_ota_config();
        } else if (g_ctx.ota_retry_scheduled && now_ms() >= g_ctx.next_ota_retry_ms) {
            g_ctx.ota_retry_scheduled = false;
            fetch_ota_config();
        } else if (g_ctx.state.load() == XiaozhiState::Idle &&
                   !g_ctx.ws_connected.load() && !g_ctx.ws_connecting.load() &&
                   !g_ctx.ota_retry_scheduled &&
                   !g_ctx.activation_pending.load() && g_ctx.ota_ready.load() &&
                   g_ctx.ota_url[0] != '\0' && g_ctx.cached_ota_ms > 0 &&
                   is_sta_online() && (now_ms() - g_ctx.cached_ota_ms) >= OTA_BG_REFRESH_MS) {
            ESP_LOGI(TAG, "Background OTA cache refresh (age >= 25m)");
            fetch_ota_config();
        } else if ((g_ctx.state.load() == XiaozhiState::Idle || g_ctx.state.load() == XiaozhiState::Error) &&
                   !g_ctx.ws_connected.load() && !g_ctx.ws_connecting.load() &&
                   !g_ctx.pending_listen_after_hello &&
                   (bits & (BIT_WS_CLEANUP | BIT_WS_RECOVER_TURN)) == 0 &&
                   !g_ctx.activation_pending.load() && g_ctx.ota_ready.load() &&
                   !g_ctx.mic_paused.load() && sta_online && now_ms() >= g_ctx.next_relink_ms) {
            const size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
            if (free_int < RELINK_MIN_FREE_INT) {
                g_ctx.next_relink_ms = now_ms() + 10000LL;
                ESP_LOGW(TAG, "AI link postponed: free_int=%u", static_cast<unsigned>(free_int));
            } else if (!open_audio_channel(true, true)) {
                schedule_relink("start_failed", false);
            }
        }

        if (bits & BIT_SEND_HELLO) {
            if (g_ctx.ws != nullptr && g_ctx.ws_connected.load() && !g_ctx.hello_acked.load()) {
                send_hello_message();
            }
        }

        if (bits & BIT_WS_RECOVER_TURN) {
            if (!g_ctx.turn_recovery_used.exchange(true) && !g_ctx.mic_paused.load()) {
                ESP_LOGW(TAG, "WS dropped mid-turn -> auto-reconnecting with %u backup samples in PSRAM",
                         static_cast<unsigned>(tx_ring_size()));
                g_ctx.pre_roll_active.store(true);
                g_ctx.pending_listen_after_hello = true;
                close_audio_channel(false, true);
                g_ctx.turn_recovering.store(false);
                set_state_and_notify(XiaozhiState::Connecting, "Đang nối lại AI (giữ câu nói)...");
                if (!open_audio_channel(true)) {
                    g_ctx.pending_listen_after_hello = false;
                    close_audio_channel(false, false);
                    schedule_relink("recover_failed", false, RELINK_AFTER_ERROR_MS);
                    set_state_and_notify(XiaozhiState::Error, "Mất kết nối AI • Đang tự nối lại");
                } else {
                    // Drain any stale cleanup/recover notifications queued by the destroyed socket
                    uint32_t stale_bits = 0;
                    xTaskNotifyWait(0, BIT_WS_CLEANUP | BIT_WS_RECOVER_TURN, &stale_bits, 0);
                }
                bits &= ~BIT_WS_CLEANUP;
            } else {
                g_ctx.turn_recovering.store(false);
                bits |= BIT_WS_CLEANUP;
            }
        }

        if (bits & BIT_WS_CLEANUP) {
            int http_st = g_ctx.last_ws_http_status.exchange(0);
            bool was_prewarm = g_ctx.ws_prewarming.exchange(false);
            bool was_idle_warm = !was_prewarm &&
                                 !g_ctx.pending_listen_after_hello &&
                                 (g_ctx.state.load() == XiaozhiState::Idle);
            bool want_retry_token = g_ctx.pending_listen_after_hello &&
                                    !g_ctx.open_retried_after_ota &&
                                    g_ctx.ota_url[0] != '\0' &&
                                    (http_st == 401 || http_st == 403);
            bool was_active_turn = !was_prewarm &&
                                   (g_ctx.pending_listen_after_hello ||
                                    (g_ctx.state.load() != XiaozhiState::Idle));
            const bool was_healthy = link_was_healthy();
            close_audio_channel(false, want_retry_token);
            if (!want_retry_token && (http_st == 401 || http_st == 403)) {
                g_ctx.cached_ws_url[0] = '\0';  // token expired: the next attempt fetches a new one
                g_ctx.cached_ws_token[0] = '\0';
            }
            if (want_retry_token) {
                ESP_LOGW(TAG, "WS auth HTTP %d -> refreshing OTA token once", http_st);
                g_ctx.open_retried_after_ota = true;
                g_ctx.cached_ws_url[0] = '\0';
                g_ctx.cached_ws_token[0] = '\0';
                if (!open_audio_channel(true, false)) {
                    g_ctx.pending_listen_after_hello = false;
                    tx_ring_flush();
                }
            } else if (was_prewarm || was_idle_warm) {
                if (!g_ctx.activation_pending.load()) {
                    schedule_relink(was_prewarm ? "connect_failed" : "idle_closed", was_healthy);
                }
            } else {
                g_ctx.pending_listen_after_hello = false;
                g_ctx.open_retried_after_ota = false;
                schedule_relink("turn_closed", was_healthy);
                char idle_sub[112] = {};
                if (was_active_turn && !g_ctx.activation_pending.load()) {
                    std::snprintf(idle_sub, sizeof(idle_sub), "Mất kết nối AI • Chạm hoặc gọi lại");
                } else {
                    format_idle_subtitle(idle_sub, sizeof(idle_sub));
                }
                set_state_and_notify(XiaozhiState::Idle, idle_sub);
            }
        }

        if (bits & BIT_WAKE_WORD) {
            ESP_LOGI(TAG, "Handling Wake Word -> start listening");
            start_listening_turn(true, true, false);
        }
        if (bits & BIT_VAD_SPEECH) {
            const bool manual = g_ctx.pending_listen_manual;
            const bool stop_soon = g_ctx.pending_ptt_stop_after_hello;
            g_ctx.pending_listen_manual = false;
            g_ctx.pending_ptt_stop_after_hello = false;
            ESP_LOGI(TAG, "Starting/continuing listening turn (manual=%d)", manual ? 1 : 0);
            start_listening_turn(false, false, manual);
            if (manual && stop_soon && g_ctx.state.load() == XiaozhiState::Listening) {
                int64_t drain_end = now_ms() + 1400;
                while (g_ctx.ws_connected.load() && tx_ring_size() >= PCM_FRAME_SAMPLES && now_ms() < drain_end) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                stop_listening_turn(true);
            }
        }
        if (bits & BIT_PTT_START) {
            ESP_LOGI(TAG, "PTT hold -> start forced manual listening");
            start_listening_turn(true, false, true);
        }
        if (bits & BIT_PTT_STOP) {
            if (g_ctx.state.load() == XiaozhiState::Listening && g_ctx.ptt_manual_mode.load()) {
                ESP_LOGI(TAG, "PTT release -> stop listening immediately");
                stop_listening_turn(true);
            } else if (g_ctx.pending_listen_after_hello && g_ctx.pending_listen_manual) {
                ESP_LOGI(TAG, "PTT released while WS connecting -> will stop right after pre-roll drain");
                g_ctx.pending_ptt_stop_after_hello = true;
            }
        }
        if (bits & BIT_LOCAL_COMMAND) {
            g_ctx.mic_streaming.store(false);
            g_ctx.pre_roll_active.store(false);
            g_ctx.pre_roll_draining.store(false);
            g_ctx.closing_turn.store(false);
            tx_ring_flush();
            send_abort_message("done_locally");
            AssistResult result = {};
            assist_execute(&result);
            play_result(result.ok);
            end_answer(&result, result.end);
        }
        if (bits & BIT_CUT_ANSWER) {
            ESP_LOGI(TAG, "The AI was reading code, cut off");
            send_abort_message("code");
            bits |= BIT_TTS_DONE;
        }
        if (bits & BIT_CANCEL_TURN) {
            XiaozhiState cur = g_ctx.state.load();
            g_ctx.drop_reply.store(true);
            if (cur == XiaozhiState::Speaking || cur == XiaozhiState::Thinking) {
                g_ctx.speaker_abort.store(true);
                board_audio_flush_playback();
                send_abort_message("user_cancel");
            } else if (cur == XiaozhiState::Listening || cur == XiaozhiState::Connecting) {
                g_ctx.mic_streaming.store(false);
                g_ctx.pre_roll_active.store(false);
                g_ctx.pre_roll_draining.store(false);
                g_ctx.ptt_manual_mode.store(false);
                g_ctx.pending_listen_after_hello = false;
                g_ctx.pending_listen_manual = false;
                g_ctx.pending_ptt_stop_after_hello = false;
                tx_ring_flush();
                if (g_ctx.ws_connected.load()) {
                    send_abort_message("user_cancel");
                    send_listen_state("stop");
                }
            }
            g_ctx.follow_up_until_ms = 0;
            g_ctx.follow_up_until_atomic.store(0, std::memory_order_relaxed);
            g_ctx.follow_up_total_ms.store(0, std::memory_order_relaxed);
            g_ctx.follow_up_preroll.store(false);
            g_ctx.thinking_since_ms = 0;
            if (g_ctx.ws_connected.load() && cur != XiaozhiState::Connecting) {
                char idle_sub[112] = {};
                format_idle_subtitle(idle_sub, sizeof(idle_sub));
                set_state_and_notify(XiaozhiState::Idle, idle_sub);
            } else {
                close_audio_channel(true);
            }
        }
        if (bits & BIT_TOGGLE_CHAT) {
            XiaozhiState cur = g_ctx.state.load();
            if (cur == XiaozhiState::Speaking) {
                g_ctx.speaker_abort.store(true);
                board_audio_flush_playback();
                g_ctx.drop_reply.store(true);
                send_abort_message("user_tap");
                set_state_and_notify(XiaozhiState::Idle, "Đã ngắt lời AI");
            } else if (cur == XiaozhiState::Listening) {
                stop_listening_turn(true);
            } else if (cur == XiaozhiState::Connecting || g_ctx.ws_connecting.load()) {
                g_ctx.pending_listen_after_hello = false;
                g_ctx.pending_listen_manual = false;
                g_ctx.pending_ptt_stop_after_hello = false;
                close_audio_channel(true);
            } else {
                start_listening_turn(true, false, false);
            }
        }
        if (bits & BIT_TTS_DONE) {
            int wait_loops = 0;
            while (board_audio_is_playing() && !g_ctx.speaker_abort.load() && wait_loops < 120) {
                vTaskDelay(pdMS_TO_TICKS(20));
                ++wait_loops;
            }
            if (g_ctx.state.load() == XiaozhiState::Speaking) {
                AssistResult light = {};
                // The AI said nothing useful about the lamp, or promised too much
                const bool tell = g_ctx.light_turn.exchange(false) && assist_finish_light(&light) &&
                                  (!light.ok || !g_ctx.voiced.load());
                if (tell) play_result(light.ok);
                end_answer(tell ? &light : nullptr, assist_take_end());
            }
        }

        // Catch immediate follow-up speech even if VAD stayed high across TTS end
        const XiaozhiState fu_st = g_ctx.state.load();
        if ((fu_st == XiaozhiState::Idle || fu_st == XiaozhiState::FollowUp) &&
            g_ctx.follow_up_until_ms > 0 &&
            !g_ctx.mic_paused.load() && g_ctx.ws_connected.load()) {
            int64_t t = now_ms();
            if (t >= g_ctx.guard_until_ms.load() && t < g_ctx.follow_up_until_ms) {
                AmbientAudioSnapshot snap{};
                ambient_audio_get_snapshot(&snap);
                const bool crowded = (snap.noise_floor >= CROWD_NOISE_FLOOR_THR);
                const bool sustained_energy = (g_ctx.energy_streak_frames.load() >= ENERGY_STREAK_MIN_FRAMES);
                const int64_t last_e = g_ctx.last_mic_energy_ms.load();
                const bool recent_energy = (last_e > 0 && (t - last_e) <= 200);
                const bool voice_now = crowded
                                           ? (g_ctx.vad_speaking.load() && sustained_energy)
                                           : ((g_ctx.vad_speaking.load() && recent_energy) ||
                                              (g_ctx.energy_streak_frames.load() >= (ENERGY_STREAK_MIN_FRAMES + 1)));
                if (voice_now) {
                    ESP_LOGI(TAG, "Follow-up voice detected (crowded=%d, nf=%u) -> start listening immediately",
                             crowded ? 1 : 0, static_cast<unsigned>(snap.noise_floor));
                    start_listening_turn(false, false);
                }
            }
        }

        if (g_ctx.notice_until_ms > 0 && now_ms() >= g_ctx.notice_until_ms) {
            g_ctx.notice_until_ms = 0;
            if (g_ctx.state.load() == XiaozhiState::Idle) {
                char idle_sub[112] = {};
                format_idle_subtitle(idle_sub, sizeof(idle_sub));
                set_state_and_notify(XiaozhiState::Idle, idle_sub);
            }
        }

        poll_open_mic();

        if (g_ctx.state.load() == XiaozhiState::Listening) {
            int64_t t = now_ms();
            int64_t dt_tick = (g_ctx.last_worker_tick_ms > 0) ? (t - g_ctx.last_worker_tick_ms) : 0;
            if (dt_tick < 0) dt_tick = 0;
            if (dt_tick > 200) dt_tick = 200;
            g_ctx.last_worker_tick_ms = t;

            int64_t ls = g_ctx.listen_started_ms.load();
            if (g_ctx.ptt_manual_mode.load()) {
                // Forced manual PTT: bypass Local VAD early stop & 5s timeout (30s safety cap)
                if (ls > 0 && (t - ls) >= 30000LL) {
                    ESP_LOGW(TAG, "PTT 30s safety timeout -> stop listening");
                    stop_listening_turn(true);
                }
            } else {
                const bool cur_draining = g_ctx.pre_roll_draining.load();
                if (g_ctx.prev_preroll_draining && !cur_draining && !g_ctx.heard_speech_in_turn.load()) {
                    g_ctx.silence_since_ms.store(0);
                    g_ctx.closing_turn.store(false);
                    g_ctx.min_listen_hold_until_ms = t + MIN_LISTEN_HOLD_MS;
                    g_ctx.listen_started_ms.store(t);
                    ls = t;
                }
                g_ctx.prev_preroll_draining = cur_draining;

                int64_t last_e = g_ctx.last_mic_energy_ms.load();
                bool recent_energy = (last_e > 0 && (t - last_e) < 220LL);

                // Prevent residual wake-word VAD from falsely arming end-of-speech
                if (!g_ctx.heard_speech_in_turn.load() && ls > 0) {
                    bool can_arm = !g_ctx.wake_origin_turn.load() ||
                                   g_ctx.saw_post_wake_silence.load() ||
                                   ((t - ls) >= WAKE_SPEECH_SETTLE_MS && recent_energy);
                    if (can_arm && (g_ctx.vad_speaking.load() || ((t - ls) >= WAKE_SPEECH_SETTLE_MS && recent_energy))) {
                        g_ctx.heard_speech_in_turn.store(true);
                        g_ctx.silence_since_ms.store(0);
                    }
                }

                if (g_ctx.vad_speaking.load() || recent_energy) {
                    g_ctx.speech_active_ms += dt_tick;
                }
                int64_t hangover_ms = HANGOVER_LONG_MS;
                if (g_ctx.speech_active_ms < 1500LL) {
                    hangover_ms = HANGOVER_SHORT_MS;
                } else if (g_ctx.speech_active_ms < 5000LL) {
                    hangover_ms = HANGOVER_MED_MS;
                }
                if (g_ctx.auto_turn.load()) hangover_ms = OPEN_MIC_HANGOVER_MS;

                if (g_ctx.heard_speech_in_turn.load() && t >= g_ctx.min_listen_hold_until_ms) {
                    int64_t sil = g_ctx.silence_since_ms.load();
                    if (!g_ctx.vad_speaking.load() && !recent_energy) {
                        if (sil == 0) {
                            g_ctx.silence_since_ms.store(t);
                            g_ctx.closing_turn.store(false);
                        } else {
                            int64_t sil_elapsed = t - sil;
                            g_ctx.closing_turn.store(sil_elapsed >= (hangover_ms * 4LL) / 10LL);
                            if (sil_elapsed >= hangover_ms) {
                                ESP_LOGI(TAG, "Local VAD end-of-speech (speech=%lldms, hangover=%lldms) -> stop listening",
                                         static_cast<long long>(g_ctx.speech_active_ms),
                                         static_cast<long long>(hangover_ms));
                                stop_listening_turn(true);
                            }
                        }
                    } else {
                        g_ctx.silence_since_ms.store(0);
                        g_ctx.closing_turn.store(false);
                    }
                } else if (!cur_draining && !g_ctx.heard_speech_in_turn.load() &&
                           ls > 0 && (t - ls) >= LOCAL_VAD_NO_SPEECH_TIMEOUT_MS) {
                    ESP_LOGI(TAG, "Local VAD no-speech timeout (5.0s) -> Idle");
                    g_ctx.mic_streaming.store(false);
                    g_ctx.closing_turn.store(false);
                    g_ctx.pre_roll_active.store(false);
                    g_ctx.pre_roll_draining.store(false);
                    g_ctx.prev_preroll_draining = false;
                    g_ctx.wake_origin_turn.store(false);
                    g_ctx.saw_post_wake_silence.store(false);
                    g_ctx.listen_started_ms.store(0);
                    g_ctx.silence_since_ms.store(0);
                    tx_ring_flush();
                    send_listen_state("stop");
                    char idle_sub[112] = {};
                    format_idle_subtitle(idle_sub, sizeof(idle_sub));
                    set_state_and_notify(XiaozhiState::Idle, idle_sub);
                }
                if (g_ctx.state.load() == XiaozhiState::Listening &&
                    ls > 0 && (t - ls) >= AUTO_TURN_MAX_MS) {
                    ESP_LOGW(TAG, "Auto turn max cap (%llds) -> stop listening",
                             static_cast<long long>(AUTO_TURN_MAX_MS / 1000LL));
                    stop_listening_turn(true);
                }
            }
        }

        if (g_ctx.ws_connect_started_ms > 0 && !g_ctx.hello_acked.load() &&
            (now_ms() - g_ctx.ws_connect_started_ms) >= WS_CONNECT_TIMEOUT_MS) {
            bool was_prewarm = g_ctx.ws_prewarming.load();
            ESP_LOGW(TAG, "WS connect/hello timeout (%lldms, prewarm=%d) -> closing channel",
                     static_cast<long long>(WS_CONNECT_TIMEOUT_MS), was_prewarm ? 1 : 0);
            g_ctx.pending_listen_after_hello = false;
            close_audio_channel(false);
            if (was_prewarm) {
                schedule_relink("timeout", false);
            } else {
                schedule_relink("turn_timeout", false, RELINK_AFTER_ERROR_MS);
                set_state_and_notify(XiaozhiState::Error, "Kết nối AI quá hạn • Đang tự nối lại");
            }
        }

        if (g_ctx.auto_turn.load() && !g_ctx.turn_got_text.load() && g_ctx.thinking_since_ms > 0 &&
            g_ctx.state.load() == XiaozhiState::Thinking &&
            (now_ms() - g_ctx.thinking_since_ms) >= OPEN_MIC_NO_TEXT_MS) {
            constexpr size_t kSteps = sizeof(OPEN_MIC_REST_MS) / sizeof(OPEN_MIC_REST_MS[0]);
            const uint8_t empty = g_ctx.open_mic_empty.load();
            g_ctx.open_mic_empty.store(static_cast<uint8_t>(std::min<int>(empty + 1, 200)));
            const int64_t rest = OPEN_MIC_REST_MS[std::min<size_t>(empty, kSteps - 1)];
            g_ctx.open_mic_rest_until_ms = now_ms() + rest;
            g_ctx.thinking_since_ms = 0;
            g_ctx.auto_turn.store(false);
            ESP_LOGI(TAG, "Hands-free: no words recognized (%u in a row), pause %lldms",
                     static_cast<unsigned>(empty + 1), static_cast<long long>(rest));
            if (empty >= 1) close_audio_channel(false);  // maybe the session is stuck: take a new one
            char idle_sub[112] = {};
            format_idle_subtitle(idle_sub, sizeof(idle_sub));
            set_state_and_notify(XiaozhiState::Idle, idle_sub);
        }

        if (g_ctx.light_turn.load() && g_ctx.thinking_since_ms > 0 && g_ctx.state.load() == XiaozhiState::Thinking &&
            (now_ms() - std::max(g_ctx.thinking_since_ms, g_ctx.last_rx_ms.load())) >= LIGHT_ANSWER_MS) {
            g_ctx.light_turn.store(false);
            g_ctx.drop_reply.store(true);
            g_ctx.thinking_since_ms = 0;
            send_abort_message("done_locally");
            AssistResult light = {};
            const bool tell = assist_finish_light(&light);
            if (tell) play_result(light.ok);
            end_answer(tell ? &light : nullptr, false);
        }

        // Tool calls and other traffic prove the session is alive, so they restart this timer.
        if (g_ctx.thinking_since_ms > 0 && g_ctx.state.load() == XiaozhiState::Thinking &&
            (now_ms() - std::max(g_ctx.thinking_since_ms, g_ctx.last_rx_ms.load())) >= 15000) {
            g_ctx.thinking_since_ms = 0;
            ESP_LOGW(TAG, "Thinking timeout (15s) -> new session");
            close_audio_channel(false);
            set_state_and_notify(XiaozhiState::Idle, "AI chưa trả lời • Chạm để hỏi lại");
        }

        if (g_ctx.state.load() == XiaozhiState::Speaking && !board_audio_is_playing() &&
            (now_ms() - g_ctx.last_rx_ms.load()) >= REPLY_SILENCE_TIMEOUT_MS) {
            ESP_LOGW(TAG, "Answer stalled (45s without data) -> new session");
            close_audio_channel(true);
        }

        const XiaozhiState fu_exp_st = g_ctx.state.load();
        if (g_ctx.follow_up_until_ms > 0 && now_ms() >= g_ctx.follow_up_until_ms &&
            (fu_exp_st == XiaozhiState::Idle || fu_exp_st == XiaozhiState::FollowUp)) {
            g_ctx.follow_up_until_ms = 0;
            g_ctx.follow_up_until_atomic.store(0, std::memory_order_relaxed);
            g_ctx.follow_up_total_ms.store(0, std::memory_order_relaxed);
            g_ctx.follow_up_preroll.store(false);
            tx_ring_flush();
            if (g_ctx.ws_connected.load()) {
                ESP_LOGI(TAG, "Follow-up window ended -> Idle (link stays open)");
                char idle_sub[112] = {};
                format_idle_subtitle(idle_sub, sizeof(idle_sub));
                set_state_and_notify(XiaozhiState::Idle, idle_sub);
            }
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

bool xiaozhi_is_connected(void) { return g_ctx.ws_connected.load() || g_ctx.ota_ready.load(); }
XiaozhiLink xiaozhi_get_link(void) {
    if (g_ctx.ws_connected.load() && g_ctx.hello_acked.load()) return XiaozhiLink::Online;
    if (!is_sta_online() || g_ctx.activation_pending.load() ||
        g_ctx.relink_fails.load() >= RELINK_OFFLINE_FAILS) {
        return XiaozhiLink::Offline;
    }
    return XiaozhiLink::Connecting;
}
bool xiaozhi_is_session_busy(void) {
    XiaozhiState st = g_ctx.state.load();
    return g_ctx.ws_connecting.load() ||
           g_ctx.pre_roll_active.load() ||
           g_ctx.turn_recovering.load() ||
           g_ctx.mic_streaming.load() ||
           st == XiaozhiState::Connecting ||
           st == XiaozhiState::Listening ||
           st == XiaozhiState::Thinking ||
           st == XiaozhiState::Speaking ||
           st == XiaozhiState::FollowUp;
}
bool xiaozhi_is_closing_turn(void) { return g_ctx.closing_turn.load(); }
XiaozhiState xiaozhi_get_state(void) { return g_ctx.state.load(); }
bool xiaozhi_is_wake_word_active(void) { return wake_word_engine_is_active() && !g_ctx.focus_mode.load(); }

void xiaozhi_get_device_info(XiaozhiDeviceInfo* out) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));
    if (g_ctx.info_mtx && xSemaphoreTake(g_ctx.info_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        std::snprintf(out->device_mac, sizeof(out->device_mac), "%s", g_ctx.device_mac);
        std::snprintf(out->client_id, sizeof(out->client_id), "%s", g_ctx.client_id);
        std::snprintf(out->activation_code, sizeof(out->activation_code), "%s", g_ctx.activation_code);
        std::snprintf(out->activation_message, sizeof(out->activation_message), "%s", g_ctx.activation_message);
        xSemaphoreGive(g_ctx.info_mtx);
    }
    out->connected = xiaozhi_is_connected();
}

void xiaozhi_trigger_reconnect(void) {
    if (g_ctx.worker_task) {
        xTaskNotify(g_ctx.worker_task, BIT_OTA_REFRESH, eSetBits);
    }
}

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

    ota_get_device_id(g_ctx.device_mac, sizeof(g_ctx.device_mac));
    ota_get_client_id(g_ctx.client_id, sizeof(g_ctx.client_id));
    ESP_LOGI(TAG, "Device-Id=%s Client-Id=%s", g_ctx.device_mac, g_ctx.client_id);

    std::snprintf(g_ctx.ota_url, sizeof(g_ctx.ota_url), "%s", DEFAULT_OTA_URL);
    std::snprintf(g_ctx.ws_url, sizeof(g_ctx.ws_url), "%s", DEFAULT_WS_URL);

    g_ctx.tx_mtx = xSemaphoreCreateMutex();
    g_ctx.tx_ring_mtx = xSemaphoreCreateMutex();
    g_ctx.info_mtx = xSemaphoreCreateMutex();
    g_ctx.ws_rx_buf = static_cast<char*>(heap_caps_malloc(WS_TEXT_RX_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    g_ctx.ws_bin_buf = static_cast<uint8_t*>(heap_caps_malloc(WS_BIN_RX_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    g_ctx.tx_ring = static_cast<int16_t*>(heap_caps_calloc(TX_PCM_RING_SAMPLES, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    g_ctx.pcm_acc = static_cast<int16_t*>(heap_caps_calloc(PCM_FRAME_SAMPLES, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));

#if XIAOZHI_USE_OPUS
    int err_enc = OPUS_OK, err_dec = OPUS_OK;
    g_ctx.opus_enc = opus_encoder_create(16000, 1, OPUS_APPLICATION_VOIP, &err_enc);
    g_ctx.opus_dec = opus_decoder_create(16000, 1, &err_dec);
    g_ctx.opus_rx_pcm = static_cast<int16_t*>(heap_caps_malloc(MAX_OPUS_DECODE_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    g_ctx.opus_tx_buf = static_cast<uint8_t*>(heap_caps_malloc(OPUS_TX_PACKET_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (err_enc == OPUS_OK && err_dec == OPUS_OK && g_ctx.opus_enc && g_ctx.opus_dec) {
        opus_encoder_ctl(g_ctx.opus_enc, OPUS_SET_BITRATE(24000));
        opus_encoder_ctl(g_ctx.opus_enc, OPUS_SET_VBR(1));
        opus_encoder_ctl(g_ctx.opus_enc, OPUS_SET_COMPLEXITY(0));
        opus_encoder_ctl(g_ctx.opus_enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
        g_ctx.use_opus.store(true);
        ESP_LOGI(TAG, "Opus 16kHz codec initialized (24kbps VBR, complexity=0)");
    }
#endif

    xTaskCreatePinnedToCoreWithCaps(xiaozhi_worker_task, "xz_worker", 12288, nullptr, 4,
                                    &g_ctx.worker_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    // Core 0: next to the speech front end and the LCD refills on core 1 encoding took longer than real time
    xTaskCreatePinnedToCoreWithCaps(xiaozhi_opus_tx_task, "xz_opus_tx", 32768, nullptr, 3,
                                    &g_ctx.opus_tx_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    WakeWordCallbacks ww_cbs = {};
    ww_cbs.on_wake_word = on_afe_wake_word;
    ww_cbs.on_vad_change = on_afe_vad_change;
    ww_cbs.on_audio_pcm = on_afe_audio_pcm;
    wake_word_engine_init(&ww_cbs, g_ctx.wake_word_enabled, g_ctx.aec_enabled);

    g_ctx.initialized = true;
    return ESP_OK;
}

void xiaozhi_on_touch_press(void) {
    if (g_ctx.worker_task) {
        xTaskNotify(g_ctx.worker_task, BIT_PTT_START, eSetBits);
    }
}

void xiaozhi_on_touch_release(void) {
    if (g_ctx.worker_task) {
        xTaskNotify(g_ctx.worker_task, BIT_PTT_STOP, eSetBits);
    }
}

void xiaozhi_set_focus_mode(bool enabled) {
    g_ctx.focus_mode.store(enabled);
    ESP_LOGI(TAG, "Xiaozhi Focus Mode %s (wake word %s)",
             enabled ? "ENABLED" : "DISABLED",
             enabled ? "suppressed" : "restored");
    if (g_ctx.state.load() == XiaozhiState::Idle) {
        char idle_sub[112] = {};
        format_idle_subtitle(idle_sub, sizeof(idle_sub));
        set_state_and_notify(XiaozhiState::Idle, idle_sub);
    }
}

void xiaozhi_set_hands_free(bool enabled) {
    if (g_ctx.hands_free.exchange(enabled) != enabled) {
        ESP_LOGI(TAG, "Hands-free listening %s", enabled ? "ON" : "OFF");
    }
}
bool xiaozhi_get_hands_free(void) { return g_ctx.hands_free.load(); }
void xiaozhi_set_name_required(bool required) {
    if (g_ctx.name_required.exchange(required) != required) {
        ESP_LOGI(TAG, "Hands-free %s", required ? "answers to its name only" : "answers to everybody");
        g_ctx.hands_free_shown = !hands_free_live();  // shows the other hint
    }
}
bool xiaozhi_get_name_required(void) { return g_ctx.name_required.load(); }
bool xiaozhi_is_hands_free_live(void) { return hands_free_live(); }

void xiaozhi_toggle_chat(void) {
    if (g_ctx.worker_task) {
        xTaskNotify(g_ctx.worker_task, BIT_TOGGLE_CHAT, eSetBits);
    }
}

void xiaozhi_cancel_turn(void) {
    if (g_ctx.worker_task) {
        xTaskNotify(g_ctx.worker_task, BIT_CANCEL_TURN, eSetBits);
    }
}

uint32_t xiaozhi_get_followup_remaining_ms(uint32_t* out_total_ms) {
    if (out_total_ms) {
        *out_total_ms = g_ctx.follow_up_total_ms.load(std::memory_order_relaxed);
    }
    const int64_t until = g_ctx.follow_up_until_atomic.load(std::memory_order_relaxed);
    if (until <= 0) return 0;
    const int64_t rem = until - now_ms();
    return (rem > 0) ? static_cast<uint32_t>(rem) : 0U;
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
        xTaskNotify(g_ctx.worker_task, BIT_OTA_REFRESH, eSetBits);
    }
    return ESP_OK;
}

esp_err_t xiaozhi_apply_wake_config(bool wake_word_enabled,
                                    bool aec_enabled,
                                    uint8_t wake_mode,
                                    const char* wake_model,
                                    const char* wake_phrase,
                                    uint8_t wake_sensitivity) {
    g_ctx.wake_word_enabled = wake_word_enabled;
    g_ctx.aec_enabled = aec_enabled;

    WakeWordRuntimeConfig wcfg = {};
    wcfg.wake_enabled = wake_word_enabled;
    wcfg.aec_enabled = aec_enabled;
    wcfg.wake_mode = wake_mode;
    if (wake_model && wake_model[0]) {
        std::snprintf(wcfg.wake_model, sizeof(wcfg.wake_model), "%s", wake_model);
    }
    if (wake_phrase && wake_phrase[0]) {
        std::snprintf(wcfg.wake_phrase, sizeof(wcfg.wake_phrase), "%s", wake_phrase);
    }
    wcfg.wake_sensitivity = wake_sensitivity;

    esp_err_t err = wake_word_engine_apply_config(&wcfg);
    if (err == ESP_OK && xiaozhi_is_connected() &&
        g_ctx.state.load() == XiaozhiState::Idle && g_ctx.follow_up_until_ms == 0) {
        char idle_sub[112] = {};
        format_idle_subtitle(idle_sub, sizeof(idle_sub));
        set_state_and_notify(XiaozhiState::Idle, idle_sub);
    }
    return err;
}

void xiaozhi_get_active_wake_label(char* out, size_t len) {
    wake_word_engine_get_active_label(out, len);
}

void xiaozhi_set_mic_paused(bool paused) {
    g_ctx.mic_paused.store(paused);
    if (paused) {
        if (g_ctx.mic_streaming.load() || g_ctx.pre_roll_active.load() ||
            g_ctx.follow_up_preroll.load() || g_ctx.turn_recovering.load()) {
            g_ctx.mic_streaming.store(false);
            g_ctx.pre_roll_active.store(false);
            g_ctx.pre_roll_draining.store(false);
            g_ctx.follow_up_preroll.store(false);
            g_ctx.turn_recovering.store(false);
            g_ctx.tail_draining.store(false);
            tx_ring_flush();
        }
        if (g_ctx.state.load() == XiaozhiState::Speaking) {
            g_ctx.speaker_abort.store(true);
            board_audio_flush_playback();
        }
    }
    wake_word_engine_set_paused(paused);
}
