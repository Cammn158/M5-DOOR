#include "nuc_hub_client.h"

#include <cstdio>
#include <cstring>
#include <string>

#include "access_logger.h"
#include "cJSON.h"
#include "door_config.h"
#include "door_schedule.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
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

#if __has_include("contracts/xiaozhi_bridge.h")
#include "contracts/xiaozhi_bridge.h"
#else
#include "xiaozhi_bridge.h"
#endif

#if __has_include("esp_crt_bundle.h")
#include "esp_crt_bundle.h"
#endif

namespace {

constexpr const char* TAG = "nuc_hub_cli";
constexpr const char* NVS_NS_CFG = "door_cfg";
constexpr const char* NVS_KEY_HUB = "hub_v1";
constexpr uint32_t HUB_CFG_MAGIC = 0x4E554348U;
constexpr uint32_t HUB_CFG_VERSION = 1;
constexpr const char* DEFAULT_HUB_TOKEN = "aclab-m5-sync-2026";
constexpr size_t MAX_HTTP_RESP_BYTES = 4096;
constexpr uint32_t SYNC_INTERVAL_MS = 20000;
constexpr int HTTPS_MIN_TIMEOUT_MS = 6000;
constexpr int HTTPS_BG_SYNC_TIMEOUT_MS = 3500;
constexpr int HTTP_MIN_TIMEOUT_MS = 2500;

struct PersistedHubConfig {
    uint32_t magic;
    uint32_t version;
    HubConfig cfg;
};

enum class DeskCmdKind : uint8_t {
    Unlock = 0,
    Lock = 1,
};

struct DeskCmdMsg {
    DeskCmdKind kind;
    char actor[24];
};

struct HttpResponseBuf {
    std::string body;
    size_t limit = MAX_HTTP_RESP_BYTES;
};

// Persistent Keep-Alive HTTP Client wrapper (reuses TCP/TLS socket -> 30-80ms LAN latency!)
struct PersistentHttpClient {
    SemaphoreHandle_t mtx = nullptr;
    esp_http_client_handle_t handle = nullptr;
    HttpResponseBuf resp_buf{};
    std::string last_base_url;
    std::string last_token;

    void ensure_mtx() {
        if (!mtx) mtx = xSemaphoreCreateMutex();
    }

    void reset_locked() {
        if (handle) {
            esp_http_client_cleanup(handle);
            handle = nullptr;
        }
        last_base_url.clear();
        last_token.clear();
    }

    void invalidate(uint32_t wait_ms = 500) {
        ensure_mtx();
        if (mtx && xSemaphoreTake(mtx, pdMS_TO_TICKS(wait_ms)) == pdTRUE) {
            reset_locked();
            xSemaphoreGive(mtx);
        }
    }
};

esp_err_t http_event_cb(esp_http_client_event_t* evt) {
    if (!evt || !evt->user_data) return ESP_OK;
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
        auto* buf = static_cast<HttpResponseBuf*>(evt->user_data);
        if (buf->body.size() < buf->limit) {
            size_t avail = buf->limit - buf->body.size();
            size_t to_copy = std::min(static_cast<size_t>(evt->data_len), avail);
            buf->body.append(static_cast<const char*>(evt->data), to_copy);
        }
    }
    return ESP_OK;
}

PersistentHttpClient s_cmd_http;
PersistentHttpClient s_sync_http;

