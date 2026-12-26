#include "access_logger.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include "cJSON.h"
#include "door_schedule.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#if __has_include("contracts/board_hal.h")
#include "contracts/board_hal.h"
#else
#include "board_hal.h"
#endif

namespace {

constexpr const char* TAG = "access_log";
constexpr const char* DEFAULT_LOG_PATH = "/data/access_log.jsonl";

SemaphoreHandle_t s_mutex = nullptr;
TaskHandle_t s_flush_task = nullptr;
EXT_RAM_BSS_ATTR AccessLogEntry s_ring[LOG_MAX_ENTRIES];
size_t s_head = 0;
size_t s_count = 0;
std::string s_log_path = DEFAULT_LOG_PATH;
std::atomic<bool> s_dirty{false};

void ensure_mutex(void) {
    if (s_mutex == nullptr) {
        s_mutex = xSemaphoreCreateMutex();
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

void push_entry_locked(const AccessLogEntry& entry) {
    size_t idx = (s_head + s_count) % LOG_MAX_ENTRIES;
    if (s_count == LOG_MAX_ENTRIES) {
        s_ring[s_head] = entry;
        s_head = (s_head + 1) % LOG_MAX_ENTRIES;
    } else {
        s_ring[idx] = entry;
        ++s_count;
    }
}

void extract_json_str(cJSON* obj, const char* key, char* dst, size_t dst_size) {
    cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(item) && item->valuestring != nullptr) {
        copy_trunc(dst, dst_size, item->valuestring);
    } else if (dst && dst_size > 0) {
        dst[0] = '\0';
    }
}

void load_from_file_locked(void) {
    s_head = 0;
    s_count = 0;
    std::FILE* fp = std::fopen(s_log_path.c_str(), "r");
    if (!fp) return;
    char line[512];
    while (std::fgets(line, sizeof(line), fp) != nullptr) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len == 0) continue;
        cJSON* obj = cJSON_Parse(line);
        if (!obj) continue;
        AccessLogEntry entry{};
        extract_json_str(obj, "ts", entry.ts, sizeof(entry.ts));
        extract_json_str(obj, "actor", entry.actor, sizeof(entry.actor));
        extract_json_str(obj, "method", entry.method, sizeof(entry.method));
        extract_json_str(obj, "result", entry.result, sizeof(entry.result));
        extract_json_str(obj, "detail", entry.detail, sizeof(entry.detail));
        cJSON_Delete(obj);
        push_entry_locked(entry);
    }
    std::fclose(fp);
}

void persist_snapshot_async(void) {
    // Copy ring under short lock so flash I/O never blocks unlock/HTTP callers
    EXT_RAM_BSS_ATTR static AccessLogEntry snap[LOG_MAX_ENTRIES];
    size_t count = 0;
    std::string path;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    count = s_count;
    path = s_log_path;
    for (size_t i = 0; i < count; ++i) {
        snap[i] = s_ring[(s_head + i) % LOG_MAX_ENTRIES];
    }
    xSemaphoreGive(s_mutex);

    std::string tmp_path = path + ".tmp";
    std::FILE* fp = std::fopen(tmp_path.c_str(), "w");
    bool using_tmp = (fp != nullptr);
    if (!fp) fp = std::fopen(path.c_str(), "w");
    if (!fp) return;

    for (size_t i = 0; i < count; ++i) {
        cJSON* obj = cJSON_CreateObject();
        if (!obj) continue;
        cJSON_AddStringToObject(obj, "ts", snap[i].ts);
        cJSON_AddStringToObject(obj, "actor", snap[i].actor);
        cJSON_AddStringToObject(obj, "method", snap[i].method);
        cJSON_AddStringToObject(obj, "result", snap[i].result);
        cJSON_AddStringToObject(obj, "detail", snap[i].detail);
        char* json_str = cJSON_PrintUnformatted(obj);
        cJSON_Delete(obj);
        if (json_str) {
            std::fputs(json_str, fp);
            std::fputc('\n', fp);
            cJSON_free(json_str);
        }
    }
    std::fflush(fp);
    std::fclose(fp);

    if (using_tmp) {
        std::remove(path.c_str());
        std::rename(tmp_path.c_str(), path.c_str());
    }
}

