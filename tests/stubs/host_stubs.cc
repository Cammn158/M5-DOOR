#include "host_stubs.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "esp_crt_bundle.h"
#include "esp_err.h"
#include "esp_http_client.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "nvs_flash.h"

namespace {

struct HostTaskExitSignal {};

// ---- Fake Clock & Timers ----
struct HostTimer {
    esp_timer_cb_t cb = nullptr;
    void* arg = nullptr;
    bool active = false;
    int64_t deadline_us = 0;
};

std::mutex g_timer_mutex;
int64_t g_now_us = 1000000LL;  // Start at 1s monotonic
std::vector<HostTimer*> g_timers;

// ---- Random ----
std::mutex g_rng_mutex;
uint64_t g_rng_state = 0x9E3779B97F4A7C15ULL;

// ---- NVS ----
std::mutex g_nvs_mutex;
std::map<std::string, std::map<std::string, std::vector<uint8_t>>> g_nvs_store;
struct NvsHandleObj {
    std::string ns;
    nvs_open_mode_t mode;
};
uint32_t g_next_nvs_handle = 1;
std::map<uint32_t, NvsHandleObj> g_nvs_handles;

// ---- FreeRTOS Tasks / Queues ----
struct HostTaskObj {
    std::mutex mu;
    std::condition_variable cv;
    uint32_t notify_value = 0;
    bool notified = false;
    std::thread th;
    bool finished = false;
};

struct HostQueueObj {
    std::mutex mu;
    std::condition_variable cv;
    size_t capacity = 1;
    size_t item_size = 1;
    std::deque<std::vector<uint8_t>> items;
};

std::mutex g_tasks_mutex;
std::vector<std::shared_ptr<HostTaskObj>> g_tasks;
std::atomic<bool> g_shutting_down{false};
thread_local std::shared_ptr<HostTaskObj> t_self_task;

// ---- Board HAL State ----
std::mutex g_board_mutex;
struct tm g_rtc_tm = []() {
    struct tm t{};
    t.tm_year = 2026 - 1900;
    t.tm_mon = 11;
    t.tm_mday = 23;
    t.tm_wday = 3;  // Wednesday
    t.tm_hour = 10;
    t.tm_min = 0;
    t.tm_sec = 0;
    return t;
}();
bool g_rtc_valid = true;

int g_relay_gpio = 32;
uint8_t g_relay_active_level = 1;
bool g_relay_energized = false;
uint32_t g_relay_on_count = 0;
uint32_t g_relay_off_count = 0;
uint32_t g_relay_safe_init_count = 0;

AudioMode g_audio_mode = AudioMode::Idle;
uint8_t g_audio_volume = 80;
uint8_t g_lcd_brightness = 80;
std::vector<ChimeType> g_audio_chimes;

// ---- Grove UART ----
std::mutex g_uart_mutex;
std::condition_variable g_uart_cv;
std::deque<std::string> g_uart_rx_lines;
std::vector<std::string> g_uart_tx_lines;
std::function<void(const std::string&)> g_uart_tx_hook;

// ---- HTTP Mock ----
std::mutex g_http_mutex;
std::function<HostHttpMockReply(const HostHttpCall&)> g_http_handler;
std::vector<HostHttpCall> g_http_calls;

// ---- WebSocket Mock ----
std::mutex g_ws_mutex;
struct WsClientObj {
    std::string uri;
    esp_event_handler_t handler = nullptr;
    void* handler_arg = nullptr;
    bool started = false;
    bool connected = false;
};
WsClientObj* g_active_ws = nullptr;
std::vector<HostWsSentFrame> g_ws_sent;

void fire_due_timers(void) {
    while (true) {
        esp_timer_cb_t cb = nullptr;
        void* arg = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_timer_mutex);
            for (HostTimer* t : g_timers) {
                if (t && t->active && t->deadline_us <= g_now_us) {
                    t->active = false;
                    cb = t->cb;
                    arg = t->arg;
                    break;
                }
            }
        }
        if (!cb) {
            break;
        }
        cb(arg);
    }
}

void wake_all_waiters(void) {
    {
        std::lock_guard<std::mutex> lk(g_tasks_mutex);
        for (auto& t : g_tasks) {
            if (t) {
                std::lock_guard<std::mutex> tlk(t->mu);
                t->cv.notify_all();
            }
        }
    }
    g_uart_cv.notify_all();
}

}  // namespace

// ============================================================================
// C++ Host Test Control API (host_stubs.h)
// ============================================================================

void host_stub_shutdown_tasks(void) {
    g_shutting_down.store(true);
    wake_all_waiters();

    std::vector<std::shared_ptr<HostTaskObj>> tasks_copy;
    {
        std::lock_guard<std::mutex> lk(g_tasks_mutex);
        tasks_copy = g_tasks;
        g_tasks.clear();
    }
    for (auto& t : tasks_copy) {
        if (t && t->th.joinable()) {
            t->th.join();
        }
    }
    g_shutting_down.store(false);
}