SemaphoreHandle_t s_mtx = nullptr;
QueueHandle_t s_cmd_q = nullptr;
TaskHandle_t s_cmd_task = nullptr;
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
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
    if (!s_cmd_q) s_cmd_q = xQueueCreate(6, sizeof(DeskCmdMsg));
    s_cmd_http.ensure_mtx();
    s_sync_http.ensure_mtx();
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
    size_t start = 0;
    while (url[start] == ' ' || url[start] == '\t' || url[start] == '\r' || url[start] == '\n') {
        ++start;
    }
    if (start > 0) {
        std::memmove(url, url + start, std::strlen(url + start) + 1);
    }
    size_t len = std::strlen(url);
    while (len > 0 && (url[len - 1] == ' ' || url[len - 1] == '\t' ||
                       url[len - 1] == '\r' || url[len - 1] == '\n' ||
                       url[len - 1] == '/')) {
        url[--len] = '\0';
    }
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
    if (nvs_open(NVS_NS_CFG, NVS_READONLY, &h) != ESP_OK) return ESP_OK;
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
    if (err != ESP_OK) return err;
    PersistedHubConfig blob{};
    blob.magic = HUB_CFG_MAGIC;
    blob.version = HUB_CFG_VERSION;
    blob.cfg = cfg;
    err = nvs_set_blob(h, NVS_KEY_HUB, &blob, sizeof(blob));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t perform_hub_http(PersistentHttpClient& pool,
                           esp_http_client_method_t method,
                           const char* path,
                           const char* json_body,
                           int timeout_ms,
                           int* out_status,
                           std::string* out_resp,
                           size_t resp_limit = MAX_HTTP_RESP_BYTES) {
    if (out_status) *out_status = 0;
    if (out_resp) out_resp->clear();

    HubConfig cfg{};
    if (nuc_hub_get_config(&cfg) != ESP_OK || !cfg.enabled || cfg.url[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }

    char full_url[224] = {};
    std::snprintf(full_url, sizeof(full_url), "%s%s", cfg.url, path);

    const bool is_bg_sync = (&pool == &s_sync_http);
    const bool is_https = (std::strncmp(full_url, "https://", 8) == 0);
    const int min_timeout = is_https ? (is_bg_sync ? HTTPS_BG_SYNC_TIMEOUT_MS : HTTPS_MIN_TIMEOUT_MS)
                                     : HTTP_MIN_TIMEOUT_MS;
    const int eff_timeout = std::max(timeout_ms, min_timeout);

    pool.ensure_mtx();
    if (!pool.mtx) return ESP_ERR_NO_MEM;
    xSemaphoreTake(pool.mtx, portMAX_DELAY);

    if (pool.handle && (pool.last_base_url != cfg.url || pool.last_token != cfg.token)) {
        pool.reset_locked();
    }

    if (!pool.handle) {
        esp_http_client_config_t hcfg{};
        hcfg.url = full_url;
        hcfg.method = method;
        hcfg.timeout_ms = eff_timeout;
        hcfg.buffer_size = 2048;
        hcfg.buffer_size_tx = 1024;
        hcfg.keep_alive_enable = true;
        hcfg.keep_alive_idle = 30;
        hcfg.keep_alive_interval = 5;
        hcfg.keep_alive_count = 3;
        hcfg.event_handler = http_event_cb;
        hcfg.user_data = &pool.resp_buf;
#if __has_include("esp_crt_bundle.h")
        if (is_https) {
            hcfg.crt_bundle_attach = esp_crt_bundle_attach;
        }
#endif
        pool.handle = esp_http_client_init(&hcfg);
        if (!pool.handle) {
            xSemaphoreGive(pool.mtx);
            return ESP_ERR_NO_MEM;
        }
        pool.last_base_url = cfg.url;
        pool.last_token = cfg.token;
    } else {
        esp_http_client_set_url(pool.handle, full_url);
        esp_http_client_set_method(pool.handle, method);
        esp_http_client_set_timeout_ms(pool.handle, eff_timeout);
    }

    if (cfg.token[0] != '\0') {
        esp_http_client_set_header(pool.handle, "X-Device-Token", cfg.token);
    }
    if (json_body != nullptr) {
        esp_http_client_set_header(pool.handle, "Content-Type", "application/json");
        esp_http_client_set_post_field(pool.handle, json_body, static_cast<int>(std::strlen(json_body)));
    } else {
        esp_http_client_set_post_field(pool.handle, nullptr, 0);
        // The client keeps this one from an earlier POST; the hub would then wait for a body that never comes.
        esp_http_client_delete_header(pool.handle, "Content-Length");
    }

    pool.resp_buf.limit = resp_limit;
    if (out_resp) pool.resp_buf.body.swap(*out_resp);  // use the caller's memory: it may be large
    pool.resp_buf.body.clear();
    const int64_t asked_us = esp_timer_get_time();
    esp_err_t err = esp_http_client_perform(pool.handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Hub connection failed after %d ms: %s", static_cast<int>((esp_timer_get_time() - asked_us) / 1000),
                 esp_err_to_name(err));
    }
    if (err != ESP_OK && !(is_bg_sync && xiaozhi_is_session_busy())) {
        // Stale keep-alive socket? Reset and retry once immediately (abort if Xiaozhi woke up)
        pool.reset_locked();
        esp_http_client_config_t hcfg{};
        hcfg.url = full_url;
        hcfg.method = method;
        hcfg.timeout_ms = eff_timeout;
        hcfg.buffer_size = 2048;
        hcfg.buffer_size_tx = 1024;
        hcfg.keep_alive_enable = true;
        hcfg.keep_alive_idle = 30;
        hcfg.keep_alive_interval = 5;
        hcfg.keep_alive_count = 3;
        hcfg.event_handler = http_event_cb;
        hcfg.user_data = &pool.resp_buf;
#if __has_include("esp_crt_bundle.h")
        if (is_https) hcfg.crt_bundle_attach = esp_crt_bundle_attach;
#endif
        pool.handle = esp_http_client_init(&hcfg);
        if (pool.handle) {
            pool.last_base_url = cfg.url;
            pool.last_token = cfg.token;
            if (cfg.token[0] != '\0') esp_http_client_set_header(pool.handle, "X-Device-Token", cfg.token);
            if (json_body != nullptr) {
                esp_http_client_set_header(pool.handle, "Content-Type", "application/json");
                esp_http_client_set_post_field(pool.handle, json_body, static_cast<int>(std::strlen(json_body)));
            }
            pool.resp_buf.body.clear();
            err = esp_http_client_perform(pool.handle);
        }
    }

    int status = (err == ESP_OK && pool.handle) ? esp_http_client_get_status_code(pool.handle) : 0;
    if (err != ESP_OK) {
        pool.reset_locked();
    }
    if (out_status) *out_status = status;
    if (out_resp) out_resp->swap(pool.resp_buf.body);
    xSemaphoreGive(pool.mtx);
    return err;
}

