#include "face_access.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "access_logger.h"
#include "cJSON.h"
#include "door_config.h"
#include "door_schedule.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nuc_hub_client.h"
#include "relay_controller.h"

#if __has_include("contracts/board_hal.h")
#include "contracts/board_hal.h"
#else
#include "board_hal.h"
#endif

#if __has_include("contracts/ui_lcd_bridge.h")
#include "contracts/ui_lcd_bridge.h"
#else
#include "ui_lcd_bridge.h"
#endif

namespace {

constexpr const char* TAG = "face_access";
constexpr const char* NVS_NS_FACES = "door_faces";
constexpr const char* NVS_KEY_LIST = "list_v1";
constexpr const char* NVS_KEY_CAM_ROT = "cam_rot";
constexpr const char* NVS_KEY_ANY_FACE = "any_face";
constexpr int DEFAULT_CAM_ROT_DEG = 90;
constexpr size_t UART_RX_BUF_SIZE = 2048;
constexpr uint32_t CMD_LIST_TIMEOUT_MS = 2000;
constexpr uint32_t CMD_ENROLL_TIMEOUT_MS = 18000;
constexpr uint32_t CMD_DELETE_TIMEOUT_MS = 2000;
constexpr uint32_t UNKNOWN_LOG_THROTTLE_MS = 10000;
constexpr int CAM_BAUD_FAST = 921600;
constexpr size_t PREVIEW_HEADER_BYTES = 15;
constexpr size_t PREVIEW_MAX_JPEG_BYTES = 16384;
constexpr uint8_t PREVIEW_MAGIC[4] = {0xAA, 0x55, 0x4A, 0x50};  // "\xAA\x55JP"

enum class PendingCmd {
    None = 0,
    List,
    Enroll,
    Delete,
    Clear,
};

struct CmdResult {
    esp_err_t err;
    int id;
};

struct FaceStoreBlob {
    uint32_t magic;
    uint32_t count;
    FaceRecord records[DOOR_MAX_FACES];
};
constexpr uint32_t FACES_MAGIC = 0x46414345U;  // "FACE"

SemaphoreHandle_t s_state_mutex = nullptr;
SemaphoreHandle_t s_tx_mutex = nullptr;
SemaphoreHandle_t s_cmd_mutex = nullptr;
QueueHandle_t s_resp_queue = nullptr;
TaskHandle_t s_rx_task = nullptr;
volatile bool s_task_running = false;

std::vector<FaceRecord> s_faces;
std::vector<FaceRecord> s_staging_faces;
std::vector<FaceRecord> s_reconcile_faces;

PendingCmd s_pending_cmd = PendingCmd::None;
bool s_reconciling = false;
bool s_cam_online = false;

bool s_has_unlocked = false;
int64_t s_last_unlock_ms = 0;
bool s_has_denied_log = false;
int64_t s_last_denied_log_ms = 0;
bool s_has_unknown_log = false;
int64_t s_last_unknown_log_ms = 0;

bool s_baud_fast = false;
bool s_baud_upgrade_requested = false;
bool s_cam_seen_boot = false;
bool s_manual_preview = false;
bool s_any_face_unlock = false;
int s_cam_rot_deg = DEFAULT_CAM_ROT_DEG;
char s_preview_label[48]{};

uint8_t* s_preview_jpg = nullptr;
size_t s_preview_jpg_len = 0;
int64_t s_preview_jpg_ms = 0;

void ensure_sync_objects(void) {
    if (!s_state_mutex) {
        s_state_mutex = xSemaphoreCreateMutex();
    }
    if (!s_tx_mutex) {
        s_tx_mutex = xSemaphoreCreateMutex();
    }
    if (!s_cmd_mutex) {
        s_cmd_mutex = xSemaphoreCreateMutex();
    }
    if (!s_resp_queue) {
        s_resp_queue = xQueueCreate(1, sizeof(CmdResult));
    }
}

int64_t now_ms(void) {
    return esp_timer_get_time() / 1000LL;
}

void copy_trunc(char* dst, size_t dst_size, const char* src) {
    if (!dst || dst_size == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    std::snprintf(dst, dst_size, "%s", src);
}

void save_faces_to_nvs_locked(void) {
    auto blob = std::make_unique<FaceStoreBlob>();
    if (!blob) {
        return;
    }
    blob->magic = FACES_MAGIC;
    blob->count = static_cast<uint32_t>(
        s_faces.size() < DOOR_MAX_FACES ? s_faces.size() : DOOR_MAX_FACES);
    for (uint32_t i = 0; i < blob->count; ++i) {
        blob->records[i] = s_faces[i];
    }
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS_FACES, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, NVS_KEY_LIST, blob.get(), sizeof(FaceStoreBlob));
        nvs_commit(h);
        nvs_close(h);
    }
}

void load_faces_from_nvs_locked(void) {
    s_faces.clear();
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS_FACES, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    auto blob = std::make_unique<FaceStoreBlob>();
    if (!blob) {
        nvs_close(h);
        return;
    }
    size_t len = sizeof(FaceStoreBlob);
    if (nvs_get_blob(h, NVS_KEY_LIST, blob.get(), &len) == ESP_OK &&
        len == sizeof(FaceStoreBlob) &&
        blob->magic == FACES_MAGIC && blob->count <= DOOR_MAX_FACES) {
        for (uint32_t i = 0; i < blob->count; ++i) {
            s_faces.push_back(blob->records[i]);
        }
    }
    nvs_close(h);
}

