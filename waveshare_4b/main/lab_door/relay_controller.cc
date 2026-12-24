#include "relay_controller.h"

#include <atomic>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#if __has_include("contracts/board_hal.h")
#include "contracts/board_hal.h"
#else
#include "board_hal.h"
#endif

namespace {

constexpr const char* TAG = "relay_ctrl";

SemaphoreHandle_t s_mutex = nullptr;
esp_timer_handle_t s_timer = nullptr;
RelayConfig s_cfg{32, 1, RELAY_PULSE_DEFAULT_MS};
std::atomic<int64_t> s_deadline_us{0};
std::atomic<bool> s_latched_open{false};
bool s_initialized = false;

void relay_timer_callback(void* /*arg*/) {
    if (s_latched_open.load()) {
        return;
    }
    int64_t now_us = esp_timer_get_time();
    if (now_us + 500 >= s_deadline_us.load()) {
        board_relay_set(false);
    }
}

void ensure_mutex(void) {
    if (s_mutex == nullptr) {
        s_mutex = xSemaphoreCreateMutex();
    }
}

}  // namespace

uint32_t relay_clamp_pulse_ms(uint32_t pulse_ms) {
    if (pulse_ms < RELAY_PULSE_MIN_MS) {
        return RELAY_PULSE_MIN_MS;
    }
    if (pulse_ms > RELAY_PULSE_MAX_MS) {
        return RELAY_PULSE_MAX_MS;
    }
    return pulse_ms;
}

esp_err_t relay_controller_init(const RelayConfig* cfg) {
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_mutex();
    if (!s_mutex) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_cfg = *cfg;
    s_cfg.pulse_ms = relay_clamp_pulse_ms(s_cfg.pulse_ms);
    if (s_cfg.active_level > 1) {
        s_cfg.active_level = 1;
    }

    if (s_timer == nullptr) {
        esp_timer_create_args_t args{};
        args.callback = &relay_timer_callback;
        args.arg = nullptr;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "relay_pulse";
        esp_err_t err = esp_timer_create(&args, &s_timer);
        if (err != ESP_OK) {
            xSemaphoreGive(s_mutex);
            ESP_LOGE(TAG, "Failed to create esp_timer: %d", err);
            return err;
        }
    }

    s_deadline_us.store(0);
    s_latched_open.store(false);
    board_relay_set(false);
    s_initialized = true;
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

esp_err_t relay_controller_apply_config(const RelayConfig* cfg) {
    if (!cfg || cfg->gpio_num < 0 || cfg->active_level > 1) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_mutex();
    if (!s_mutex) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_timer != nullptr) {
        esp_timer_stop(s_timer);
    }
    s_deadline_us.store(0);
    s_latched_open.store(false);
    board_relay_set(false);

    RelayConfig next = *cfg;
    next.pulse_ms = relay_clamp_pulse_ms(next.pulse_ms);
    esp_err_t err = board_relay_safe_init(next.gpio_num, next.active_level);
    if (err == ESP_OK) {
        s_cfg = next;
    }
    board_relay_set(false);
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t relay_controller_pulse(uint32_t pulse_ms) {
    ensure_mutex();
    if (!s_mutex || !s_initialized || s_timer == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint32_t effective_ms = (pulse_ms == 0) ? s_cfg.pulse_ms : pulse_ms;
    effective_ms = relay_clamp_pulse_ms(effective_ms);

    esp_timer_stop(s_timer);
    s_latched_open.store(false);
    int64_t duration_us = static_cast<int64_t>(effective_ms) * 1000LL;
    s_deadline_us.store(esp_timer_get_time() + duration_us);

    esp_err_t err = board_relay_set(true);
    if (err != ESP_OK) {
        s_deadline_us.store(0);
        board_relay_set(false);
        xSemaphoreGive(s_mutex);
        return err;
    }

    err = esp_timer_start_once(s_timer, static_cast<uint64_t>(duration_us));
    if (err != ESP_OK) {
        s_deadline_us.store(0);
        board_relay_set(false);
        xSemaphoreGive(s_mutex);
        return err;
    }

    xSemaphoreGive(s_mutex);
    ESP_LOGI(TAG, "Relay pulsed for %lu ms", static_cast<unsigned long>(effective_ms));
    return ESP_OK;
}

esp_err_t relay_controller_latch_open(void) {
    ensure_mutex();
    if (!s_mutex || !s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_timer != nullptr) {
        esp_timer_stop(s_timer);
    }
    s_deadline_us.store(0);
    // If already latched HIGH, briefly drop LOW so edge-triggered locks / manual unlock button still click
    if (s_latched_open.load()) {
        board_relay_set(false);
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    esp_err_t err = board_relay_set(true);
    if (err == ESP_OK) {
        s_latched_open.store(true);
        ESP_LOGI(TAG, "Relay latched OPEN");
    } else {
        s_latched_open.store(false);
        board_relay_set(false);
    }
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t relay_controller_lock(void) {
    return relay_controller_force_off();
}

bool relay_controller_is_latched_open(void) {
    return s_latched_open.load();
}

esp_err_t relay_controller_force_off(void) {
    if (!s_mutex) {
        s_latched_open.store(false);
        return board_relay_set(false);
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_timer != nullptr) {
        esp_timer_stop(s_timer);
    }
    s_deadline_us.store(0);
    s_latched_open.store(false);
    esp_err_t err = board_relay_set(false);
    xSemaphoreGive(s_mutex);
    return err;
}

void relay_controller_deinit(void) {
    if (!s_mutex) {
        s_latched_open.store(false);
        board_relay_set(false);
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_timer != nullptr) {
        esp_timer_stop(s_timer);
        esp_timer_delete(s_timer);
        s_timer = nullptr;
    }
    s_deadline_us.store(0);
    s_latched_open.store(false);
    board_relay_set(false);
    s_initialized = false;
    xSemaphoreGive(s_mutex);
}
