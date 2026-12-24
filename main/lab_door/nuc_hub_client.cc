#include "nuc_hub_client.h"

#include <cstdio>
#include <cstring>
#include <string>

#include "access_logger.h"
#include "cJSON.h"
#include "door_config.h"
#include "door_schedule.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#if __has_include("contracts/board_hal.h")
#include "contracts/board_hal.h"
#else
#include "board_hal.h"
#endif

#if __has_include("esp_crt_bundle.h")
#include "esp_crt_bundle.h"
#endif

namespace {

constexpr const char* TAG = "nuc_hub_cli";
constexpr const char* NVS_NS_CFG = "door_cfg";
constexpr const char* NVS_KEY_HUB = "hub_v1";
constexpr uint32_t HUB_CFG_MAGIC = 0x4E554348U;  // "NUCH"
constexpr uint32_t HUB_CFG_VERSION = 1;
constexpr const char* DEFAULT_HUB_TOKEN = "aclab-m5-sync-2026";
constexpr size_t MAX_HTTP_RESP_BYTES = 4096;
constexpr uint32_t SYNC_INTERVAL_MS = 4000;
constexpr int HTTPS_MIN_TIMEOUT_MS = 8000;
constexpr int HTTP_MIN_TIMEOUT_MS = 3000;

struct PersistedHubConfig {
    uint32_t magic;
    uint32_t version;
    HubConfig cfg;
};

struct UnlockReqMsg {
    char actor[24];
};

struct HttpResponseBuf {
    std::string body;
};

SemaphoreHandle_t s_mtx = nullptr;
QueueHandle_t s_unlock_q = nullptr;
TaskHandle_t s_sync_task = nullptr;
volatile bool s_running = false;
volatile bool s_force_sync_now = false;

HubConfig s_cfg{};
bool s_cfg_loaded = false;
bool s_hub_online = false;
bool s_atom_online = false;
uint16_t s_enrolled_faces = 0;
int64_t s_last_event_seq = -1;
int64_t s_last_err_log_ms = 0;

void ensure_sync_objects(void) {
    if (!s_mtx) {
        s_mtx = xSemaphoreCreateMutex();
    }
    if (!s_unlock_q) {
        s_unlock_q = xQueueCreate(4, sizeof(UnlockReqMsg));
    }
}

void copy_trunc(char* dst, size_t dst_size, const char* src) {
    if (!dst || dst_size == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    std::snprintf(dst, dst_size, "%s", src);
}

void sanitize_hub_url(char* url) {
    if (!url) return;
    // Trim leading whitespace
    size_t start = 0;
    while (url[start] == ' ' || url[start] == '\t' || url[start] == '\r' || url[start] == '\n') {
        ++start;
    }
    if (start > 0) {
        std::memmove(url, url + start, std::strlen(url + start) + 1);
    }
    // Trim trailing whitespace and slashes
    size_t len = std::strlen(url);
    while (len > 0 && (url[len - 1] == ' ' || url[len - 1] == '\t' ||
                       url[len - 1] == '\r' || url[len - 1] == '\n' ||
                       url[len - 1] == '/')) {
        url[--len] = '\0';
    }
    // Strip accidental "/admin" suffix if user pasted the admin portal URL
    if (len > 6 && std::strcmp(url + len - 6, "/admin") == 0) {
        len -= 6;
        url[len] = '\0';
        while (len > 0 && url[len - 1] == '/') {
            url[--len] = '\0';
        }
    }
}

void set_default_hub_cfg(HubConfig& cfg) {
    std::memset(&cfg, 0, sizeof(cfg));
    cfg.enabled = false;
    cfg.url[0] = '\0';
    copy_trunc(cfg.token, sizeof(cfg.token), DEFAULT_HUB_TOKEN);
}

esp_err_t load_hub_cfg_locked(HubConfig& out) {
    set_default_hub_cfg(out);
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS_CFG, NVS_READONLY, &h) != ESP_OK) {
        return ESP_OK;
    }
    PersistedHubConfig blob{};
    size_t len = sizeof(blob);
    esp_err_t err = nvs_get_blob(h, NVS_KEY_HUB, &blob, &len);
    nvs_close(h);
    if (err == ESP_OK && len == sizeof(blob) &&
        blob.magic == HUB_CFG_MAGIC && blob.version == HUB_CFG_VERSION) {
        out = blob.cfg;
        out.url[sizeof(out.url) - 1] = '\0';
        out.token[sizeof(out.token) - 1] = '\0';
        sanitize_hub_url(out.url);
    }
    return ESP_OK;
}