esp_err_t send_uart_json(cJSON* obj) {
    if (!obj) {
        return ESP_ERR_NO_MEM;
    }
    char* raw = cJSON_PrintUnformatted(obj);
    if (!raw) {
        return ESP_ERR_NO_MEM;
    }
    ensure_sync_objects();
    if (!s_tx_mutex) {
        cJSON_free(raw);
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    esp_err_t err = board_cam_uart_send_line(raw);
    xSemaphoreGive(s_tx_mutex);
    cJSON_free(raw);
    return err;
}

esp_err_t send_simple_cmd(const char* cmd) {
    cJSON* obj = cJSON_CreateObject();
    if (!obj) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(obj, "cmd", cmd);
    esp_err_t err = send_uart_json(obj);
    cJSON_Delete(obj);
    return err;
}

void store_and_show_preview(const uint8_t* meta, const uint8_t* jpg, size_t jpg_len) {
    const uint16_t w = static_cast<uint16_t>(meta[2] | (static_cast<uint16_t>(meta[3]) << 8));
    const uint16_t h = static_cast<uint16_t>(meta[4] | (static_cast<uint16_t>(meta[5]) << 8));
    const bool has_box = (meta[6] & 0x01u) != 0;
    const uint8_t bx0 = meta[7];
    const uint8_t by0 = meta[8];
    const uint8_t bx1 = meta[9];
    const uint8_t by1 = meta[10];

    char status_buf[96]{};
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    if (!s_preview_jpg) {
        s_preview_jpg = static_cast<uint8_t*>(std::malloc(PREVIEW_MAX_JPEG_BYTES));
    }
    if (s_preview_jpg && jpg_len <= PREVIEW_MAX_JPEG_BYTES) {
        std::memcpy(s_preview_jpg, jpg, jpg_len);
        s_preview_jpg_len = jpg_len;
        s_preview_jpg_ms = now_ms();
    }
    s_cam_online = true;
    const bool enrolling = (s_pending_cmd == PendingCmd::Enroll);
    const bool show_lcd = s_manual_preview || enrolling;
    if (has_box) {
        if (s_preview_label[0] != '\0') {
            std::snprintf(status_buf, sizeof(status_buf), "Đã bắt mặt! (%s)", s_preview_label);
        } else {
            std::snprintf(status_buf, sizeof(status_buf), "Đã bắt khuôn mặt!");
        }
    } else if (s_preview_label[0] != '\0') {
        std::snprintf(status_buf, sizeof(status_buf), "Đưa mặt vào khung (%s)", s_preview_label);
    } else {
        std::snprintf(status_buf, sizeof(status_buf), "Đưa mặt vào giữa khung...");
    }
    xSemaphoreGive(s_state_mutex);

    if (show_lcd) {
        ui_lcd_update_cam_preview(jpg, jpg_len, w, h, has_box, bx0, by0, bx1, by1, status_buf);
    }
}

void load_cam_rot_from_nvs_locked(void) {
    s_cam_rot_deg = DEFAULT_CAM_ROT_DEG;
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS_FACES, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    int32_t val = DEFAULT_CAM_ROT_DEG;
    size_t len = sizeof(val);
    if (nvs_get_blob(h, NVS_KEY_CAM_ROT, &val, &len) == ESP_OK &&
        len == sizeof(val) &&
        (val == 0 || val == 90 || val == 180 || val == 270)) {
        s_cam_rot_deg = static_cast<int>(val);
    }
    nvs_close(h);
}

void save_cam_rot_to_nvs_locked(int deg) {
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS_FACES, NVS_READWRITE, &h) == ESP_OK) {
        const int32_t val = static_cast<int32_t>(deg);
        nvs_set_blob(h, NVS_KEY_CAM_ROT, &val, sizeof(val));
        nvs_commit(h);
        nvs_close(h);
    }
}

void load_any_face_from_nvs_locked(void) {
    s_any_face_unlock = false;
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS_FACES, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t val = 0;
    size_t len = sizeof(val);
    if (nvs_get_blob(h, NVS_KEY_ANY_FACE, &val, &len) == ESP_OK && len == sizeof(val)) {
        s_any_face_unlock = (val != 0);
    }
    nvs_close(h);
}

void save_any_face_to_nvs_locked(bool enabled) {
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS_FACES, NVS_READWRITE, &h) == ESP_OK) {
        const uint8_t val = enabled ? 1U : 0U;
        nvs_set_blob(h, NVS_KEY_ANY_FACE, &val, sizeof(val));
        nvs_commit(h);
        nvs_close(h);
    }
}

void send_rotate_cmd(int deg) {
    cJSON* obj = cJSON_CreateObject();
    if (obj) {
        cJSON_AddStringToObject(obj, "cmd", "rotate");
        cJSON_AddNumberToObject(obj, "deg", deg);
        send_uart_json(obj);
        cJSON_Delete(obj);
    }
}

void maybe_request_fast_baud(void) {
    bool should_send = false;
    int rot_deg = DEFAULT_CAM_ROT_DEG;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_cam_seen_boot = true;
    rot_deg = s_cam_rot_deg;
    if (!s_baud_fast && !s_baud_upgrade_requested) {
        s_baud_upgrade_requested = true;
        should_send = true;
    }
    xSemaphoreGive(s_state_mutex);
    if (should_send) {
        send_rotate_cmd(rot_deg);
        cJSON* obj = cJSON_CreateObject();
        if (obj) {
            cJSON_AddStringToObject(obj, "cmd", "baud");
            cJSON_AddNumberToObject(obj, "rate", CAM_BAUD_FAST);
            send_uart_json(obj);
            cJSON_Delete(obj);
        }
    }
}

void merge_reconciled_faces_locked(const std::vector<FaceRecord>& incoming) {
    std::vector<FaceRecord> merged;
    merged.reserve(incoming.size());
    char now_ts[24]{};
    struct tm tm_val {};
    if (board_rtc_get(&tm_val) == ESP_OK) {
        door_schedule_format_log_ts(&tm_val, now_ts, sizeof(now_ts));
    }

    for (const auto& rec : incoming) {
        if (merged.size() >= DOOR_MAX_FACES) {
            break;
        }
        FaceRecord next = rec;
        for (const auto& existing : s_faces) {
            if (existing.id == rec.id) {
                if (existing.enrolled_at[0] != '\0') {
                    copy_trunc(next.enrolled_at, sizeof(next.enrolled_at), existing.enrolled_at);
                }
                break;
            }
        }
        if (next.enrolled_at[0] == '\0' && now_ts[0] != '\0') {
            copy_trunc(next.enrolled_at, sizeof(next.enrolled_at), now_ts);
        }
        merged.push_back(next);
    }
    bool changed = (merged.size() != s_faces.size());
    if (!changed) {
        for (size_t i = 0; i < merged.size(); ++i) {
            if (merged[i].id != s_faces[i].id ||
                std::strcmp(merged[i].name, s_faces[i].name) != 0 ||
                std::strcmp(merged[i].enrolled_at, s_faces[i].enrolled_at) != 0) {
                changed = true;
                break;
            }
        }
    }
    s_faces = std::move(merged);
    if (changed) {
        save_faces_to_nvs_locked();
    }
}