// Dedicated high-priority task ONLY for door unlock/lock commands (zero polling blocking!)
void nuc_cmd_task_fn(void* /*arg*/) {
    ESP_LOGI(TAG, "NUC Hub dedicated command task started (priority 5)");
    while (s_running) {
        DeskCmdMsg msg{};
        if (s_cmd_q && xQueueReceive(s_cmd_q, &msg, pdMS_TO_TICKS(200)) == pdTRUE) {
            const char* who = msg.actor[0] ? msg.actor : "panel_4b";
            if (msg.kind == DeskCmdKind::Unlock) {
                door_desk_unlock(who);
            } else {
                door_lock_now(who, "Manual panel lock");
            }
        }
    }
    s_cmd_task = nullptr;
    vTaskDelete(nullptr);
}

void nuc_sync_task_fn(void* /*arg*/) {
    ESP_LOGI(TAG, "NUC Hub status sync task started");
    int64_t last_poll_ms = 0;
    UBaseType_t stack_left = UINT32_MAX;
    while (s_running) {
        vTaskDelay(pdMS_TO_TICKS(100));
        if (!nuc_hub_is_enabled()) continue;
        if (nuc_hub_intercom_is_active()) continue;
        if (!s_force_sync_now && xiaozhi_is_session_busy()) continue;

        const int64_t now_ms = esp_timer_get_time() / 1000LL;
        if (s_force_sync_now || last_poll_ms == 0 ||
            (now_ms - last_poll_ms) >= static_cast<int64_t>(SYNC_INTERVAL_MS)) {
            s_force_sync_now = false;
            nuc_hub_sync_once();
            if (const UBaseType_t left = uxTaskGetStackHighWaterMark(nullptr); left < stack_left) {
                stack_left = left;
                ESP_LOGI(TAG, "nuc_sync stack: %u bytes never used", static_cast<unsigned>(left));
            }
            last_poll_ms = esp_timer_get_time() / 1000LL;
        }
    }
    s_sync_task = nullptr;
    vTaskDelete(nullptr);
}