void host_stub_reset_all(void) {
    host_stub_shutdown_tasks();

    {
        std::lock_guard<std::mutex> lk(g_timer_mutex);
        g_now_us = 1000000LL;
        for (HostTimer* t : g_timers) {
            if (t) {
                t->active = false;
                t->deadline_us = 0;
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_rng_mutex);
        g_rng_state = 0x9E3779B97F4A7C15ULL;
    }
    {
        std::lock_guard<std::mutex> lk(g_nvs_mutex);
        g_nvs_store.clear();
        g_nvs_handles.clear();
        g_next_nvs_handle = 1;
    }
    {
        std::lock_guard<std::mutex> lk(g_board_mutex);
        g_rtc_tm = tm{};
        g_rtc_tm.tm_year = 2026 - 1900;
        g_rtc_tm.tm_mon = 11;
        g_rtc_tm.tm_mday = 23;
        g_rtc_tm.tm_wday = 3;  // Wed
        g_rtc_tm.tm_hour = 10;
        g_rtc_tm.tm_min = 0;
        g_rtc_tm.tm_sec = 0;
        g_rtc_valid = true;

        g_relay_gpio = 32;
        g_relay_active_level = 1;
        g_relay_energized = false;
        g_relay_on_count = 0;
        g_relay_off_count = 0;
        g_relay_safe_init_count = 0;

        g_audio_mode = AudioMode::Idle;
        g_audio_volume = 80;
        g_lcd_brightness = 80;
        g_audio_chimes.clear();
    }
    {
        std::lock_guard<std::mutex> lk(g_uart_mutex);
        g_uart_rx_lines.clear();
        g_uart_tx_lines.clear();
        g_uart_tx_hook = nullptr;
    }
    {
        std::lock_guard<std::mutex> lk(g_http_mutex);
        g_http_handler = nullptr;
        g_http_calls.clear();
    }
    {
        std::lock_guard<std::mutex> lk(g_ws_mutex);
        g_active_ws = nullptr;
        g_ws_sent.clear();
    }
}

void host_stub_set_time_us(int64_t now_us) {
    {
        std::lock_guard<std::mutex> lk(g_timer_mutex);
        g_now_us = now_us;
    }
    fire_due_timers();
}

void host_stub_advance_time_us(int64_t delta_us) {
    {
        std::lock_guard<std::mutex> lk(g_timer_mutex);
        g_now_us += delta_us;
    }
    fire_due_timers();
}

void host_stub_advance_time_ms(int64_t delta_ms) {
    host_stub_advance_time_us(delta_ms * 1000LL);
}

void host_stub_advance_time_sec(int64_t delta_sec) {
    host_stub_advance_time_us(delta_sec * 1000000LL);
}

void host_stub_set_rtc(int year, int mon, int mday, int wday, int hour, int min, int sec) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    g_rtc_tm = tm{};
    g_rtc_tm.tm_year = year - 1900;
    g_rtc_tm.tm_mon = mon - 1;
    g_rtc_tm.tm_mday = mday;
    g_rtc_tm.tm_wday = wday;
    g_rtc_tm.tm_hour = hour;
    g_rtc_tm.tm_min = min;
    g_rtc_tm.tm_sec = sec;
    g_rtc_valid = true;
}

void host_stub_set_rtc_valid(bool valid) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    g_rtc_valid = valid;
}

bool host_stub_relay_is_energized(void) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    return g_relay_energized;
}

int host_stub_relay_gpio(void) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    return g_relay_gpio;
}

uint8_t host_stub_relay_active_level(void) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    return g_relay_active_level;
}

uint32_t host_stub_relay_pulse_on_count(void) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    return g_relay_on_count;
}

uint32_t host_stub_relay_pulse_off_count(void) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    return g_relay_off_count;
}

uint32_t host_stub_relay_safe_init_count(void) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    return g_relay_safe_init_count;
}

void host_stub_relay_reset_counters(void) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    g_relay_on_count = 0;
    g_relay_off_count = 0;
    g_relay_safe_init_count = 0;
}

AudioMode host_stub_audio_mode(void) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    return g_audio_mode;
}

uint8_t host_stub_audio_volume(void) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    return g_audio_volume;
}

uint8_t host_stub_lcd_brightness(void) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    return g_lcd_brightness;
}

std::vector<ChimeType> host_stub_audio_chimes(void) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    return g_audio_chimes;
}

void host_stub_audio_clear_chimes(void) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    g_audio_chimes.clear();
}

void host_stub_uart_set_tx_hook(std::function<void(const std::string&)> hook) {
    std::lock_guard<std::mutex> lk(g_uart_mutex);
    g_uart_tx_hook = std::move(hook);
}

void host_stub_uart_push_rx_line(const std::string& line) {
    {
        std::lock_guard<std::mutex> lk(g_uart_mutex);
        g_uart_rx_lines.push_back(line);
    }
    g_uart_cv.notify_all();
}

std::vector<std::string> host_stub_uart_take_tx_lines(void) {
    std::lock_guard<std::mutex> lk(g_uart_mutex);
    auto out = std::move(g_uart_tx_lines);
    g_uart_tx_lines.clear();
    return out;
}