void uart_rx_task(void* /*arg*/) {
    auto line_buf = std::make_unique<char[]>(UART_RX_BUF_SIZE);
    auto chunk_buf = std::make_unique<uint8_t[]>(512);
    auto jpg_buf = std::make_unique<uint8_t[]>(PREVIEW_MAX_JPEG_BYTES);
    if (!line_buf || !chunk_buf || !jpg_buf) {
        s_rx_task = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    enum class RxMode { IdleOrJson, Magic, Meta, Payload, Crc };
    RxMode mode = RxMode::IdleOrJson;
    size_t line_pos = 0;
    bool line_overflow = false;
    size_t magic_pos = 0;
    uint8_t meta_buf[PREVIEW_HEADER_BYTES - 4]{};
    size_t meta_pos = 0;
    size_t jpg_expected = 0;
    size_t jpg_pos = 0;
    uint8_t crc_buf[2]{};
    size_t crc_pos = 0;
    int64_t last_probe_ms = now_ms();

    while (s_task_running) {
        if (nuc_hub_is_enabled()) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        if (!s_cam_seen_boot && (now_ms() - last_probe_ms) >= 900) {
            last_probe_ms = now_ms();
            const int next_baud = s_baud_fast ? 115200 : CAM_BAUD_FAST;
            if (board_cam_uart_set_baud(next_baud) == ESP_OK) {
                s_baud_fast = (next_baud == CAM_BAUD_FAST);
            }
            xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
            board_cam_uart_send_line("\n");
            xSemaphoreGive(s_tx_mutex);
            vTaskDelay(pdMS_TO_TICKS(20));
            send_simple_cmd("ping");
        }

        const int n = board_cam_uart_read_bytes(chunk_buf.get(), 512, 30);
        if (n <= 0) {
            continue;
        }

        for (int i = 0; i < n; ++i) {
            const uint8_t b = chunk_buf[i];
            switch (mode) {
                case RxMode::IdleOrJson:
                    if (line_pos == 0 && !line_overflow && b == PREVIEW_MAGIC[0]) {
                        mode = RxMode::Magic;
                        magic_pos = 1;
                    } else if (b == '\r') {
                        // ignore CR
                    } else if (b == '\n') {
                        if (!line_overflow && line_pos > 0) {
                            line_buf[line_pos] = '\0';
                            door_face_process_uart_line(line_buf.get());
                        }
                        line_pos = 0;
                        line_overflow = false;
                    } else if (!line_overflow) {
                        if (line_pos + 1 < UART_RX_BUF_SIZE) {
                            line_buf[line_pos++] = static_cast<char>(b);
                        } else {
                            line_overflow = true;
                        }
                    }
                    break;

                case RxMode::Magic:
                    if (b == PREVIEW_MAGIC[magic_pos]) {
                        ++magic_pos;
                        if (magic_pos == sizeof(PREVIEW_MAGIC)) {
                            mode = RxMode::Meta;
                            meta_pos = 0;
                        }
                    } else {
                        // False sync; feed back as idle
                        mode = RxMode::IdleOrJson;
                        if (b == '\n') {
                            line_pos = 0;
                        }
                    }
                    break;

                case RxMode::Meta:
                    meta_buf[meta_pos++] = b;
                    if (meta_pos == sizeof(meta_buf)) {
                        jpg_expected = static_cast<size_t>(
                            meta_buf[0] | (static_cast<size_t>(meta_buf[1]) << 8));
                        if (jpg_expected == 0 || jpg_expected > PREVIEW_MAX_JPEG_BYTES) {
                            mode = RxMode::IdleOrJson;
                        } else {
                            jpg_pos = 0;
                            mode = RxMode::Payload;
                        }
                    }
                    break;

                case RxMode::Payload:
                    jpg_buf[jpg_pos++] = b;
                    if (jpg_pos == jpg_expected) {
                        crc_pos = 0;
                        mode = RxMode::Crc;
                    }
                    break;

                case RxMode::Crc:
                    crc_buf[crc_pos++] = b;
                    if (crc_pos == 2) {
                        const uint16_t got_crc = static_cast<uint16_t>(
                            crc_buf[0] | (static_cast<uint16_t>(crc_buf[1]) << 8));
                        uint16_t sum1 = 0;
                        uint16_t sum2 = 0;
                        for (size_t k = 0; k < sizeof(meta_buf); ++k) {
                            sum1 = static_cast<uint16_t>((sum1 + meta_buf[k]) % 255u);
                            sum2 = static_cast<uint16_t>((sum2 + sum1) % 255u);
                        }
                        for (size_t k = 0; k < jpg_expected; ++k) {
                            sum1 = static_cast<uint16_t>((sum1 + jpg_buf[k]) % 255u);
                            sum2 = static_cast<uint16_t>((sum2 + sum1) % 255u);
                        }
                        const uint16_t calc_crc = static_cast<uint16_t>((sum2 << 8) | sum1);
                        if (got_crc == calc_crc) {
                            store_and_show_preview(meta_buf, jpg_buf.get(), jpg_expected);
                        } else {
                            ESP_LOGW(TAG, "Preview CRC mismatch (got=0x%04x calc=0x%04x len=%u)",
                                     got_crc, calc_crc, static_cast<unsigned>(jpg_expected));
                        }
                        mode = RxMode::IdleOrJson;
                    }
                    break;
            }
        }
    }
    s_rx_task = nullptr;
    vTaskDelete(nullptr);
}

void handle_face_match(int id, const char* json_name, float conf) {
    auto cfg_ptr = std::make_unique<DoorConfig>();
    if (!cfg_ptr || door_config_snapshot(cfg_ptr.get()) != ESP_OK) {
        return;
    }
    const DoorConfig& cfg = *cfg_ptr;

    bool is_enrolled = false;
    bool any_face_mode = false;
    char enrolled_name[32]{};
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    any_face_mode = s_any_face_unlock;
    for (const auto& rec : s_faces) {
        if (rec.id == id) {
            is_enrolled = true;
            copy_trunc(enrolled_name, sizeof(enrolled_name), rec.name);
            break;
        }
    }
    xSemaphoreGive(s_state_mutex);

    const char* actor = (enrolled_name[0] != '\0')
                            ? enrolled_name
                            : ((json_name && json_name[0] != '\0') ? json_name : "UnknownFace");

    char detail[64]{};
    if (any_face_mode && (!is_enrolled || id < 0)) {
        std::snprintf(detail, sizeof(detail), "any_face conf=%.2f", static_cast<double>(conf));
    } else {
        std::snprintf(detail, sizeof(detail), "id=%d conf=%.2f", id, static_cast<double>(conf));
    }

    uint32_t cooldown_ms =
        (cfg.face_cooldown_ms > 0) ? cfg.face_cooldown_ms : FACE_UNLOCK_COOLDOWN_MS;
    float min_conf = (cfg.face_min_conf > 0.0f) ? cfg.face_min_conf : FACE_MIN_CONFIDENCE;
    int64_t t_ms = now_ms();

    auto can_log_denial = [&]() -> bool {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        bool ok = !s_has_denied_log ||
                  (t_ms - s_last_denied_log_ms) >= static_cast<int64_t>(cooldown_ms);
        if (ok) {
            s_has_denied_log = true;
            s_last_denied_log_ms = t_ms;
        }
        xSemaphoreGive(s_state_mutex);
        return ok;
    };

    if (!any_face_mode) {
        if (!is_enrolled) {
            if (can_log_denial()) {
                access_logger_log(actor, "FACE", "FACE_DENIED_UNENROLLED", detail);
            }
            return;
        }

        if (conf < min_conf) {
            if (can_log_denial()) {
                access_logger_log(actor, "FACE", "FACE_DENIED_CONF", detail);
            }
            return;
        }
    }

    if (!cfg.face_auto_unlock) {
        if (can_log_denial()) {
            access_logger_log(actor, "FACE", "FACE_DENIED_DISABLED", detail);
        }
        return;
    }

    // Check RTC schedule & lockdown
    bool allowed_now = door_schedule_now_allowed(cfg.schedule, cfg.lockdown, nullptr, 0, nullptr);
    if (!allowed_now) {
        if (can_log_denial()) {
            const char* res = cfg.lockdown ? "FACE_DENIED_LOCKDOWN" : "FACE_DENIED_HOURS";
            const char* ui_msg = cfg.lockdown ? "Lockdown active" : "Outside open hours";
            board_audio_play_chime(ChimeType::AccessDenied);
            access_logger_log(actor, "FACE", res, detail);
            door_config_emit_event(DoorUiEvent::FaceDenied, actor, ui_msg);
        }
        return;
    }

    // Check unlock cooldown atomically
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    bool cooldown_ok =
        !s_has_unlocked || (t_ms - s_last_unlock_ms) >= static_cast<int64_t>(cooldown_ms);
    if (!cooldown_ok) {
        xSemaphoreGive(s_state_mutex);
        return;
    }
    s_has_unlocked = true;
    s_last_unlock_ms = t_ms;
    xSemaphoreGive(s_state_mutex);

    if (door_get_latch_mode()) {
        // Already latched open -> skip repeated chime/log spam while people walk past the camera
        if (relay_controller_is_latched_open()) {
            return;
        }
        if (relay_controller_latch_open() == ESP_OK) {
            board_audio_play_chime(ChimeType::UnlockOk);
            access_logger_log(actor, "FACE", "FACE_UNLOCK_LATCH", detail);
            door_config_emit_event(DoorUiEvent::FaceMatched, actor, "Giữ mở cửa tới hết giờ");
        }
        return;
    }

    if (relay_controller_pulse(cfg.relay.pulse_ms) == ESP_OK) {
        board_audio_play_chime(ChimeType::UnlockOk);
        access_logger_log(actor, "FACE", "FACE_UNLOCK_OK", detail);
        door_config_emit_event(DoorUiEvent::FaceMatched, actor, detail);
    }
}

}  // namespace