void start_tasks_if_needed(void) {
    s_running = true;
    if (s_cmd_task == nullptr) {
        xTaskCreatePinnedToCore(nuc_cmd_task_fn, "nuc_cmd", 6144, nullptr, 5, &s_cmd_task, 0);
    }
    if (s_sync_task == nullptr) {
        xTaskCreatePinnedToCore(nuc_sync_task_fn, "nuc_sync", 8192, nullptr, 3, &s_sync_task, 0);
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
    xSemaphoreGive(s_mtx);

    if (start_sync_task) {
        start_tasks_if_needed();
    }
    return ESP_OK;
}

void nuc_hub_deinit(void) {
    s_running = false;
    s_cmd_http.invalidate();
    s_sync_http.invalidate();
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
    if (err == ESP_OK) {
        s_cfg = next;
        s_hub_online = false;
        s_atom_online = false;
        s_last_event_seq = -1;
        s_last_err_log_ms = 0;
    }
    xSemaphoreGive(s_mtx);
    s_cmd_http.invalidate();
    s_sync_http.invalidate();
    if (err == ESP_OK && next.enabled) {
        s_force_sync_now = true;
        start_tasks_if_needed();
    }
    return err;
}

esp_err_t nuc_hub_unlock(const char* actor, uint32_t pulse_ms) {
    cJSON* req = cJSON_CreateObject();
    if (!req) return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(req, "actor", (actor && actor[0]) ? actor : "panel_4b");
    cJSON_AddNumberToObject(req, "pulse_ms", static_cast<double>(pulse_ms));
    char* body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!body) return ESP_ERR_NO_MEM;

    int status = 0;
    std::string resp;
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = perform_hub_http(s_cmd_http, HTTP_METHOD_POST, "/api/device/unlock", body, 2500, &status, &resp);
    int64_t dt_ms = (esp_timer_get_time() - t0) / 1000LL;
    cJSON_free(body);

    if (err != ESP_OK || status < 200 || status >= 300) {
        ESP_LOGW(TAG, "NUC unlock failed in %lldms: err=%d http=%d", dt_ms, err, status);
        return (status == 503) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    ESP_LOGI(TAG, "NUC unlock OK in %lld ms", dt_ms);

    if (!resp.empty()) {
        cJSON* parsed = cJSON_Parse(resp.c_str());
        if (parsed) {
            bool ok = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(parsed, "ok"));
            cJSON_Delete(parsed);
            if (!ok) return ESP_FAIL;
        }
    }
    return ESP_OK;
}

esp_err_t nuc_hub_lock(void) {
    int status = 0;
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = perform_hub_http(s_cmd_http, HTTP_METHOD_POST, "/api/device/lock", "{}", 2000, &status, nullptr);
    int64_t dt_ms = (esp_timer_get_time() - t0) / 1000LL;
    ESP_LOGI(TAG, "NUC lock status=%d in %lld ms", status, dt_ms);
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
    esp_err_t err = perform_hub_http(s_cmd_http, HTTP_METHOD_POST, "/api/device/schedule", body, 2000, &status, nullptr);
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
    esp_err_t err = perform_hub_http(s_cmd_http, HTTP_METHOD_POST, "/api/device/relay", body, 2000, &status, nullptr);
    cJSON_free(body);
    return (err == ESP_OK && status >= 200 && status < 300) ? ESP_OK : ESP_FAIL;
}