esp_err_t save_hub_cfg_locked(const HubConfig& cfg) {
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS_CFG, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    PersistedHubConfig blob{};
    blob.magic = HUB_CFG_MAGIC;
    blob.version = HUB_CFG_VERSION;
    blob.cfg = cfg;
    err = nvs_set_blob(h, NVS_KEY_HUB, &blob, sizeof(blob));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

esp_err_t http_event_cb(esp_http_client_event_t* evt) {
    if (!evt || !evt->user_data) {
        return ESP_OK;
    }
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
        auto* buf = static_cast<HttpResponseBuf*>(evt->user_data);
        if (buf->body.size() < MAX_HTTP_RESP_BYTES) {
            size_t avail = MAX_HTTP_RESP_BYTES - buf->body.size();
            size_t to_copy = static_cast<size_t>(evt->data_len) < avail
                                 ? static_cast<size_t>(evt->data_len)
                                 : avail;
            buf->body.append(static_cast<const char*>(evt->data), to_copy);
        }
    }
    return ESP_OK;
}

esp_err_t perform_hub_http(esp_http_client_method_t method,
                           const char* path,
                           const char* json_body,
                           int timeout_ms,
                           int* out_status,
                           std::string* out_resp) {
    if (out_status) *out_status = 0;
    if (out_resp) out_resp->clear();

    HubConfig cfg{};
    if (nuc_hub_get_config(&cfg) != ESP_OK || !cfg.enabled || cfg.url[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }

    char full_url[224] = {};
    std::snprintf(full_url, sizeof(full_url), "%s%s", cfg.url, path);

    const bool is_https = (std::strncmp(full_url, "https://", 8) == 0);
    const int min_timeout = is_https ? HTTPS_MIN_TIMEOUT_MS : HTTP_MIN_TIMEOUT_MS;
    const int eff_timeout = (timeout_ms < min_timeout) ? min_timeout : timeout_ms;

    HttpResponseBuf resp_buf{};
    esp_http_client_config_t hcfg{};
    hcfg.url = full_url;
    hcfg.method = method;
    hcfg.timeout_ms = eff_timeout;
    hcfg.buffer_size = 2048;
    hcfg.buffer_size_tx = 1024;
    hcfg.event_handler = http_event_cb;
    hcfg.user_data = &resp_buf;
#if __has_include("esp_crt_bundle.h")
    if (is_https) {
        hcfg.crt_bundle_attach = esp_crt_bundle_attach;
    }
#endif

    esp_http_client_handle_t client = esp_http_client_init(&hcfg);
    if (!client) {
        return ESP_ERR_NO_MEM;
    }

    if (cfg.token[0] != '\0') {
        esp_http_client_set_header(client, "X-Device-Token", cfg.token);
    }
    if (json_body != nullptr) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, json_body, static_cast<int>(std::strlen(json_body)));
    }

    esp_err_t err = esp_http_client_perform(client);
    int status = (err == ESP_OK) ? esp_http_client_get_status_code(client) : 0;
    esp_http_client_cleanup(client);

    if (out_status) *out_status = status;
    if (out_resp) *out_resp = resp_buf.body;
    return err;
}

void nuc_sync_task_fn(void* /*arg*/) {
    ESP_LOGI(TAG, "NUC Hub sync task started");
    int64_t last_poll_ms = 0;
    while (s_running) {
        UnlockReqMsg msg{};
        if (s_unlock_q && xQueueReceive(s_unlock_q, &msg, pdMS_TO_TICKS(50)) == pdTRUE) {
            door_desk_unlock(msg.actor[0] ? msg.actor : "m5_desk");
        }
        vTaskDelay(pdMS_TO_TICKS(20));

        if (!nuc_hub_is_enabled()) {
            continue;
        }
        const int64_t now_ms = esp_timer_get_time() / 1000LL;
        if (s_force_sync_now || last_poll_ms == 0 ||
            (now_ms - last_poll_ms) >= static_cast<int64_t>(SYNC_INTERVAL_MS)) {
            s_force_sync_now = false;
            nuc_hub_sync_once();
            last_poll_ms = esp_timer_get_time() / 1000LL;
        }
    }
    s_sync_task = nullptr;
    vTaskDelete(nullptr);
}

void start_sync_task_if_needed(void) {
    if (s_sync_task != nullptr) {
        return;
    }
    s_running = true;
    BaseType_t ok = xTaskCreate(
        nuc_sync_task_fn, "nuc_sync", 8192, nullptr, 3, &s_sync_task);
    if (ok != pdPASS) {
        s_running = false;
        ESP_LOGW(TAG, "Failed to start nuc_sync task");
    }
}

}  // namespace