esp_err_t face_access_init(bool start_uart_task) {
    ensure_sync_objects();
    if (!s_state_mutex || !s_tx_mutex || !s_cmd_mutex || !s_resp_queue) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    load_faces_from_nvs_locked();
    load_cam_rot_from_nvs_locked();
    load_any_face_from_nvs_locked();
    s_staging_faces.clear();
    s_reconcile_faces.clear();
    s_pending_cmd = PendingCmd::None;
    s_reconciling = false;
    s_cam_online = false;
    s_has_unlocked = false;
    s_last_unlock_ms = 0;
    s_has_denied_log = false;
    s_last_denied_log_ms = 0;
    s_has_unknown_log = false;
    s_last_unknown_log_ms = 0;
    s_baud_fast = false;
    s_baud_upgrade_requested = false;
    s_cam_seen_boot = false;
    s_manual_preview = false;
    s_preview_label[0] = '\0';
    s_preview_jpg_len = 0;
    s_preview_jpg_ms = 0;
    xSemaphoreGive(s_state_mutex);

    if (start_uart_task && s_rx_task == nullptr) {
        s_task_running = true;
        BaseType_t ok = xTaskCreate(&uart_rx_task, "face_uart_rx", 8192, nullptr, 5, &s_rx_task);
        if (ok != pdPASS) {
            s_task_running = false;
            s_rx_task = nullptr;
            ESP_LOGE(TAG, "Failed to create face UART RX task");
            return ESP_ERR_NO_MEM;
        }
        // The AtomS3R-Cam stays powered while the Core2 reboots; the TX line glitch during
        // reset leaves junk bytes in the cam's RX line buffer. Terminate that partial line
        // first so the following ping is parsed cleanly (avoids "invalid_json").
        xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
        board_cam_uart_send_line("\n");
        xSemaphoreGive(s_tx_mutex);
        vTaskDelay(pdMS_TO_TICKS(50));
        // Probe camera asynchronously if already powered on
        send_simple_cmd("ping");
    }
    return ESP_OK;
}