esp_err_t nuc_hub_sync_once(void) {
    int status = 0;
    std::string resp;
    esp_err_t err = perform_hub_http(s_sync_http, HTTP_METHOD_GET, "/api/device/status", nullptr, 3000, &status, &resp);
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
            ESP_LOGW(TAG, "NUC sync failed (%s/api/device/status): err=%s http=%d",
                     url_copy, esp_err_to_name(err), status);
        }
        return ESP_FAIL;
    }

    cJSON* root = cJSON_Parse(resp.c_str());
    if (!root) return ESP_FAIL;

    bool atom_on = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "atom_online"));
    const cJSON* faces_j = cJSON_GetObjectItemCaseSensitive(root, "enrolled_faces");
    uint16_t faces = cJSON_IsNumber(faces_j) ? static_cast<uint16_t>(faces_j->valueint) : 0;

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

    const cJSON* seq_j = cJSON_GetObjectItemCaseSensitive(root, "event_seq");
    const cJSON* evt_j = cJSON_GetObjectItemCaseSensitive(root, "last_event");
    int64_t seq = cJSON_IsNumber(seq_j) ? static_cast<int64_t>(seq_j->valuedouble) : 0;

    bool emit_new_evt = false;
    std::string evt_kind, evt_actor, evt_detail;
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
            const bool quiet = door_is_quiet_mode();
            if (!quiet) {
                board_audio_play_chime(ChimeType::Doorbell);
            }
            door_config_emit_event(DoorUiEvent::DoorbellRung, evt_actor.c_str(), evt_detail.c_str());
            // Play visitor's recorded voice clip from AtomS3R outside door if available (muted in Focus Mode)
            HubConfig hcfg{};
            if (!quiet && nuc_hub_get_config(&hcfg) == ESP_OK && hcfg.enabled && hcfg.url[0]) {
                char pcm_url[224];
                std::snprintf(pcm_url, sizeof(pcm_url), "%s/api/device/doorbell.pcm", hcfg.url);
                esp_http_client_config_t pcfg{};
                pcfg.url = pcm_url;
                pcfg.timeout_ms = 4000;
                pcfg.buffer_size = 2048;
#if __has_include("esp_crt_bundle.h")
                if (std::strncmp(pcm_url, "https://", 8) == 0) pcfg.crt_bundle_attach = esp_crt_bundle_attach;
#endif
                esp_http_client_handle_t cli = esp_http_client_init(&pcfg);
                if (cli) {
                    if (hcfg.token[0]) esp_http_client_set_header(cli, "X-Device-Token", hcfg.token);
                    if (esp_http_client_open(cli, 0) == ESP_OK) {
                        esp_http_client_fetch_headers(cli);
                        if (esp_http_client_get_status_code(cli) == 200) {
                            int16_t pcm_buf[512];
                            int r = 0;
                            while ((r = esp_http_client_read(cli, reinterpret_cast<char*>(pcm_buf), sizeof(pcm_buf))) > 1) {
                                board_audio_write_pcm(pcm_buf, static_cast<size_t>(r / 2), 100);
                            }
                        }
                        esp_http_client_close(cli);
                    }
                    esp_http_client_cleanup(cli);
                }
            }
        }
    }
    return ESP_OK;
}

int nuc_hub_request(const char* path, const char* json_body, int timeout_ms, std::string* resp, size_t resp_limit) {
    if (nuc_hub_intercom_is_active()) return 0;  // it needs the RAM of this connection
    int status = 0;
    perform_hub_http(s_sync_http, json_body ? HTTP_METHOD_POST : HTTP_METHOD_GET, path, json_body, timeout_ms, &status,
                     resp, resp_limit);
    return status;
}

void nuc_hub_request_sync_now(void) {
    s_force_sync_now = true;
}

void nuc_hub_release_sync_socket(void) {
    s_sync_http.invalidate(40);
}