void host_stub_http_set_handler(std::function<HostHttpMockReply(const HostHttpCall&)> handler) {
    std::lock_guard<std::mutex> lk(g_http_mutex);
    g_http_handler = std::move(handler);
}

std::vector<HostHttpCall> host_stub_http_calls(void) {
    std::lock_guard<std::mutex> lk(g_http_mutex);
    return g_http_calls;
}

void host_stub_ws_simulate_connected(void) {
    esp_event_handler_t handler = nullptr;
    void* arg = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_ws_mutex);
        if (!g_active_ws) return;
        g_active_ws->connected = true;
        handler = g_active_ws->handler;
        arg = g_active_ws->handler_arg;
    }
    if (handler) {
        esp_websocket_event_data_t evt{};
        handler(arg, "WS", WEBSOCKET_EVENT_CONNECTED, &evt);
    }
}

void host_stub_ws_simulate_disconnected(void) {
    esp_event_handler_t handler = nullptr;
    void* arg = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_ws_mutex);
        if (!g_active_ws) return;
        g_active_ws->connected = false;
        handler = g_active_ws->handler;
        arg = g_active_ws->handler_arg;
    }
    if (handler) {
        esp_websocket_event_data_t evt{};
        handler(arg, "WS", WEBSOCKET_EVENT_DISCONNECTED, &evt);
    }
}

void host_stub_ws_simulate_text(const std::string& json_text) {
    esp_event_handler_t handler = nullptr;
    void* arg = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_ws_mutex);
        if (!g_active_ws) return;
        handler = g_active_ws->handler;
        arg = g_active_ws->handler_arg;
    }
    if (handler) {
        esp_websocket_event_data_t evt{};
        evt.data_ptr = json_text.data();
        evt.data_len = static_cast<int>(json_text.size());
        evt.payload_len = evt.data_len;
        evt.payload_offset = 0;
        evt.op_code = 0x01;
        evt.fin = true;
        handler(arg, "WS", WEBSOCKET_EVENT_DATA, &evt);
    }
}

void host_stub_ws_simulate_binary(const std::vector<uint8_t>& bytes) {
    esp_event_handler_t handler = nullptr;
    void* arg = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_ws_mutex);
        if (!g_active_ws) return;
        handler = g_active_ws->handler;
        arg = g_active_ws->handler_arg;
    }
    if (handler) {
        esp_websocket_event_data_t evt{};
        evt.data_ptr = reinterpret_cast<const char*>(bytes.data());
        evt.data_len = static_cast<int>(bytes.size());
        evt.payload_len = evt.data_len;
        evt.payload_offset = 0;
        evt.op_code = 0x02;
        evt.fin = true;
        handler(arg, "WS", WEBSOCKET_EVENT_DATA, &evt);
    }
}

std::vector<HostWsSentFrame> host_stub_ws_take_sent(void) {
    std::lock_guard<std::mutex> lk(g_ws_mutex);
    auto out = std::move(g_ws_sent);
    g_ws_sent.clear();
    return out;
}

// ============================================================================
// ESP-IDF Stubs
// ============================================================================