void face_access_deinit(void) {
    s_task_running = false;
    // Note: uart_rx_task exits within <= 100ms timeout
}

uint16_t face_access_get_enrolled_count(void) {
    ensure_sync_objects();
    if (!s_state_mutex) {
        return 0;
    }
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    uint16_t count = static_cast<uint16_t>(s_faces.size());
    xSemaphoreGive(s_state_mutex);
    return count;
}

bool face_access_is_cam_online(void) {
    ensure_sync_objects();
    if (!s_state_mutex) {
        return false;
    }
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    bool online = s_cam_online;
    xSemaphoreGive(s_state_mutex);
    return online;
}

esp_err_t face_access_clear_all(void) {
    ensure_sync_objects();
    if (!s_state_mutex || !s_cmd_mutex || !s_resp_queue) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_faces.clear();
    save_faces_to_nvs_locked();
    bool online = s_cam_online;
    xSemaphoreGive(s_state_mutex);

    if (online) {
        send_simple_cmd("clear");
    }
    return ESP_OK;
}

esp_err_t door_face_list(FaceRecord* out_list,
                         size_t max_items,
                         size_t* out_count,
                         bool* out_cam_online,
                         bool* out_auto_unlock) {
    ensure_sync_objects();
    if (!s_state_mutex || !s_cmd_mutex || !s_resp_queue) {
        return ESP_ERR_NO_MEM;
    }

    DoorConfig cfg{};
    door_config_snapshot(&cfg);

    xSemaphoreTake(s_cmd_mutex, portMAX_DELAY);
    xQueueReset(s_resp_queue);

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_staging_faces.clear();
    s_pending_cmd = PendingCmd::List;
    xSemaphoreGive(s_state_mutex);

    esp_err_t tx_err = send_simple_cmd("list");
    if (tx_err == ESP_OK) {
        CmdResult res{};
        if (xQueueReceive(s_resp_queue, &res, pdMS_TO_TICKS(CMD_LIST_TIMEOUT_MS)) != pdTRUE) {
            xSemaphoreTake(s_state_mutex, portMAX_DELAY);
            if (s_pending_cmd == PendingCmd::List) {
                s_pending_cmd = PendingCmd::None;
                s_cam_online = false;
            }
            xSemaphoreGive(s_state_mutex);
        }
    } else {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        s_pending_cmd = PendingCmd::None;
        xSemaphoreGive(s_state_mutex);
    }

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    size_t count = s_faces.size();
    if (out_list && max_items > 0) {
        size_t copy_n = (count < max_items) ? count : max_items;
        for (size_t i = 0; i < copy_n; ++i) {
            out_list[i] = s_faces[i];
        }
    }
    if (out_count) {
        *out_count = count;
    }
    if (out_cam_online) {
        *out_cam_online = s_cam_online;
    }
    if (out_auto_unlock) {
        *out_auto_unlock = cfg.face_auto_unlock;
    }
    xSemaphoreGive(s_state_mutex);

    xSemaphoreGive(s_cmd_mutex);
    return ESP_OK;
}