esp_err_t nuc_hub_enqueue_desk_unlock(const char* actor) {
    ensure_sync_objects();
    start_tasks_if_needed();
    if (!s_cmd_q) return door_desk_unlock(actor);
    DeskCmdMsg msg{};
    msg.kind = DeskCmdKind::Unlock;
    copy_trunc(msg.actor, sizeof(msg.actor), (actor && actor[0]) ? actor : "panel_4b");
    return (xQueueSend(s_cmd_q, &msg, 0) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t nuc_hub_enqueue_desk_lock(const char* actor) {
    ensure_sync_objects();
    start_tasks_if_needed();
    if (!s_cmd_q) return door_lock_now(actor, "Manual lock");
    DeskCmdMsg msg{};
    msg.kind = DeskCmdKind::Lock;
    copy_trunc(msg.actor, sizeof(msg.actor), (actor && actor[0]) ? actor : "panel_4b");
    return (xQueueSend(s_cmd_q, &msg, 0) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

// ---- 2-Way Intercom (Waveshare 4B <-> NUC Hub /ws/intercom <-> AtomS3R outside door) ----
namespace {
SemaphoreHandle_t s_ic_mtx = nullptr;
esp_websocket_client_handle_t s_ic_ws = nullptr;
TaskHandle_t s_ic_tx_task = nullptr;
volatile bool s_ic_active = false;
volatile bool s_ic_connected = false;

void ensure_ic_mtx(void) {
    if (!s_ic_mtx) s_ic_mtx = xSemaphoreCreateMutex();
}

void destroy_ic_ws_if_any(void) {
    ensure_ic_mtx();
    esp_websocket_client_handle_t ws = nullptr;
    if (s_ic_mtx && xSemaphoreTake(s_ic_mtx, pdMS_TO_TICKS(500)) == pdTRUE) {
        ws = s_ic_ws;
        s_ic_ws = nullptr;
        xSemaphoreGive(s_ic_mtx);
    }
    if (ws) {
        esp_websocket_client_stop(ws);
        esp_websocket_client_destroy(ws);
    }
}

void intercom_ws_event_cb(void* /*arg*/, esp_event_base_t /*base*/, int32_t event_id, void* event_data) {
    auto* data = static_cast<esp_websocket_event_data_t*>(event_data);
    if (event_id == WEBSOCKET_EVENT_CONNECTED) {
        s_ic_connected = true;
        ESP_LOGI(TAG, "2-way Intercom WS connected");
    } else if (event_id == WEBSOCKET_EVENT_DATA && data && data->op_code == 0x02 && data->data_len >= 2) {
        if (s_ic_active) {
            board_audio_write_pcm(reinterpret_cast<const int16_t*>(data->data_ptr),
                                  static_cast<size_t>(data->data_len / 2), 30);
        }
    } else if (event_id == WEBSOCKET_EVENT_ERROR) {
        ESP_LOGW(TAG, "2-way Intercom WS error (http_status=%d)",
                 data ? data->error_handle.esp_ws_handshake_status_code : -1);
    } else if (event_id == WEBSOCKET_EVENT_DISCONNECTED || event_id == WEBSOCKET_EVENT_CLOSED) {
        ESP_LOGW(TAG, "2-way Intercom WS closed/disconnected");
        s_ic_connected = false;
        s_ic_active = false;
    }
}

void intercom_tx_task_fn(void* /*arg*/) {
    constexpr size_t kPcmSamples = 640;  // 40ms @ 16kHz mono
    auto* pcm = static_cast<int16_t*>(
        heap_caps_malloc(kPcmSamples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!pcm) {
        pcm = static_cast<int16_t*>(malloc(kPcmSamples * sizeof(int16_t)));
    }
    if (!pcm) {
        ESP_LOGE(TAG, "Intercom PCM buffer alloc failed");
        s_ic_active = false;
    }

    const int64_t connect_deadline_us = esp_timer_get_time() + 6000000LL;
    while (s_ic_active) {
        if (!s_ic_connected) {
            if (esp_timer_get_time() >= connect_deadline_us) {
                ESP_LOGW(TAG, "2-way Intercom WS connect timeout");
                s_ic_active = false;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(25));
            continue;
        }
        size_t got = 0;
        if (board_audio_read_pcm(pcm, kPcmSamples, &got, 80) == ESP_OK && got > 0) {
            esp_websocket_client_handle_t ws = s_ic_ws;
            if (s_ic_active && s_ic_connected && ws && esp_websocket_client_is_connected(ws)) {
                esp_websocket_client_send_bin(ws, reinterpret_cast<const char*>(pcm),
                                              static_cast<int>(got * sizeof(int16_t)), pdMS_TO_TICKS(100));
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(15));
        }
    }

    if (pcm) free(pcm);
    s_ic_connected = false;
    destroy_ic_ws_if_any();
    board_audio_flush_playback();
    xiaozhi_set_mic_paused(false);
    s_ic_tx_task = nullptr;
    ESP_LOGI(TAG, "2-way Intercom stopped & cleaned up");
    vTaskDelete(nullptr);
}
}  // namespace

esp_err_t nuc_hub_intercom_start(void) {
    ensure_ic_mtx();
    if (s_ic_active || s_ic_tx_task != nullptr) return ESP_OK;

    HubConfig cfg{};
    if (nuc_hub_get_config(&cfg) != ESP_OK || !cfg.enabled || cfg.url[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }
    sanitize_hub_url(cfg.url);

    char ws_url[320] = {};
    if (std::strncmp(cfg.url, "https://", 8) == 0) {
        std::snprintf(ws_url, sizeof(ws_url), "wss://%s/ws/intercom?token=%s", cfg.url + 8, cfg.token);
    } else if (std::strncmp(cfg.url, "http://", 7) == 0) {
        std::snprintf(ws_url, sizeof(ws_url), "ws://%s/ws/intercom?token=%s", cfg.url + 7, cfg.token);
    } else {
        std::snprintf(ws_url, sizeof(ws_url), "ws://%s/ws/intercom?token=%s", cfg.url, cfg.token);
    }

    esp_websocket_client_config_t wcfg = {};
    wcfg.uri = ws_url;
    wcfg.buffer_size = 2048;
    wcfg.task_stack = 6144;
    wcfg.network_timeout_ms = 5000;
    wcfg.disable_auto_reconnect = true;
#if __has_include("esp_crt_bundle.h")
    if (std::strncmp(ws_url, "wss://", 6) == 0) wcfg.crt_bundle_attach = esp_crt_bundle_attach;
#endif

    // Release idle keep-alive TLS socket from nuc_sync so wss:// intercom has maximum RAM headroom
    s_sync_http.invalidate();

    destroy_ic_ws_if_any();
    esp_websocket_client_handle_t ws = esp_websocket_client_init(&wcfg);
    if (!ws) return ESP_ERR_NO_MEM;
    if (s_ic_mtx && xSemaphoreTake(s_ic_mtx, pdMS_TO_TICKS(500)) == pdTRUE) {
        s_ic_ws = ws;
        xSemaphoreGive(s_ic_mtx);
    } else {
        esp_websocket_client_destroy(ws);
        return ESP_ERR_TIMEOUT;
    }

    esp_websocket_register_events(ws, WEBSOCKET_EVENT_ANY, intercom_ws_event_cb, nullptr);
    xiaozhi_set_mic_paused(true);
    s_ic_connected = false;
    s_ic_active = true;
    esp_err_t err = esp_websocket_client_start(ws);
    if (err != ESP_OK) {
        s_ic_active = false;
        s_ic_connected = false;
        xiaozhi_set_mic_paused(false);
        destroy_ic_ws_if_any();
        return err;
    }
    // 8KB PSRAM stack gives generous headroom for mbedtls_ssl_write over wss:// with zero internal RAM cost
    if (xTaskCreatePinnedToCoreWithCaps(intercom_tx_task_fn, "ic_tx", 8192, nullptr, 4, &s_ic_tx_task, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_ic_active = false;
        s_ic_connected = false;
        xiaozhi_set_mic_paused(false);
        destroy_ic_ws_if_any();
        return ESP_ERR_NO_MEM;
    }
    board_audio_play_chime(ChimeType::TouchHold);
    ESP_LOGI(TAG, "2-way Intercom started -> %s (free internal=%u B, psram=%u B)",
             ws_url,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    return ESP_OK;
}

void nuc_hub_intercom_stop(void) {
    s_ic_active = false;
    s_ic_connected = false;
    // Wait briefly for intercom_tx_task_fn to exit and clean up WS + audio; fallback if no task
    for (int i = 0; i < 15 && s_ic_tx_task != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (s_ic_tx_task == nullptr) {
        destroy_ic_ws_if_any();
        board_audio_flush_playback();
        xiaozhi_set_mic_paused(false);
    }
}

bool nuc_hub_intercom_is_active(void) { return s_ic_active; }

void nuc_hub_intercom_toggle(void) {
    if (s_ic_active) nuc_hub_intercom_stop();
    else nuc_hub_intercom_start();
}