extern "C" {

void esp_fill_random(void* buf, size_t len) {
    if (!buf || len == 0) return;
    std::lock_guard<std::mutex> lk(g_rng_mutex);
    uint8_t* out = static_cast<uint8_t*>(buf);
    for (size_t i = 0; i < len; ++i) {
        g_rng_state ^= g_rng_state << 13;
        g_rng_state ^= g_rng_state >> 7;
        g_rng_state ^= g_rng_state << 17;
        out[i] = static_cast<uint8_t>((g_rng_state >> ((i % 8) * 8)) & 0xFFu);
    }
}

esp_err_t esp_read_mac(uint8_t* mac, esp_mac_type_t /*type*/) {
    if (!mac) return ESP_ERR_INVALID_ARG;
    mac[0] = 0xAA; mac[1] = 0xBB; mac[2] = 0xCC;
    mac[3] = 0x11; mac[4] = 0x22; mac[5] = 0x33;
    return ESP_OK;
}

int64_t esp_timer_get_time(void) {
    std::lock_guard<std::mutex> lk(g_timer_mutex);
    return g_now_us;
}

esp_err_t esp_timer_create(const esp_timer_create_args_t* create_args, esp_timer_handle_t* out_handle) {
    if (!create_args || !create_args->callback || !out_handle) return ESP_ERR_INVALID_ARG;
    auto* t = new HostTimer{};
    t->cb = create_args->callback;
    t->arg = create_args->arg;
    std::lock_guard<std::mutex> lk(g_timer_mutex);
    g_timers.push_back(t);
    *out_handle = t;
    return ESP_OK;
}

esp_err_t esp_timer_start_once(esp_timer_handle_t timer, uint64_t timeout_us) {
    if (!timer) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lk(g_timer_mutex);
    auto* t = static_cast<HostTimer*>(timer);
    t->deadline_us = g_now_us + static_cast<int64_t>(timeout_us);
    t->active = true;
    return ESP_OK;
}

esp_err_t esp_timer_stop(esp_timer_handle_t timer) {
    if (!timer) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lk(g_timer_mutex);
    auto* t = static_cast<HostTimer*>(timer);
    t->active = false;
    return ESP_OK;
}

esp_err_t esp_timer_delete(esp_timer_handle_t timer) {
    if (!timer) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lk(g_timer_mutex);
    auto* t = static_cast<HostTimer*>(timer);
    g_timers.erase(std::remove(g_timers.begin(), g_timers.end(), t), g_timers.end());
    delete t;
    return ESP_OK;
}

esp_err_t esp_crt_bundle_attach(void* /*conf*/) {
    return ESP_OK;
}

// ---- NVS ----
esp_err_t nvs_flash_init(void) { return ESP_OK; }

esp_err_t nvs_flash_erase(void) {
    std::lock_guard<std::mutex> lk(g_nvs_mutex);
    g_nvs_store.clear();
    return ESP_OK;
}

esp_err_t nvs_open(const char* namespace_name, nvs_open_mode_t open_mode, nvs_handle_t* out_handle) {
    if (!namespace_name || !out_handle) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lk(g_nvs_mutex);
    if (open_mode == NVS_READONLY && g_nvs_store.find(namespace_name) == g_nvs_store.end()) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    uint32_t h = g_next_nvs_handle++;
    g_nvs_handles[h] = NvsHandleObj{namespace_name, open_mode};
    *out_handle = h;
    return ESP_OK;
}

void nvs_close(nvs_handle_t handle) {
    std::lock_guard<std::mutex> lk(g_nvs_mutex);
    g_nvs_handles.erase(handle);
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char* key, void* out_value, size_t* length) {
    if (!key || !length) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lk(g_nvs_mutex);
    auto hit = g_nvs_handles.find(handle);
    if (hit == g_nvs_handles.end()) return ESP_ERR_INVALID_ARG;
    auto nsit = g_nvs_store.find(hit->second.ns);
    if (nsit == g_nvs_store.end()) return ESP_ERR_NVS_NOT_FOUND;
    auto kit = nsit->second.find(key);
    if (kit == nsit->second.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (!out_value) {
        *length = kit->second.size();
        return ESP_OK;
    }
    if (*length < kit->second.size()) {
        *length = kit->second.size();
        return ESP_ERR_INVALID_SIZE;
    }
    *length = kit->second.size();
    std::memcpy(out_value, kit->second.data(), kit->second.size());
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char* key, const void* value, size_t length) {
    if (!key || (!value && length > 0)) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lk(g_nvs_mutex);
    auto hit = g_nvs_handles.find(handle);
    if (hit == g_nvs_handles.end() || hit->second.mode == NVS_READONLY) return ESP_ERR_INVALID_ARG;
    const uint8_t* p = static_cast<const uint8_t*>(value);
    g_nvs_store[hit->second.ns][key] = std::vector<uint8_t>(p, p + length);
    return ESP_OK;
}

esp_err_t nvs_erase_key(nvs_handle_t handle, const char* key) {
    if (!key) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lk(g_nvs_mutex);
    auto hit = g_nvs_handles.find(handle);
    if (hit == g_nvs_handles.end() || hit->second.mode == NVS_READONLY) return ESP_ERR_INVALID_ARG;
    g_nvs_store[hit->second.ns].erase(key);
    return ESP_OK;
}

esp_err_t nvs_erase_all(nvs_handle_t handle) {
    std::lock_guard<std::mutex> lk(g_nvs_mutex);
    auto hit = g_nvs_handles.find(handle);
    if (hit == g_nvs_handles.end() || hit->second.mode == NVS_READONLY) return ESP_ERR_INVALID_ARG;
    g_nvs_store[hit->second.ns].clear();
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t /*handle*/) { return ESP_OK; }

// ---- FreeRTOS ----
SemaphoreHandle_t xSemaphoreCreateMutex(void) {
    return new std::mutex();
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t xSemaphore, TickType_t /*xBlockTime*/) {
    if (!xSemaphore) return pdFALSE;
    static_cast<std::mutex*>(xSemaphore)->lock();
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t xSemaphore) {
    if (!xSemaphore) return pdFALSE;
    static_cast<std::mutex*>(xSemaphore)->unlock();
    return pdTRUE;
}

void vSemaphoreDelete(SemaphoreHandle_t xSemaphore) {
    delete static_cast<std::mutex*>(xSemaphore);
}

QueueHandle_t xQueueCreate(UBaseType_t uxQueueLength, UBaseType_t uxItemSize) {
    auto* q = new HostQueueObj{};
    q->capacity = (uxQueueLength > 0) ? uxQueueLength : 1;
    q->item_size = (uxItemSize > 0) ? uxItemSize : 1;
    return q;
}

BaseType_t xQueueReset(QueueHandle_t xQueue) {
    if (!xQueue) return pdFALSE;
    auto* q = static_cast<HostQueueObj*>(xQueue);
    std::lock_guard<std::mutex> lk(q->mu);
    q->items.clear();
    return pdTRUE;
}

BaseType_t xQueueReceive(QueueHandle_t xQueue, void* pvBuffer, TickType_t xTicksToWait) {
    if (!xQueue || !pvBuffer) return pdFALSE;
    auto* q = static_cast<HostQueueObj*>(xQueue);
    std::unique_lock<std::mutex> lk(q->mu);
    if (q->items.empty() && xTicksToWait > 0) {
        uint32_t wait_ms = (xTicksToWait == portMAX_DELAY) ? 500u : std::min<uint32_t>(xTicksToWait, 120u);
        q->cv.wait_for(lk, std::chrono::milliseconds(wait_ms), [&]() {
            return !q->items.empty() || g_shutting_down.load();
        });
    }
    if (q->items.empty()) {
        return pdFALSE;
    }
    std::memcpy(pvBuffer, q->items.front().data(), std::min(q->item_size, q->items.front().size()));
    q->items.pop_front();
    return pdTRUE;
}

BaseType_t xQueueOverwrite(QueueHandle_t xQueue, const void* pvItemToQueue) {
    if (!xQueue || !pvItemToQueue) return pdFALSE;
    auto* q = static_cast<HostQueueObj*>(xQueue);
    {
        std::lock_guard<std::mutex> lk(q->mu);
        q->items.clear();
        const uint8_t* p = static_cast<const uint8_t*>(pvItemToQueue);
        q->items.emplace_back(p, p + q->item_size);
    }
    q->cv.notify_all();
    return pdTRUE;
}

BaseType_t xQueueSend(QueueHandle_t xQueue, const void* pvItemToQueue, TickType_t /*xTicksToWait*/) {
    if (!xQueue || !pvItemToQueue) return pdFALSE;
    auto* q = static_cast<HostQueueObj*>(xQueue);
    {
        std::lock_guard<std::mutex> lk(q->mu);
        if (q->items.size() >= q->capacity) {
            return pdFALSE;
        }
        const uint8_t* p = static_cast<const uint8_t*>(pvItemToQueue);
        q->items.emplace_back(p, p + q->item_size);
    }
    q->cv.notify_all();
    return pdTRUE;
}

void vQueueDelete(QueueHandle_t xQueue) {
    delete static_cast<HostQueueObj*>(xQueue);
}

BaseType_t xTaskCreate(TaskFunction_t pxTaskCode,
                       const char* /*pcName*/,
                       uint32_t /*usStackDepth*/,
                       void* pvParameters,
                       UBaseType_t /*uxPriority*/,
                       TaskHandle_t* pxCreatedTask) {
    if (!pxTaskCode) return pdFAIL;
    auto task = std::make_shared<HostTaskObj>();
    {
        std::lock_guard<std::mutex> lk(g_tasks_mutex);
        g_tasks.push_back(task);
    }
    if (pxCreatedTask) {
        *pxCreatedTask = task.get();
    }
    task->th = std::thread([task, pxTaskCode, pvParameters]() {
        t_self_task = task;
        try {
            pxTaskCode(pvParameters);
        } catch (const HostTaskExitSignal&) {
        }
        task->finished = true;
        t_self_task.reset();
    });
    return pdPASS;
}

void vTaskDelete(TaskHandle_t xTaskToDelete) {
    if (xTaskToDelete == nullptr) {
        throw HostTaskExitSignal{};
    }
}

void vTaskDelay(TickType_t xTicksToDelay) {
    if (g_shutting_down.load()) {
        throw HostTaskExitSignal{};
    }
    uint32_t ms = std::min<uint32_t>(xTicksToDelay, 20u);
    if (ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
    if (g_shutting_down.load()) {
        throw HostTaskExitSignal{};
    }
}

BaseType_t xTaskNotify(TaskHandle_t xTaskToNotify, uint32_t ulValue, eNotifyAction eAction) {
    if (!xTaskToNotify) return pdFALSE;
    auto* t = static_cast<HostTaskObj*>(xTaskToNotify);
    {
        std::lock_guard<std::mutex> lk(t->mu);
        if (eAction == eSetBits) {
            t->notify_value |= ulValue;
        } else {
            t->notify_value = ulValue;
        }
        t->notified = true;
    }
    t->cv.notify_all();
    return pdTRUE;
}

BaseType_t xTaskNotifyWait(uint32_t ulBitsToClearOnEntry,
                           uint32_t ulBitsToClearOnExit,
                           uint32_t* pulNotificationValue,
                           TickType_t xTicksToWait) {
    if (g_shutting_down.load()) {
        throw HostTaskExitSignal{};
    }
    auto self = t_self_task;
    if (!self) return pdFALSE;

    std::unique_lock<std::mutex> lk(self->mu);
    self->notify_value &= ~ulBitsToClearOnEntry;
    auto pred = [&]() { return self->notified || g_shutting_down.load(); };
    if (!pred()) {
        if (xTicksToWait == portMAX_DELAY) {
            self->cv.wait(lk, pred);
        } else {
            self->cv.wait_for(lk, std::chrono::milliseconds(std::min<uint32_t>(xTicksToWait, 100u)), pred);
        }
    }
    if (g_shutting_down.load()) {
        throw HostTaskExitSignal{};
    }
    if (!self->notified) {
        return pdFALSE;
    }
    if (pulNotificationValue) {
        *pulNotificationValue = self->notify_value;
    }
    self->notify_value &= ~ulBitsToClearOnExit;
    self->notified = false;
    return pdTRUE;
}

// ---- mbedTLS Real SHA-256 ----
namespace {
constexpr uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

inline uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

void sha256_transform(mbedtls_sha256_context* ctx, const uint8_t data[64]) {
    uint32_t m[64];
    for (int i = 0, j = 0; i < 16; ++i, j += 4) {
        m[i] = (static_cast<uint32_t>(data[j]) << 24) |
               (static_cast<uint32_t>(data[j + 1]) << 16) |
               (static_cast<uint32_t>(data[j + 2]) << 8) |
               static_cast<uint32_t>(data[j + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotr(m[i - 15], 7) ^ rotr(m[i - 15], 18) ^ (m[i - 15] >> 3);
        uint32_t s1 = rotr(m[i - 2], 17) ^ rotr(m[i - 2], 19) ^ (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }

    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + kSha256K[i] + m[i];
        uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;
        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}
}  // namespace

void mbedtls_sha256_init(mbedtls_sha256_context* ctx) {
    if (ctx) std::memset(ctx, 0, sizeof(*ctx));
}

void mbedtls_sha256_free(mbedtls_sha256_context* ctx) {
    if (ctx) std::memset(ctx, 0, sizeof(*ctx));
}

int mbedtls_sha256_starts(mbedtls_sha256_context* ctx, int is224) {
    if (!ctx) return -1;
    ctx->datalen = 0;
    ctx->bitlen = 0;
    ctx->is224 = is224;
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    return 0;
}

int mbedtls_sha256_update(mbedtls_sha256_context* ctx, const unsigned char* input, size_t ilen) {
    if (!ctx || (!input && ilen > 0)) return -1;
    for (size_t i = 0; i < ilen; ++i) {
        ctx->data[ctx->datalen++] = input[i];
        if (ctx->datalen == 64) {
            sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512;
            ctx->datalen = 0;
        }
    }
    return 0;
}

int mbedtls_sha256_finish(mbedtls_sha256_context* ctx, unsigned char output[32]) {
    if (!ctx || !output) return -1;
    size_t i = ctx->datalen;
    if (ctx->datalen < 56) {
        ctx->data[i++] = 0x80;
        while (i < 56) ctx->data[i++] = 0x00;
    } else {
        ctx->data[i++] = 0x80;
        while (i < 64) ctx->data[i++] = 0x00;
        sha256_transform(ctx, ctx->data);
        std::memset(ctx->data, 0, 56);
    }
    ctx->bitlen += ctx->datalen * 8ULL;
    for (int j = 0; j < 8; ++j) {
        ctx->data[63 - j] = static_cast<uint8_t>((ctx->bitlen >> (j * 8)) & 0xFFu);
    }
    sha256_transform(ctx, ctx->data);
    for (int j = 0; j < 8; ++j) {
        output[j * 4] = static_cast<uint8_t>((ctx->state[j] >> 24) & 0xFFu);
        output[j * 4 + 1] = static_cast<uint8_t>((ctx->state[j] >> 16) & 0xFFu);
        output[j * 4 + 2] = static_cast<uint8_t>((ctx->state[j] >> 8) & 0xFFu);
        output[j * 4 + 3] = static_cast<uint8_t>(ctx->state[j] & 0xFFu);
    }
    return 0;
}

// ---- HTTP Client Stub ----
struct esp_http_client {
    esp_http_client_config_t cfg{};
    std::string url;
    std::string post_body;
    std::string auth_header;
    int last_status = 0;
};

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t* config) {
    if (!config) return nullptr;
    auto* c = new esp_http_client{};
    c->cfg = *config;
    c->url = config->url ? config->url : "";
    return c;
}

esp_err_t esp_http_client_set_header(esp_http_client_handle_t client, const char* key, const char* value) {
    if (!client || !key) return ESP_ERR_INVALID_ARG;
    if (std::strcmp(key, "Authorization") == 0 && value) {
        client->auth_header = value;
    }
    return ESP_OK;
}

esp_err_t esp_http_client_set_post_field(esp_http_client_handle_t client, const char* data, int len) {
    if (!client) return ESP_ERR_INVALID_ARG;
    if (data && len > 0) {
        client->post_body.assign(data, static_cast<size_t>(len));
    } else if (data) {
        client->post_body.assign(data);
    } else {
        client->post_body.clear();
    }
    return ESP_OK;
}

esp_err_t esp_http_client_perform(esp_http_client_handle_t client) {
    if (!client) return ESP_ERR_INVALID_ARG;
    HostHttpCall call{};
    call.url = client->url;
    call.method = static_cast<int>(client->cfg.method);
    call.body = client->post_body;
    call.auth_header = client->auth_header;

    std::function<HostHttpMockReply(const HostHttpCall&)> handler;
    {
        std::lock_guard<std::mutex> lk(g_http_mutex);
        g_http_calls.push_back(call);
        handler = g_http_handler;
    }

    HostHttpMockReply reply{};
    if (handler) {
        reply = handler(call);
    } else {
        reply.err = ESP_FAIL;
        reply.status = 0;
    }
    client->last_status = reply.status;

    if (reply.err == ESP_OK && client->cfg.event_handler && !reply.body.empty()) {
        esp_http_client_event_t evt{};
        evt.event_id = HTTP_EVENT_ON_DATA;
        evt.client = client;
        evt.data = const_cast<char*>(reply.body.data());
        evt.data_len = static_cast<int>(reply.body.size());
        evt.user_data = client->cfg.user_data;
        client->cfg.event_handler(&evt);
    }
    return reply.err;
}

int esp_http_client_get_status_code(esp_http_client_handle_t client) {
    return client ? client->last_status : 0;
}

esp_err_t esp_http_client_cleanup(esp_http_client_handle_t client) {
    delete client;
    return ESP_OK;
}

// ---- WebSocket Client Stub ----
struct esp_websocket_client : WsClientObj {};

esp_websocket_client_handle_t esp_websocket_client_init(const esp_websocket_client_config_t* config) {
    if (!config) return nullptr;
    auto* ws = new esp_websocket_client{};
    ws->uri = config->uri ? config->uri : "";
    std::lock_guard<std::mutex> lk(g_ws_mutex);
    g_active_ws = ws;
    return ws;
}

esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t client,
                                        int32_t /*event*/,
                                        esp_event_handler_t event_handler,
                                        void* event_handler_arg) {
    if (!client) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lk(g_ws_mutex);
    client->handler = event_handler;
    client->handler_arg = event_handler_arg;
    return ESP_OK;
}

esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t client) {
    if (!client) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lk(g_ws_mutex);
    client->started = true;
    return ESP_OK;
}

esp_err_t esp_websocket_client_stop(esp_websocket_client_handle_t client) {
    if (!client) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lk(g_ws_mutex);
    client->started = false;
    client->connected = false;
    return ESP_OK;
}

esp_err_t esp_websocket_client_destroy(esp_websocket_client_handle_t client) {
    std::lock_guard<std::mutex> lk(g_ws_mutex);
    if (g_active_ws == client) {
        g_active_ws = nullptr;
    }
    delete client;
    return ESP_OK;
}

bool esp_websocket_client_is_connected(esp_websocket_client_handle_t client) {
    std::lock_guard<std::mutex> lk(g_ws_mutex);
    return client && client->connected;
}

int esp_websocket_client_send_text(esp_websocket_client_handle_t client, const char* data, int len, TickType_t /*timeout*/) {
    if (!client || !data || len < 0) return -1;
    std::lock_guard<std::mutex> lk(g_ws_mutex);
    HostWsSentFrame f{};
    f.is_binary = false;
    f.text.assign(data, static_cast<size_t>(len));
    g_ws_sent.push_back(std::move(f));
    return len;
}

int esp_websocket_client_send_bin(esp_websocket_client_handle_t client, const char* data, int len, TickType_t /*timeout*/) {
    if (!client || !data || len < 0) return -1;
    std::lock_guard<std::mutex> lk(g_ws_mutex);
    HostWsSentFrame f{};
    f.is_binary = true;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(data);
    f.bin.assign(p, p + len);
    g_ws_sent.push_back(std::move(f));
    return len;
}

}  // extern "C"

// ============================================================================
// Board HAL Contract Stubs (board_hal.h)
// ============================================================================

esp_err_t board_hal_init(int initial_relay_gpio, uint8_t initial_relay_active_level) {
    return board_relay_safe_init(initial_relay_gpio, initial_relay_active_level);
}

bool board_is_recovery_hold_8s(void) { return false; }

esp_err_t board_rtc_get(struct tm* out_tm) {
    if (!out_tm) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lk(g_board_mutex);
    if (!g_rtc_valid) return ESP_ERR_INVALID_STATE;
    *out_tm = g_rtc_tm;
    return ESP_OK;
}

esp_err_t board_rtc_set(const struct tm* in_tm) {
    if (!in_tm) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lk(g_board_mutex);
    g_rtc_tm = *in_tm;
    g_rtc_valid = true;
    return ESP_OK;
}

esp_err_t board_pmic_get_battery(BatteryStatus* out) {
    if (!out) return ESP_ERR_INVALID_ARG;
    out->voltage_v = 4.15f;
    out->percent = 95;
    out->usb_powered = true;
    out->charging = false;
    return ESP_OK;
}

esp_err_t board_lcd_set_brightness(uint8_t percent) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    g_lcd_brightness = percent;
    return ESP_OK;
}

bool board_touch_read(TouchPoint* out) {
    if (out) *out = TouchPoint{};
    return false;
}

esp_err_t board_lvgl_register(void) { return ESP_OK; }

esp_err_t board_audio_set_mode(AudioMode mode) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    g_audio_mode = mode;
    return ESP_OK;
}