esp_err_t nuc_hub_init(bool start_sync_task) {
    ensure_sync_objects();
    if (!s_mtx) return ESP_ERR_NO_MEM;

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    load_hub_cfg_locked(s_cfg);
    s_cfg_loaded = true;
    s_hub_online = false;
    s_atom_online = false;
    s_enrolled_faces = 0;
    s_last_event_seq = -1;
    bool should_start = start_sync_task && s_cfg.enabled && (s_cfg.url[0] != '\0');
    xSemaphoreGive(s_mtx);

    if (should_start) {
        start_sync_task_if_needed();
    }
    return ESP_OK;
}

void nuc_hub_deinit(void) {
    s_running = false;
    if (s_mtx) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        s_hub_online = false;
        s_atom_online = false;
        s_enrolled_faces = 0;
        s_last_event_seq = -1;
        xSemaphoreGive(s_mtx);
    }
}

bool nuc_hub_is_enabled(void) {
    ensure_sync_objects();
    if (!s_mtx) return false;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool en = s_cfg_loaded && s_cfg.enabled && (s_cfg.url[0] != '\0');
    xSemaphoreGive(s_mtx);
    return en;
}

bool nuc_hub_is_online(void) {
    ensure_sync_objects();
    if (!s_mtx) return false;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool on = s_hub_online;
    xSemaphoreGive(s_mtx);
    return on;
}

bool nuc_hub_is_atom_online(void) {
    ensure_sync_objects();
    if (!s_mtx) return false;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool on = s_hub_online && s_atom_online;
    xSemaphoreGive(s_mtx);
    return on;
}

uint16_t nuc_hub_get_enrolled_faces(void) {
    ensure_sync_objects();
    if (!s_mtx) return 0;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    uint16_t n = s_enrolled_faces;
    xSemaphoreGive(s_mtx);
    return n;
}

esp_err_t nuc_hub_get_config(HubConfig* out) {
    if (!out) return ESP_ERR_INVALID_ARG;
    ensure_sync_objects();
    if (!s_mtx) return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (!s_cfg_loaded) {
        load_hub_cfg_locked(s_cfg);
        s_cfg_loaded = true;
    }
    *out = s_cfg;
    xSemaphoreGive(s_mtx);
    return ESP_OK;
}

esp_err_t nuc_hub_set_config(const HubConfig* in) {
    if (!in) return ESP_ERR_INVALID_ARG;
    ensure_sync_objects();
    if (!s_mtx) return ESP_ERR_NO_MEM;

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (!s_cfg_loaded) {
        load_hub_cfg_locked(s_cfg);
        s_cfg_loaded = true;
    }
    HubConfig next = s_cfg;
    next.enabled = in->enabled;
    copy_trunc(next.url, sizeof(next.url), in->url);
    sanitize_hub_url(next.url);
    if (in->token[0] != '\0' && std::strcmp(in->token, "***") != 0) {
        copy_trunc(next.token, sizeof(next.token), in->token);
    }
    if (next.enabled && next.url[0] == '\0') {
        xSemaphoreGive(s_mtx);
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = save_hub_cfg_locked(next);
    bool should_start = false;
    if (err == ESP_OK) {
        s_cfg = next;
        s_hub_online = false;
        s_atom_online = false;
        s_last_event_seq = -1;
        s_last_err_log_ms = 0;
        should_start = s_cfg.enabled && (s_cfg.url[0] != '\0');
    }
    xSemaphoreGive(s_mtx);
    if (should_start) {
        s_force_sync_now = true;
        start_sync_task_if_needed();
    }
    return err;
}

esp_err_t nuc_hub_unlock(const char* actor, uint32_t pulse_ms) {
    cJSON* req = cJSON_CreateObject();
    if (!req) return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(req, "actor", (actor && actor[0]) ? actor : "m5_desk");
    cJSON_AddNumberToObject(req, "pulse_ms", static_cast<double>(pulse_ms));
    char* body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!body) return ESP_ERR_NO_MEM;

    int status = 0;
    std::string resp;
    esp_err_t err = perform_hub_http(HTTP_METHOD_POST, "/api/device/unlock", body, 2500, &status, &resp);
    cJSON_free(body);

    if (err != ESP_OK || status < 200 || status >= 300) {
        ESP_LOGW(TAG, "NUC unlock failed: err=%d http=%d", err, status);
        return (status == 503) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }

    if (!resp.empty()) {
        cJSON* parsed = cJSON_Parse(resp.c_str());
        if (parsed) {
            const cJSON* ok_item = cJSON_GetObjectItemCaseSensitive(parsed, "ok");
            bool ok = cJSON_IsTrue(ok_item);
            cJSON_Delete(parsed);
            if (!ok) return ESP_FAIL;
        }
    }
    return ESP_OK;
}