esp_err_t door_face_enroll(const char* name, int* out_id) {
    if (!name || name[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_sync_objects();
    if (!s_state_mutex || !s_cmd_mutex || !s_resp_queue) {
        return ESP_ERR_NO_MEM;
    }

    char clean_name[32]{};
    copy_trunc(clean_name, sizeof(clean_name), name);

    xSemaphoreTake(s_cmd_mutex, portMAX_DELAY);

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    if (s_faces.size() >= DOOR_MAX_FACES) {
        xSemaphoreGive(s_state_mutex);
        xSemaphoreGive(s_cmd_mutex);
        return ESP_ERR_NO_MEM;
    }
    s_pending_cmd = PendingCmd::Enroll;
    copy_trunc(s_preview_label, sizeof(s_preview_label), clean_name);
    const bool had_manual_preview = s_manual_preview;
    xSemaphoreGive(s_state_mutex);

    ui_lcd_show_cam_preview("ĐĂNG KÝ KHUÔN MẶT", "Đưa mặt vào giữa khung...");
    if (!had_manual_preview) {
        cJSON* pv = cJSON_CreateObject();
        if (pv) {
            cJSON_AddStringToObject(pv, "cmd", "preview");
            cJSON_AddBoolToObject(pv, "on", true);
            send_uart_json(pv);
            cJSON_Delete(pv);
        }
    }

    xQueueReset(s_resp_queue);

    cJSON* cmd = cJSON_CreateObject();
    if (!cmd) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        s_pending_cmd = PendingCmd::None;
        if (!s_manual_preview) s_preview_label[0] = '\0';
        xSemaphoreGive(s_state_mutex);
        if (!had_manual_preview) {
            ui_lcd_hide_cam_preview();
        }
        xSemaphoreGive(s_cmd_mutex);
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(cmd, "cmd", "enroll");
    cJSON_AddStringToObject(cmd, "name", clean_name);
    esp_err_t tx_err = send_uart_json(cmd);
    cJSON_Delete(cmd);

    if (tx_err != ESP_OK) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        s_pending_cmd = PendingCmd::None;
        if (!s_manual_preview) s_preview_label[0] = '\0';
        xSemaphoreGive(s_state_mutex);
        if (!had_manual_preview) {
            ui_lcd_hide_cam_preview();
        }
        xSemaphoreGive(s_cmd_mutex);
        return tx_err;
    }

    CmdResult res{ESP_ERR_TIMEOUT, -1};
    const bool got_res =
        (xQueueReceive(s_resp_queue, &res, pdMS_TO_TICKS(CMD_ENROLL_TIMEOUT_MS)) == pdTRUE);

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    if (!got_res && s_pending_cmd == PendingCmd::Enroll) {
        s_pending_cmd = PendingCmd::None;
    }
    const bool hide_pv = !s_manual_preview;
    if (hide_pv) {
        s_preview_label[0] = '\0';
    }
    xSemaphoreGive(s_state_mutex);

    if (hide_pv) {
        cJSON* pv = cJSON_CreateObject();
        if (pv) {
            cJSON_AddStringToObject(pv, "cmd", "preview");
            cJSON_AddBoolToObject(pv, "on", false);
            send_uart_json(pv);
            cJSON_Delete(pv);
        }
        ui_lcd_hide_cam_preview();
    }

    if (!got_res) {
        xSemaphoreGive(s_cmd_mutex);
        return ESP_ERR_TIMEOUT;
    }

    if (res.err == ESP_OK && out_id) {
        *out_id = res.id;
    }
    xSemaphoreGive(s_cmd_mutex);
    return res.err;
}

esp_err_t door_face_delete(int id) {
    if (id < 0) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_sync_objects();
    if (!s_state_mutex || !s_cmd_mutex || !s_resp_queue) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_cmd_mutex, portMAX_DELAY);
    xQueueReset(s_resp_queue);

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_pending_cmd = PendingCmd::Delete;
    xSemaphoreGive(s_state_mutex);

    cJSON* cmd = cJSON_CreateObject();
    if (!cmd) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        s_pending_cmd = PendingCmd::None;
        xSemaphoreGive(s_state_mutex);
        xSemaphoreGive(s_cmd_mutex);
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(cmd, "cmd", "delete");
    cJSON_AddNumberToObject(cmd, "id", id);
    esp_err_t tx_err = send_uart_json(cmd);
    cJSON_Delete(cmd);

    if (tx_err != ESP_OK) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        s_pending_cmd = PendingCmd::None;
        xSemaphoreGive(s_state_mutex);
        xSemaphoreGive(s_cmd_mutex);
        return tx_err;
    }

    CmdResult res{ESP_ERR_TIMEOUT, id};
    if (xQueueReceive(s_resp_queue, &res, pdMS_TO_TICKS(CMD_DELETE_TIMEOUT_MS)) != pdTRUE) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        if (s_pending_cmd == PendingCmd::Delete) {
            s_pending_cmd = PendingCmd::None;
        }
        xSemaphoreGive(s_state_mutex);
        xSemaphoreGive(s_cmd_mutex);
        return ESP_ERR_TIMEOUT;
    }

    xSemaphoreGive(s_cmd_mutex);
    return res.err;
}