esp_err_t board_audio_set_volume(uint8_t percent) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    g_audio_volume = percent;
    return ESP_OK;
}

esp_err_t board_audio_read_pcm(int16_t* dst, size_t samples, size_t* out_read, uint32_t /*timeout_ms*/) {
    if (g_shutting_down.load()) {
        throw HostTaskExitSignal{};
    }
    if (!dst || !out_read) return ESP_ERR_INVALID_ARG;
    std::memset(dst, 0, samples * sizeof(int16_t));
    *out_read = samples;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (g_shutting_down.load()) {
        throw HostTaskExitSignal{};
    }
    return ESP_OK;
}

esp_err_t board_audio_write_pcm(const int16_t* /*src*/, size_t /*samples*/, uint32_t /*timeout_ms*/) {
    return ESP_OK;
}

esp_err_t board_audio_play_chime(ChimeType chime) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    g_audio_chimes.push_back(chime);
    return ESP_OK;
}

esp_err_t board_audio_play_tone(uint16_t /*freq_hz*/, uint32_t /*duration_ms*/) {
    return ESP_OK;
}

esp_err_t board_relay_safe_init(int gpio_num, uint8_t active_level) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    g_relay_gpio = gpio_num;
    g_relay_active_level = active_level;
    g_relay_energized = false;
    ++g_relay_safe_init_count;
    return ESP_OK;
}