void log_flush_task_fn(void* /*arg*/) {
    while (true) {
        if (s_dirty.exchange(false)) {
            vTaskDelay(pdMS_TO_TICKS(500));  // Coalesce burst writes
            s_dirty.store(false);
            persist_snapshot_async();
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

void append_csv_field(std::string& out, const char* field) {
    const char* s = field ? field : "";
    bool needs_quote = false;
    for (const char* p = s; *p != '\0'; ++p) {
        if (*p == ',' || *p == '"' || *p == '\n' || *p == '\r') {
            needs_quote = true;
            break;
        }
    }
    if (!needs_quote) {
        out.append(s);
        return;
    }
    out.push_back('"');
    for (const char* p = s; *p != '\0'; ++p) {
        if (*p == '"') out.push_back('"');
        out.push_back(*p);
    }
    out.push_back('"');
}

}  // namespace

void access_logger_set_storage_path(const char* path) {
    ensure_mutex();
    if (!s_mutex || !path || path[0] == '\0') return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_log_path = path;
    xSemaphoreGive(s_mutex);
}

esp_err_t access_logger_init(void) {
    ensure_mutex();
    if (!s_mutex) return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    load_from_file_locked();
    xSemaphoreGive(s_mutex);
    if (!s_flush_task) {
        xTaskCreatePinnedToCore(log_flush_task_fn, "log_flush", 4096, nullptr, 2, &s_flush_task, 0);
    }
    ESP_LOGI(TAG, "Loaded %u access log entries (async flash flush enabled)", static_cast<unsigned>(s_count));
    return ESP_OK;
}

void access_logger_log(const char* actor,
                       const char* method,
                       const char* result,
                       const char* detail) {
    ensure_mutex();
    if (!s_mutex) return;

    AccessLogEntry entry{};
    struct tm now_tm {};
    if (board_rtc_get(&now_tm) == ESP_OK) {
        door_schedule_format_log_ts(&now_tm, entry.ts, sizeof(entry.ts));
    } else {
        copy_trunc(entry.ts, sizeof(entry.ts), "1970-01-01 00:00:00");
    }
    copy_trunc(entry.actor, sizeof(entry.actor), actor ? actor : "");
    copy_trunc(entry.method, sizeof(entry.method), method ? method : "");
    copy_trunc(entry.result, sizeof(entry.result), result ? result : "");
    copy_trunc(entry.detail, sizeof(entry.detail), detail ? detail : "");

    // Instant RAM update — flash write happens asynchronously!
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    push_entry_locked(entry);
    xSemaphoreGive(s_mutex);
    s_dirty.store(true);
}

size_t door_logs_get(AccessLogEntry* out_entries, size_t max_entries) {
    if (!out_entries || max_entries == 0) return 0;
    ensure_mutex();
    if (!s_mutex) return 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    size_t n = (s_count < max_entries) ? s_count : max_entries;
    for (size_t i = 0; i < n; ++i) {
        out_entries[i] = s_ring[(s_head + i) % LOG_MAX_ENTRIES];
    }
    xSemaphoreGive(s_mutex);
    return n;
}

size_t door_logs_get_recent(AccessLogEntry* out_entries, size_t max_entries) {
    if (!out_entries || max_entries == 0) return 0;
    ensure_mutex();
    if (!s_mutex) return 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    size_t n = (s_count < max_entries) ? s_count : max_entries;
    for (size_t i = 0; i < n; ++i) {
        size_t idx = (s_head + s_count - 1 - i) % LOG_MAX_ENTRIES;
        out_entries[i] = s_ring[idx];
    }
    xSemaphoreGive(s_mutex);
    return n;
}

esp_err_t door_logs_export_csv(char* out_buf, size_t buf_size, size_t* out_len) {
    ensure_mutex();
    if (!s_mutex) return ESP_ERR_NO_MEM;
    std::string csv;
    csv.reserve(2048);
    csv.append("ts,actor,method,result,detail\n");
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (size_t i = 0; i < s_count; ++i) {
        const AccessLogEntry& e = s_ring[(s_head + i) % LOG_MAX_ENTRIES];
        append_csv_field(csv, e.ts); csv.push_back(',');
        append_csv_field(csv, e.actor); csv.push_back(',');
        append_csv_field(csv, e.method); csv.push_back(',');
        append_csv_field(csv, e.result); csv.push_back(',');
        append_csv_field(csv, e.detail); csv.push_back('\n');
    }
    xSemaphoreGive(s_mutex);
    if (out_len) *out_len = csv.size();
    if (!out_buf || buf_size == 0) return out_len ? ESP_ERR_INVALID_SIZE : ESP_ERR_INVALID_ARG;
    if (csv.size() + 1 > buf_size) return ESP_ERR_INVALID_SIZE;
    std::memcpy(out_buf, csv.data(), csv.size() + 1);
    return ESP_OK;
}

esp_err_t door_logs_clear(void) {
    ensure_mutex();
    if (!s_mutex) return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_head = 0;
    s_count = 0;
    std::memset(s_ring, 0, sizeof(s_ring));
    xSemaphoreGive(s_mutex);
    s_dirty.store(true);
    return ESP_OK;
}