esp_err_t nuc_hub_lock(void) {
    int status = 0;
    esp_err_t err = perform_hub_http(HTTP_METHOD_POST, "/api/device/lock", "{}", 2000, &status, nullptr);
    return (err == ESP_OK && status >= 200 && status < 300) ? ESP_OK : ESP_FAIL;
}

esp_err_t nuc_hub_push_schedule(const DaySchedule days[7], bool lockdown) {
    if (!days || !nuc_hub_is_enabled()) return ESP_ERR_INVALID_STATE;
    cJSON* root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;
    cJSON_AddBoolToObject(root, "lockdown", lockdown);
    cJSON* arr = cJSON_AddArrayToObject(root, "days");
    for (int i = 0; i < 7; ++i) {
        cJSON* d = cJSON_CreateObject();
        cJSON_AddBoolToObject(d, "enabled", days[i].enabled);
        cJSON_AddNumberToObject(d, "open", days[i].open_hhmm);
        cJSON_AddNumberToObject(d, "close", days[i].close_hhmm);
        cJSON_AddItemToArray(arr, d);
    }
    char* body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return ESP_ERR_NO_MEM;

    int status = 0;
    esp_err_t err = perform_hub_http(HTTP_METHOD_POST, "/api/device/schedule", body, 2000, &status, nullptr);
    cJSON_free(body);
    return (err == ESP_OK && status >= 200 && status < 300) ? ESP_OK : ESP_FAIL;
}

esp_err_t nuc_hub_push_relay(const RelayConfig* cfg) {
    if (!cfg || !nuc_hub_is_enabled()) return ESP_ERR_INVALID_STATE;
    cJSON* root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;
    cJSON_AddNumberToObject(root, "gpio", cfg->gpio_num);
    cJSON_AddNumberToObject(root, "active_level", cfg->active_level);
    cJSON_AddNumberToObject(root, "pulse_ms", cfg->pulse_ms);
    char* body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return ESP_ERR_NO_MEM;

    int status = 0;
    esp_err_t err = perform_hub_http(HTTP_METHOD_POST, "/api/device/relay", body, 2000, &status, nullptr);
    cJSON_free(body);
    return (err == ESP_OK && status >= 200 && status < 300) ? ESP_OK : ESP_FAIL;
}