esp_err_t board_relay_set(bool energized) {
    std::lock_guard<std::mutex> lk(g_board_mutex);
    g_relay_energized = energized;
    if (energized) {
        ++g_relay_on_count;
    } else {
        ++g_relay_off_count;
    }
    return ESP_OK;
}

esp_err_t board_cam_uart_init(void) { return ESP_OK; }

esp_err_t board_cam_uart_set_baud(int baud_rate) {
    (void)baud_rate;
    return ESP_OK;
}

int board_cam_uart_read_bytes(uint8_t* dst, size_t max_len, uint32_t timeout_ms) {
    if (g_shutting_down.load()) {
        throw HostTaskExitSignal{};
    }
    if (!dst || max_len == 0) return -1;
    std::unique_lock<std::mutex> lk(g_uart_mutex);
    if (g_uart_rx_lines.empty() && timeout_ms > 0) {
        uint32_t wait_ms = std::min<uint32_t>(timeout_ms, 20u);
        g_uart_cv.wait_for(lk, std::chrono::milliseconds(wait_ms), [&]() {
            return !g_uart_rx_lines.empty() || g_shutting_down.load();
        });
    }
    if (g_shutting_down.load()) {
        throw HostTaskExitSignal{};
    }
    if (g_uart_rx_lines.empty()) {
        return 0;
    }
    std::string& front = g_uart_rx_lines.front();
    if (front.empty() || front.back() != '\n') {
        front.push_back('\n');
    }
    size_t copy_len = std::min(front.size(), max_len);
    std::memcpy(dst, front.data(), copy_len);
    if (copy_len == front.size()) {
        g_uart_rx_lines.pop_front();
    } else {
        front.erase(0, copy_len);
    }
    return static_cast<int>(copy_len);
}

