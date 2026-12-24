#include "application.h"

#include <cstdio>

#include "board_hal.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "net_portal/dns_captive_server.h"
#include "net_portal/wifi_dual_manager.h"
#include "ui_lcd_bridge.h"

namespace {

constexpr const char* TAG = "app_4b";
constexpr uint32_t LVGL_LOOP_PERIOD_MS = 10;
constexpr uint32_t STATUS_LOOP_PERIOD_MS = 1000;
constexpr uint32_t DOOR_ALERT_DEFAULT_MS = 3000;
constexpr uint32_t DOOR_ALERT_BELL_MS = 6000;

SemaphoreHandle_t s_state_mtx = nullptr;
TaskHandle_t s_lvgl_task = nullptr;
TaskHandle_t s_status_task = nullptr;

int64_t now_ms() { return esp_timer_get_time() / 1000LL; }

DoorStatus cb_get_status(void) { return door_get_status(); }
void cb_get_week_schedule(DaySchedule out_days[7], bool* out_lockdown) { door_get_schedule(out_days, out_lockdown); }
esp_err_t cb_ring_doorbell(const char* message) { return door_ring_bell("Xiaozhi AI", message); }

esp_err_t cb_set_voice(const char* voice_id) {
    if (!voice_id || !voice_id[0]) return ESP_ERR_INVALID_ARG;
    XiaozhiConfig cfg = {};
    if (door_get_xiaozhi_config(&cfg) != ESP_OK) return ESP_FAIL;
    std::snprintf(cfg.voice_id, sizeof(cfg.voice_id), "%s", voice_id);
    door_set_xiaozhi_config(&cfg);
    if (cfg.manager_token[0] && cfg.agent_id[0]) {
        return xiaozhi_sync_agent_settings(cfg.manager_url, cfg.manager_token, cfg.agent_id,
                                           cfg.voice_id, cfg.system_prompt);
    }
    return ESP_OK;
}

void cb_on_state_change(XiaozhiState state, const char* subtitle) {
    Application::GetInstance().OnXiaozhiStateChanged(state, subtitle);
}

void cb_on_emotion_change(XiaozhiEmotion emotion) {
    Application::GetInstance().OnXiaozhiEmotionChanged(emotion);
}

void cb_on_door_event(DoorUiEvent evt, const char* actor, const char* detail) {
    Application::GetInstance().OnDoorEvent(evt, actor, detail);
}

void lvgl_task_fn(void* /*arg*/) {
    ESP_LOGI(TAG, "LVGL 480x480 task started on Core 1");
    while (true) {
        lv_timer_handler();
        vTaskDelay(pdMS_TO_TICKS(LVGL_LOOP_PERIOD_MS));
    }
}

void status_task_fn(void* /*arg*/) {
    ESP_LOGI(TAG, "Status 1s loop task started on Core 0");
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
        case XiaozhiState::Listening: return AppState::Listening;
        case XiaozhiState::Thinking:  return AppState::Thinking;
        case XiaozhiState::Speaking:  return AppState::Speaking;
        default:                      return AppState::Idle;
    }
}

esp_err_t Application::Init() {
    if (initialized_) return ESP_OK;
    if (!s_state_mtx) {
        s_state_mtx = xSemaphoreCreateMutex();
        if (!s_state_mtx) return ESP_ERR_NO_MEM;
    }

    door_register_event_callback(cb_on_door_event);

    XiaozhiReadOnlyCallbacks cbs = {};
    cbs.get_status = cb_get_status;
    cbs.get_week_schedule = cb_get_week_schedule;
    cbs.ring_doorbell = cb_ring_doorbell;
    cbs.set_voice = cb_set_voice;
    cbs.on_state_change = cb_on_state_change;
    cbs.on_emotion_change = cb_on_emotion_change;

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
        if (err != ESP_OK) return err;
    }
    if (tasks_started_) return ESP_OK;

    Tick1s();

    if (!s_lvgl_task) {
        xTaskCreatePinnedToCoreWithCaps(lvgl_task_fn, "app_lvgl", 6144, nullptr, 4, &s_lvgl_task, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_status_task) {
        xTaskCreatePinnedToCore(status_task_fn, "app_status", 4096, nullptr, 3, &s_status_task, 0);
    }
    tasks_started_ = true;
    return ESP_OK;
}

esp_err_t Application::Run() { return GetInstance().StartTasks(); }

AppState Application::GetState() const {
    if (s_state_mtx) {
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
    st.wake_word_active = xiaozhi_is_wake_word_active();
    return st;
}

void Application::OnDoorEvent(DoorUiEvent evt, const char* actor, const char* detail) {
    uint32_t dur = (evt == DoorUiEvent::DoorbellRung) ? DOOR_ALERT_BELL_MS : DOOR_ALERT_DEFAULT_MS;
    ui_lcd_show_door_alert(evt, actor, detail, dur);

    int64_t until = now_ms() + static_cast<int64_t>(dur);
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        state_ = AppState::DoorEvent;
        door_event_until_ms_ = until;
        xSemaphoreGive(s_state_mtx);
    }
}

void Application::OnXiaozhiStateChanged(XiaozhiState state, const char* subtitle) {
    ui_lcd_set_xiaozhi_state(state, subtitle);
    AppState mapped = MapXiaozhiState(state);
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        base_state_ = mapped;
        if (state_ != AppState::DoorEvent) state_ = mapped;
        xSemaphoreGive(s_state_mtx);
    }
}

void Application::OnXiaozhiEmotionChanged(XiaozhiEmotion emotion) {
    ui_lcd_set_emotion(emotion);
}

void Application::Tick1s() {
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        if (state_ == AppState::DoorEvent && now_ms() >= door_event_until_ms_) {
            state_ = base_state_;
        }
        xSemaphoreGive(s_state_mtx);
    }

    door_tick_schedule_latch();

    DoorStatus status = GetEnrichedStatus();
    static bool s_prev_sta = false;
    if (status.sta_connected && !s_prev_sta && !status.xiaozhi_connected) {
        static XiaozhiConfig s_xz = {};
        if (door_get_xiaozhi_config(&s_xz) == ESP_OK) {
            xiaozhi_apply_runtime_config(s_xz.ota_url, s_xz.ws_url, s_xz.volume, s_xz.brightness,
                                         s_xz.wake_word_enabled, s_xz.aec_enabled, s_xz.follow_up_sec);
        }
    }
    s_prev_sta = status.sta_connected;

    BatteryStatus batt = {};
    if (board_pmic_get_battery(&batt) != ESP_OK) {
        batt.percent = 100;
        batt.usb_powered = true;
    }
    ui_lcd_update_status(&status, &batt);

    bool ap_active = wifi_dual_is_ap_active();
    if (ap_active && !dns_captive_is_running()) {
        dns_captive_start();
    } else if (!ap_active && dns_captive_is_running()) {
        dns_captive_stop();
    }
}