esp_err_t nuc_hub_sync_once(void) {
    int status = 0;
    std::string resp;
    esp_err_t err = perform_hub_http(HTTP_METHOD_GET, "/api/device/status", nullptr, 3000, &status, &resp);
    if (err != ESP_OK || status != 200 || resp.empty()) {
        bool was_online = false;
        char url_copy[160] = {};
        if (s_mtx) {
            xSemaphoreTake(s_mtx, portMAX_DELAY);
            was_online = s_hub_online;
            copy_trunc(url_copy, sizeof(url_copy), s_cfg.url);
            s_hub_online = false;
            s_atom_online = false;
            xSemaphoreGive(s_mtx);
        }
        const int64_t now_ms = esp_timer_get_time() / 1000LL;
        if (was_online || s_last_err_log_ms == 0 || (now_ms - s_last_err_log_ms) >= 15000) {
            s_last_err_log_ms = now_ms;
            ESP_LOGW(TAG, "NUC sync failed (%s/api/device/status): err=%s(0x%x) http=%d len=%u",
                     url_copy, esp_err_to_name(err), static_cast<unsigned>(err),
                     status, static_cast<unsigned>(resp.size()));
        }
        return ESP_FAIL;
    }

    cJSON* root = cJSON_Parse(resp.c_str());
    if (!root) return ESP_FAIL;

    bool atom_on = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "atom_online"));
    const cJSON* faces_j = cJSON_GetObjectItemCaseSensitive(root, "enrolled_faces");
    uint16_t faces = cJSON_IsNumber(faces_j) ? static_cast<uint16_t>(faces_j->valueint) : 0;

    // Sync schedule + lockdown from NUC so Xiaozhi AI on M5 always reports accurate hours
    const cJSON* sched_arr = cJSON_GetObjectItemCaseSensitive(root, "schedule");
    const cJSON* lock_j = cJSON_GetObjectItemCaseSensitive(root, "lockdown");
    if (cJSON_IsArray(sched_arr) && cJSON_GetArraySize(sched_arr) == 7 && cJSON_IsBool(lock_j)) {
        DaySchedule synced_days[7]{};
        bool valid = true;
        for (int i = 0; i < 7; ++i) {
            const cJSON* d = cJSON_GetArrayItem(sched_arr, i);
            const cJSON* en = cJSON_GetObjectItemCaseSensitive(d, "enabled");
            const cJSON* op = cJSON_GetObjectItemCaseSensitive(d, "open");
            const cJSON* cl = cJSON_GetObjectItemCaseSensitive(d, "close");
            if (!cJSON_IsBool(en) || !cJSON_IsNumber(op) || !cJSON_IsNumber(cl)) {
                valid = false;
                break;
            }
            synced_days[i].enabled = cJSON_IsTrue(en);
            synced_days[i].open_hhmm = static_cast<uint16_t>(op->valueint);
            synced_days[i].close_hhmm = static_cast<uint16_t>(cl->valueint);
        }
        if (valid) {
            door_config_sync_schedule_from_hub(synced_days, cJSON_IsTrue(lock_j));
        }
    }

    // Check latest door event from Atom / Funnel to notify M5 desk LCD
    const cJSON* seq_j = cJSON_GetObjectItemCaseSensitive(root, "event_seq");
    const cJSON* evt_j = cJSON_GetObjectItemCaseSensitive(root, "last_event");
    int64_t seq = cJSON_IsNumber(seq_j) ? static_cast<int64_t>(seq_j->valuedouble) : 0;

    bool emit_new_evt = false;
    std::string evt_kind;
    std::string evt_actor;
    std::string evt_detail;

    bool became_online = false;
    char url_copy[160] = {};
    if (s_mtx) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        became_online = !s_hub_online;
        copy_trunc(url_copy, sizeof(url_copy), s_cfg.url);
        s_hub_online = true;
        s_atom_online = atom_on;
        s_enrolled_faces = faces;
        s_last_err_log_ms = 0;
        if (s_last_event_seq < 0) {
            // First poll after boot: record baseline seq without replaying stale history
            s_last_event_seq = seq;
        } else if (seq > s_last_event_seq && cJSON_IsObject(evt_j)) {
            s_last_event_seq = seq;
            const cJSON* kj = cJSON_GetObjectItemCaseSensitive(evt_j, "kind");
            const cJSON* aj = cJSON_GetObjectItemCaseSensitive(evt_j, "actor");
            const cJSON* dj = cJSON_GetObjectItemCaseSensitive(evt_j, "detail");
            if (cJSON_IsString(kj) && kj->valuestring) evt_kind = kj->valuestring;
            if (cJSON_IsString(aj) && aj->valuestring) evt_actor = aj->valuestring;
            if (cJSON_IsString(dj) && dj->valuestring) evt_detail = dj->valuestring;
            emit_new_evt = !evt_kind.empty() && evt_kind != "m5_unlock";
        }
        xSemaphoreGive(s_mtx);
    }

    cJSON_Delete(root);

    if (became_online) {
        ESP_LOGI(TAG, "NUC Hub connected (%s): atom=%s faces=%u",
                 url_copy, atom_on ? "online" : "offline", static_cast<unsigned>(faces));
    }

    if (emit_new_evt) {
        if (evt_kind == "face_unlock") {
            board_audio_play_chime(ChimeType::UnlockOk);
            door_config_emit_event(DoorUiEvent::FaceMatched, evt_actor.c_str(), evt_detail.c_str());
        } else if (evt_kind == "face_denied") {
            board_audio_play_chime(ChimeType::AccessDenied);
            door_config_emit_event(DoorUiEvent::FaceDenied, evt_actor.c_str(), evt_detail.c_str());
        } else if (evt_kind == "remote_unlock") {
            board_audio_play_chime(ChimeType::UnlockOk);
            door_config_emit_event(DoorUiEvent::UnlockOk, evt_actor.c_str(), evt_detail.c_str());
        } else if (evt_kind == "bell") {
            board_audio_play_chime(ChimeType::Doorbell);
            door_config_emit_event(DoorUiEvent::DoorbellRung, evt_actor.c_str(), evt_detail.c_str());
        }
    }
    return ESP_OK;
}

esp_err_t nuc_hub_enqueue_desk_unlock(const char* actor) {
    ensure_sync_objects();
    if (!s_unlock_q || s_sync_task == nullptr) {
        return door_desk_unlock(actor);
    }
    UnlockReqMsg msg{};
    copy_trunc(msg.actor, sizeof(msg.actor), (actor && actor[0]) ? actor : "m5_desk");
    return (xQueueSend(s_unlock_q, &msg, 0) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}