void ui_lcd_show_cam_preview(const char* title, const char* status) {
    (void)title;
    (void)status;
}

void ui_lcd_update_cam_preview(const uint8_t* jpg_data,
                               size_t jpg_len,
                               uint16_t width,
                               uint16_t height,
                               bool has_box,
                               uint8_t bx0,
                               uint8_t by0,
                               uint8_t bx1,
                               uint8_t by1,
                               const char* status) {
    (void)jpg_data; (void)jpg_len; (void)width; (void)height;
    (void)has_box; (void)bx0; (void)by0; (void)bx1; (void)by1; (void)status;
}

void ui_lcd_hide_cam_preview(void) {}

esp_err_t board_cam_uart_send_line(const char* json_line) {
    if (!json_line) return ESP_ERR_INVALID_ARG;
    std::function<void(const std::string&)> hook;
    std::string line(json_line);
    {
        std::lock_guard<std::mutex> lk(g_uart_mutex);
        g_uart_tx_lines.push_back(line);
        hook = g_uart_tx_hook;
    }
    if (hook) {
        hook(line);
    }
    return ESP_OK;
}

int board_cam_uart_recv_line(char* buf, size_t max_len, uint32_t timeout_ms) {
    if (g_shutting_down.load()) {
        throw HostTaskExitSignal{};
    }
    if (!buf || max_len == 0) return -1;
    std::unique_lock<std::mutex> lk(g_uart_mutex);
    if (g_uart_rx_lines.empty() && timeout_ms > 0) {
        uint32_t wait_ms = std::min<uint32_t>(timeout_ms, 20u);
        g_uart_cv.wait_for(lk, std::chrono::milliseconds(wait_ms), [&]() {
            return !g_uart_rx_lines.empty() || g_shutting_down.load();
        });
    }
    if (g_shutting_down.load()) {
        throw HostTaskExitSignal{};
    }
    if (g_uart_rx_lines.empty()) {
        return 0;
    }
    std::string line = std::move(g_uart_rx_lines.front());
    g_uart_rx_lines.pop_front();
    size_t copy_len = std::min(line.size(), max_len - 1);
    std::memcpy(buf, line.data(), copy_len);
    buf[copy_len] = '\0';
    return static_cast<int>(copy_len);
}