esp_err_t door_face_process_uart_line(const char* json_line) {
    if (!json_line || json_line[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_sync_objects();
    if (!s_state_mutex || !s_resp_queue) {
        return ESP_ERR_NO_MEM;
    }

    cJSON* root = cJSON_Parse(json_line);
    if (!root) {
        return ESP_ERR_INVALID_ARG;
    }

    cJSON* evt_item = cJSON_GetObjectItemCaseSensitive(root, "evt");
    if (!cJSON_IsString(evt_item) || evt_item->valuestring == nullptr) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }
    const char* evt = evt_item->valuestring;

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_cam_online = true;
    xSemaphoreGive(s_state_mutex);

    if (std::strcmp(evt, "ready") == 0) {
        // Trigger non-blocking reconciliation with AtomS3R-Cam
        bool should_send_list = false;
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        s_baud_fast = false;
        s_baud_upgrade_requested = false;
        if (s_pending_cmd == PendingCmd::None) {
            s_reconciling = true;
            s_reconcile_faces.clear();
            should_send_list = true;
        }
        xSemaphoreGive(s_state_mutex);
        if (should_send_list) {
            send_simple_cmd("list");
        }
        maybe_request_fast_baud();
        cJSON_Delete(root);
        return ESP_OK;
    }

    if (std::strcmp(evt, "pong") == 0) {
        cJSON* fw_item = cJSON_GetObjectItemCaseSensitive(root, "fw");
        cJSON* faces_item = cJSON_GetObjectItemCaseSensitive(root, "faces");
        (void)fw_item;
        (void)faces_item;
        ESP_LOGI(TAG, "AtomS3R-Cam online (fw=%s, faces=%d)",
                 (cJSON_IsString(fw_item) && fw_item->valuestring) ? fw_item->valuestring : "?",
                 cJSON_IsNumber(faces_item) ? faces_item->valueint : -1);
        maybe_request_fast_baud();
        cJSON_Delete(root);
        return ESP_OK;
    }

    if (std::strcmp(evt, "baud") == 0) {
        cJSON* rate_item = cJSON_GetObjectItemCaseSensitive(root, "rate");
        if (cJSON_IsNumber(rate_item) &&
            (rate_item->valueint == 115200 || rate_item->valueint == CAM_BAUD_FAST)) {
            if (board_cam_uart_set_baud(rate_item->valueint) == ESP_OK) {
                xSemaphoreTake(s_state_mutex, portMAX_DELAY);
                s_baud_fast = (rate_item->valueint == CAM_BAUD_FAST);
                xSemaphoreGive(s_state_mutex);
            }
        }
        cJSON_Delete(root);
        return ESP_OK;
    }

    if (std::strcmp(evt, "preview") == 0) {
        cJSON* on_item = cJSON_GetObjectItemCaseSensitive(root, "on");
        if (cJSON_IsBool(on_item) && !cJSON_IsTrue(on_item)) {
            xSemaphoreTake(s_state_mutex, portMAX_DELAY);
            const bool hide = s_manual_preview && s_pending_cmd != PendingCmd::Enroll;
            s_manual_preview = false;
            xSemaphoreGive(s_state_mutex);
            if (hide) {
                ui_lcd_hide_cam_preview();
            }
        }
        cJSON_Delete(root);
        return ESP_OK;
    }

    if (std::strcmp(evt, "rotate") == 0) {
        cJSON_Delete(root);
        return ESP_OK;
    }

    if (std::strcmp(evt, "list_item") == 0) {
        cJSON* id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
        cJSON* name_item = cJSON_GetObjectItemCaseSensitive(root, "name");
        if (cJSON_IsNumber(id_item) && cJSON_IsString(name_item) && name_item->valuestring) {
            FaceRecord rec{};
            rec.id = id_item->valueint;
            copy_trunc(rec.name, sizeof(rec.name), name_item->valuestring);

            xSemaphoreTake(s_state_mutex, portMAX_DELAY);
            if (s_pending_cmd == PendingCmd::List) {
                if (s_staging_faces.size() < DOOR_MAX_FACES) {
                    s_staging_faces.push_back(rec);
                }
            } else if (s_reconciling) {
                if (s_reconcile_faces.size() < DOOR_MAX_FACES) {
                    s_reconcile_faces.push_back(rec);
                }
            }
            xSemaphoreGive(s_state_mutex);
        }
        cJSON_Delete(root);
        return ESP_OK;
    }

    if (std::strcmp(evt, "list_end") == 0) {
        bool notify_list = false;
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        if (s_pending_cmd == PendingCmd::List) {
            merge_reconciled_faces_locked(s_staging_faces);
            s_staging_faces.clear();
            s_pending_cmd = PendingCmd::None;
            notify_list = true;
        } else if (s_reconciling) {
            merge_reconciled_faces_locked(s_reconcile_faces);
            s_reconcile_faces.clear();
            s_reconciling = false;
        }
        xSemaphoreGive(s_state_mutex);

        if (notify_list) {
            CmdResult res{ESP_OK, 0};
            xQueueOverwrite(s_resp_queue, &res);
        }
        cJSON_Delete(root);
        return ESP_OK;
    }

    if (std::strcmp(evt, "enrolled") == 0) {
        cJSON* ok_item = cJSON_GetObjectItemCaseSensitive(root, "ok");
        cJSON* id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
        cJSON* name_item = cJSON_GetObjectItemCaseSensitive(root, "name");
        cJSON* err_item = cJSON_GetObjectItemCaseSensitive(root, "err");

        CmdResult res{ESP_FAIL, -1};
        if (cJSON_IsBool(ok_item) && cJSON_IsTrue(ok_item) && cJSON_IsNumber(id_item)) {
            FaceRecord rec{};
            rec.id = id_item->valueint;
            copy_trunc(rec.name,
                       sizeof(rec.name),
                       (cJSON_IsString(name_item) && name_item->valuestring)
                           ? name_item->valuestring
                           : "User");
            struct tm tm_val {};
            if (board_rtc_get(&tm_val) == ESP_OK) {
                door_schedule_format_log_ts(&tm_val, rec.enrolled_at, sizeof(rec.enrolled_at));
            }

            xSemaphoreTake(s_state_mutex, portMAX_DELAY);
            bool updated = false;
            for (auto& existing : s_faces) {
                if (existing.id == rec.id) {
                    existing = rec;
                    updated = true;
                    break;
                }
            }
            if (!updated && s_faces.size() < DOOR_MAX_FACES) {
                s_faces.push_back(rec);
            }
            save_faces_to_nvs_locked();
            xSemaphoreGive(s_state_mutex);

            access_logger_log(rec.name, "FACE_ADMIN", "ENROLLED", "Enrolled face");
            res = CmdResult{ESP_OK, rec.id};
        } else {
            const char* err_str =
                (cJSON_IsString(err_item) && err_item->valuestring) ? err_item->valuestring : "";
            if (std::strcmp(err_str, "timeout") == 0) {
                res.err = ESP_ERR_TIMEOUT;
            } else if (std::strcmp(err_str, "full") == 0) {
                res.err = ESP_ERR_NO_MEM;
            } else {
                res.err = ESP_FAIL;
            }
        }

        bool notify = false;
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        if (s_pending_cmd == PendingCmd::Enroll) {
            s_pending_cmd = PendingCmd::None;
            notify = true;
        }
        xSemaphoreGive(s_state_mutex);
        if (notify) {
            xQueueOverwrite(s_resp_queue, &res);
        }
        cJSON_Delete(root);
        return ESP_OK;
    }

    if (std::strcmp(evt, "deleted") == 0) {
        cJSON* ok_item = cJSON_GetObjectItemCaseSensitive(root, "ok");
        cJSON* id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
        int del_id = cJSON_IsNumber(id_item) ? id_item->valueint : -1;
        bool ok = cJSON_IsBool(ok_item) && cJSON_IsTrue(ok_item);

        if (ok && del_id >= 0) {
            xSemaphoreTake(s_state_mutex, portMAX_DELAY);
            for (auto it = s_faces.begin(); it != s_faces.end(); ++it) {
                if (it->id == del_id) {
                    s_faces.erase(it);
                    break;
                }
            }
            save_faces_to_nvs_locked();
            xSemaphoreGive(s_state_mutex);

            char detail[32]{};
            std::snprintf(detail, sizeof(detail), "id=%d", del_id);
            access_logger_log("admin", "FACE_ADMIN", "DELETED", detail);
        }

        bool notify = false;
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        if (s_pending_cmd == PendingCmd::Delete) {
            s_pending_cmd = PendingCmd::None;
            notify = true;
        }
        xSemaphoreGive(s_state_mutex);
        if (notify) {
            CmdResult res{ok ? ESP_OK : ESP_ERR_NOT_FOUND, del_id};
            xQueueOverwrite(s_resp_queue, &res);
        }
        cJSON_Delete(root);
        return ESP_OK;
    }

    if (std::strcmp(evt, "match") == 0) {
        cJSON* id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
        cJSON* name_item = cJSON_GetObjectItemCaseSensitive(root, "name");
        cJSON* conf_item = cJSON_GetObjectItemCaseSensitive(root, "conf");
        if (cJSON_IsNumber(id_item) && cJSON_IsNumber(conf_item)) {
            int id = id_item->valueint;
            const char* name =
                (cJSON_IsString(name_item) && name_item->valuestring) ? name_item->valuestring : "";
            float conf = static_cast<float>(conf_item->valuedouble);
            handle_face_match(id, name, conf);
        }
        cJSON_Delete(root);
        return ESP_OK;
    }

    if (std::strcmp(evt, "unknown") == 0) {
        cJSON* conf_item = cJSON_GetObjectItemCaseSensitive(root, "conf");
        float conf = cJSON_IsNumber(conf_item) ? static_cast<float>(conf_item->valuedouble) : 0.0f;

        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        const bool any_face = s_any_face_unlock;
        xSemaphoreGive(s_state_mutex);

        if (any_face) {
            handle_face_match(-1, "FaceDetected", conf);
            cJSON_Delete(root);
            return ESP_OK;
        }

        int64_t t_ms = now_ms();

        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        bool log_now = !s_has_unknown_log ||
                       (t_ms - s_last_unknown_log_ms) >= static_cast<int64_t>(UNKNOWN_LOG_THROTTLE_MS);
        if (log_now) {
            s_has_unknown_log = true;
            s_last_unknown_log_ms = t_ms;
        }
        xSemaphoreGive(s_state_mutex);

        if (log_now) {
            char detail[32]{};
            std::snprintf(detail, sizeof(detail), "conf=%.2f", static_cast<double>(conf));
            access_logger_log("Unknown", "FACE", "FACE_UNKNOWN", detail);
            door_config_emit_event(DoorUiEvent::FaceDenied, "Unknown", "Unrecognized face");
        }
        cJSON_Delete(root);
        return ESP_OK;
    }

    if (std::strcmp(evt, "err") == 0) {
        cJSON* msg_item = cJSON_GetObjectItemCaseSensitive(root, "msg");
        const char* msg =
            (cJSON_IsString(msg_item) && msg_item->valuestring) ? msg_item->valuestring : "cam_err";
        bool notify = false;
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        const bool idle = (s_pending_cmd == PendingCmd::None);
        if (idle && std::strcmp(msg, "invalid_json") == 0) {
            // Junk bytes flushed from the cam RX buffer after a Core2 reset; harmless.
            ESP_LOGD(TAG, "AtomS3R-Cam discarded line noise");
        } else {
            ESP_LOGW(TAG, "AtomS3R-Cam error: %s", msg);
        }
        (void)msg;
        if (s_pending_cmd != PendingCmd::None) {
            s_pending_cmd = PendingCmd::None;
            notify = true;
        }
        xSemaphoreGive(s_state_mutex);
        if (notify) {
            CmdResult res{ESP_FAIL, -1};
            xQueueOverwrite(s_resp_queue, &res);
        }
        cJSON_Delete(root);
        return ESP_OK;
    }

    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t door_face_set_cam_rotation(int deg) {
    if (deg != 0 && deg != 90 && deg != 180 && deg != 270) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_sync_objects();
    if (!s_state_mutex) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_cam_rot_deg = deg;
    save_cam_rot_to_nvs_locked(deg);
    xSemaphoreGive(s_state_mutex);
    send_rotate_cmd(deg);
    return ESP_OK;
}

int door_face_get_cam_rotation(void) {
    ensure_sync_objects();
    if (!s_state_mutex) {
        return DEFAULT_CAM_ROT_DEG;
    }
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    const int deg = s_cam_rot_deg;
    xSemaphoreGive(s_state_mutex);
    return deg;
}

esp_err_t door_face_set_any_face_unlock(bool enabled) {
    ensure_sync_objects();
    if (!s_state_mutex) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_any_face_unlock = enabled;
    save_any_face_to_nvs_locked(enabled);
    xSemaphoreGive(s_state_mutex);
    return ESP_OK;
}

bool door_face_get_any_face_unlock(void) {
    ensure_sync_objects();
    if (!s_state_mutex) {
        return false;
    }
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    const bool en = s_any_face_unlock;
    xSemaphoreGive(s_state_mutex);
    return en;
}

esp_err_t door_face_set_preview(bool enabled, const char* label) {
    ensure_sync_objects();
    if (!s_state_mutex) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_manual_preview = enabled;
    if (enabled && label && label[0] != '\0') {
        copy_trunc(s_preview_label, sizeof(s_preview_label), label);
    } else if (!enabled) {
        s_preview_label[0] = '\0';
        s_preview_jpg_len = 0;
    }
    xSemaphoreGive(s_state_mutex);

    cJSON* obj = cJSON_CreateObject();
    if (!obj) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(obj, "cmd", "preview");
    cJSON_AddBoolToObject(obj, "on", enabled);
    esp_err_t err = send_uart_json(obj);
    cJSON_Delete(obj);

    if (enabled) {
        ui_lcd_show_cam_preview("CAMERA XEM THỬ",
                                (label && label[0] != '\0') ? label : "Đang chờ ảnh từ cam...");
    } else {
        ui_lcd_hide_cam_preview();
    }
    return err;
}

esp_err_t door_face_get_preview_jpeg(uint8_t* out_buf, size_t max_len, size_t* out_len) {
    if (out_len) *out_len = 0;
    if (!out_buf || max_len == 0 || !out_len) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_sync_objects();
    if (!s_state_mutex) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    if (!s_preview_jpg || s_preview_jpg_len == 0 || (now_ms() - s_preview_jpg_ms) > 5000) {
        xSemaphoreGive(s_state_mutex);
        return ESP_ERR_NOT_FOUND;
    }
    if (s_preview_jpg_len > max_len) {
        xSemaphoreGive(s_state_mutex);
        return ESP_ERR_INVALID_SIZE;
    }
    std::memcpy(out_buf, s_preview_jpg, s_preview_jpg_len);
    *out_len = s_preview_jpg_len;
    xSemaphoreGive(s_state_mutex);
    return ESP_OK;
}
