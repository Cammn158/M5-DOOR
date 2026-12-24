#include "application.h"

#include <stdint.h>

#include "board_hal.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "net_portal/dns_captive_server.h"
#include "net_portal/wifi_dual_manager.h"
#include "ui_lcd_bridge.h"
#include "xiaozhi/xiaozhi_client.h"

namespace {

constexpr const char* TAG = "application";
constexpr uint32_t LVGL_LOOP_PERIOD_MS = 10;
constexpr uint32_t STATUS_LOOP_PERIOD_MS = 1000;
constexpr uint32_t DOOR_ALERT_DEFAULT_MS = 3000;
constexpr uint32_t DOOR_ALERT_BELL_MS = 4000;

SemaphoreHandle_t s_state_mtx = nullptr;
TaskHandle_t s_lvgl_task = nullptr;
TaskHandle_t s_status_task = nullptr;

int64_t now_ms(void) {
    return esp_timer_get_time() / 1000LL;
}

DoorStatus cb_get_status(void) {
    return Application::GetEnrichedStatus();
}

void cb_get_week_schedule(DaySchedule out_days[7], bool* out_lockdown) {
    door_get_schedule(out_days, out_lockdown);
}

esp_err_t cb_ring_doorbell(const char* message) {
    return door_ring_bell("xiaozhi", message);
}

void cb_on_state_change(XiaozhiState state, const char* subtitle) {
    Application::GetInstance().OnXiaozhiStateChanged(state, subtitle);
}

void cb_on_door_event(DoorUiEvent evt, const char* actor, const char* detail) {
    Application::GetInstance().OnDoorEvent(evt, actor, detail);
}

void lvgl_task_fn(void* /*arg*/) {
    ESP_LOGI(TAG, "LVGL task started");
    while (true) {
        lv_timer_handler();
        vTaskDelay(pdMS_TO_TICKS(LVGL_LOOP_PERIOD_MS));
    }
}

void status_task_fn(void* /*arg*/) {
    ESP_LOGI(TAG, "Status 1s loop task started");
    while (true) {
        Application::GetInstance().Tick1s();
        vTaskDelay(pdMS_TO_TICKS(STATUS_LOOP_PERIOD_MS));
    }
}

}  // namespace

Application& Application::GetInstance() {
    static Application instance;
    return instance;
}

AppState Application::MapXiaozhiState(XiaozhiState state) {
    switch (state) {
        case XiaozhiState::Listening:
            return AppState::Listening;
        case XiaozhiState::Speaking:
            return AppState::Speaking;
        case XiaozhiState::Idle:
        case XiaozhiState::Error:
        default:
            return AppState::Idle;
    }
}

esp_err_t Application::Init() {
    if (initialized_) {
        return ESP_OK;
    }
    if (s_state_mtx == nullptr) {
        s_state_mtx = xSemaphoreCreateMutex();
        if (s_state_mtx == nullptr) {
            return ESP_ERR_NO_MEM;
        }
    }

    door_register_event_callback(cb_on_door_event);

    XiaozhiReadOnlyCallbacks cbs = {};
    cbs.get_status = cb_get_status;
    cbs.get_week_schedule = cb_get_week_schedule;
    cbs.ring_doorbell = cb_ring_doorbell;
    cbs.on_state_change = cb_on_state_change;

    esp_err_t err = xiaozhi_bridge_init(&cbs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "xiaozhi_bridge_init failed: %s", esp_err_to_name(err));
        return err;
    }

    initialized_ = true;
    return ESP_OK;
}

esp_err_t Application::StartTasks() {
    if (!initialized_) {
        esp_err_t err = Init();
        if (err != ESP_OK) {
            return err;
        }
    }
    if (tasks_started_) {
        return ESP_OK;
    }

    // Perform an immediate initial UI refresh before starting tasks
    Tick1s();

    if (s_lvgl_task == nullptr) {
        BaseType_t ok = xTaskCreatePinnedToCore(
            lvgl_task_fn, "app_lvgl", 6144, nullptr, 4, &s_lvgl_task, 1);
        if (ok != pdPASS) {
            ESP_LOGE(TAG, "Failed to create app_lvgl task");
            return ESP_ERR_NO_MEM;
        }
    }

    if (s_status_task == nullptr) {
        BaseType_t ok = xTaskCreatePinnedToCore(
            status_task_fn, "app_status", 6144, nullptr, 3, &s_status_task, 0);
        if (ok != pdPASS) {
            ESP_LOGE(TAG, "Failed to create app_status task");
            return ESP_ERR_NO_MEM;
        }
    }

    tasks_started_ = true;
    return ESP_OK;
}

esp_err_t Application::Run() {
    return GetInstance().StartTasks();
}

AppState Application::GetState() const {
    if (s_state_mtx != nullptr) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        AppState st = state_;
        xSemaphoreGive(s_state_mtx);
        return st;
    }
    return state_;
}

DoorStatus Application::GetEnrichedStatus() {
    DoorStatus st = door_get_status();
    st.sta_connected = wifi_dual_is_sta_connected();
    wifi_dual_get_ips(st.sta_ip, sizeof(st.sta_ip), st.ap_ip, sizeof(st.ap_ip));
    st.xiaozhi_connected = xiaozhi_is_connected();
    st.xiaozhi_state = static_cast<uint8_t>(xiaozhi_get_state());
    return st;
}

void Application::OnDoorEvent(DoorUiEvent evt, const char* actor, const char* detail) {
    uint32_t duration_ms = (evt == DoorUiEvent::DoorbellRung)
                               ? DOOR_ALERT_BELL_MS
                               : DOOR_ALERT_DEFAULT_MS;

    ui_lcd_show_door_alert(evt, actor, detail, duration_ms);

    int64_t until = now_ms() + static_cast<int64_t>(duration_ms);
    if (s_state_mtx != nullptr) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        state_ = AppState::DoorEvent;
        door_event_until_ms_ = until;
        xSemaphoreGive(s_state_mtx);
    } else {
        state_ = AppState::DoorEvent;
        door_event_until_ms_ = until;
    }
}

void Application::OnXiaozhiStateChanged(XiaozhiState state, const char* subtitle) {
    ui_lcd_set_xiaozhi_state(state, subtitle);

    AppState mapped = MapXiaozhiState(state);
    if (s_state_mtx != nullptr) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        base_state_ = mapped;
        if (state_ != AppState::DoorEvent) {
            state_ = mapped;
        }
        xSemaphoreGive(s_state_mtx);
    } else {
        base_state_ = mapped;
        if (state_ != AppState::DoorEvent) {
            state_ = mapped;
        }
    }
}

void Application::Tick1s() {
    // 1. Expire temporary DoorEvent state back to current Xiaozhi state
    if (s_state_mtx != nullptr) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        if (state_ == AppState::DoorEvent && now_ms() >= door_event_until_ms_) {
            state_ = base_state_;
        }
        xSemaphoreGive(s_state_mtx);
    }

    // 1b. Auto-lock latched magnetic door immediately on closing time or lockdown
    door_tick_schedule_latch();

    // 2. Refresh LCD status bar & door card
    DoorStatus status = GetEnrichedStatus();
    static bool s_prev_sta_connected = false;
    if (status.sta_connected && !s_prev_sta_connected && !status.xiaozhi_connected) {
        static XiaozhiConfig s_xz_cfg = {};
        if (door_get_xiaozhi_config(&s_xz_cfg) == ESP_OK) {
            xiaozhi_apply_runtime_config(
                s_xz_cfg.ota_url, s_xz_cfg.ws_url, s_xz_cfg.volume, s_xz_cfg.brightness);
        }
    }
    s_prev_sta_connected = status.sta_connected;
    BatteryStatus batt = {};
    if (board_pmic_get_battery(&batt) != ESP_OK) {
        batt.percent = 100;
        batt.usb_powered = true;
    }
    ui_lcd_update_status(&status, &batt);

    // 3. Keep Captive DNS aligned with SoftAP active state (Always / SetupOnly / OfflineFallback)
    bool ap_active = wifi_dual_is_ap_active();
    if (ap_active && !dns_captive_is_running()) {
        esp_err_t err = dns_captive_start();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "dns_captive_start failed: %s", esp_err_to_name(err));
        }
    } else if (!ap_active && dns_captive_is_running()) {
        dns_captive_stop();
    }
}
