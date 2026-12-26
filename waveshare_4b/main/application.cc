#include "application.h"

#include <algorithm>
#include <ctime>

#include "board_hal.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "lab_door/nuc_hub_client.h"
#include "net_portal/dns_captive_server.h"
#include "net_portal/wifi_dual_manager.h"
#include "ui_lcd_bridge.h"

namespace {

constexpr const char* TAG = "app_4b";
constexpr uint32_t LVGL_LOOP_PERIOD_MS = 20;
constexpr uint32_t STATUS_LOOP_PERIOD_MS = 1000;
constexpr uint32_t DOOR_ALERT_DEFAULT_MS = 3000;
constexpr uint32_t DOOR_ALERT_BELL_MS = 6000;
constexpr uint8_t NIGHT_DIM_BRIGHTNESS = 25;
constexpr uint8_t NIGHT_WAKE_BRIGHTNESS = 85;
constexpr int64_t NIGHT_WAKE_HOLD_MS = 12000;

SemaphoreHandle_t s_state_mtx = nullptr;
TaskHandle_t s_lvgl_task = nullptr;
TaskHandle_t s_status_task = nullptr;

int64_t now_ms() { return esp_timer_get_time() / 1000LL; }

bool is_in_night_hours(const struct tm& t) {
    if ((t.tm_year + 1900) < 2020) return false;
    if (t.tm_hour >= 22) return true;
    if (t.tm_hour < 6) return true;
    if (t.tm_hour == 6 && t.tm_min < 30) return true;
    return false;
}

DoorStatus cb_get_status(void) { return door_get_status(); }
void cb_get_week_schedule(DaySchedule out_days[7], bool* out_lockdown) { door_get_schedule(out_days, out_lockdown); }
esp_err_t cb_ring_doorbell(const char* message) { return door_ring_bell("Xiaozhi AI", message); }
esp_err_t cb_unlock_door(const char* actor) {
    return door_desk_unlock_async((actor && actor[0] != '\0') ? actor : "Xiaozhi AI");
}
esp_err_t cb_lock_door(const char* actor) {
    return door_desk_lock_async((actor && actor[0] != '\0') ? actor : "Xiaozhi AI");
}

void cb_on_state_change(XiaozhiState state, const char* subtitle) {
    Application::GetInstance().OnXiaozhiStateChanged(state, subtitle);
}

void cb_on_emotion_change(XiaozhiEmotion emotion) {
    Application::GetInstance().OnXiaozhiEmotionChanged(emotion);
}

void cb_on_tool_activity(const char* tool_name, bool active) {
    Application::GetInstance().OnXiaozhiToolActivity(tool_name, active);
}

bool cb_is_sta_connected(void) {
    return wifi_dual_is_sta_connected();
}

void cb_on_prepare_network(void) {
    nuc_hub_release_sync_socket();
}

void cb_on_door_event(DoorUiEvent evt, const char* actor, const char* detail) {
    Application::GetInstance().OnDoorEvent(evt, actor, detail);
}

void lvgl_task_fn(void* /*arg*/) {
    ESP_LOGI(TAG, "LVGL 480x480 task started on Core %d", xPortGetCoreID());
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
        case XiaozhiState::Connecting:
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

    XiaozhiConfig xz_cfg = {};
    if (door_get_xiaozhi_config(&xz_cfg) == ESP_OK) {
        day_brightness_ = std::clamp<uint8_t>(xz_cfg.brightness, 10, 100);
    }

    door_register_event_callback(cb_on_door_event);

    XiaozhiReadOnlyCallbacks cbs = {};
    cbs.get_status = cb_get_status;
    cbs.get_week_schedule = cb_get_week_schedule;
    cbs.ring_doorbell = cb_ring_doorbell;
    cbs.unlock_door = cb_unlock_door;
    cbs.lock_door = cb_lock_door;
    cbs.on_state_change = cb_on_state_change;
    cbs.on_emotion_change = cb_on_emotion_change;
    cbs.on_tool_activity = cb_on_tool_activity;
    cbs.is_sta_connected = cb_is_sta_connected;
    cbs.on_prepare_network = cb_on_prepare_network;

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
        xTaskCreatePinnedToCoreWithCaps(lvgl_task_fn, "app_lvgl", 6144, nullptr, 2, &s_lvgl_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_status_task) {
        xTaskCreatePinnedToCore(status_task_fn, "app_status", 6144, nullptr, 3, &s_status_task, 0);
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

void Application::NotifyUserInteraction() {
    bool wake_now = false;
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        if (night_window_active_) {
            night_wake_until_ms_ = now_ms() + NIGHT_WAKE_HOLD_MS;
            if (night_dimmed_) {
                night_dimmed_ = false;
                wake_now = true;
            }
        }
        xSemaphoreGive(s_state_mtx);
    }
    if (wake_now) {
        board_lcd_set_brightness(NIGHT_WAKE_BRIGHTNESS);
    }
}

void Application::NotifyManualBrightness(uint8_t percent) {
    uint8_t clamped = std::clamp<uint8_t>(percent, 10, 100);
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        if (night_window_active_) {
            night_wake_until_ms_ = now_ms() + 60000;
            night_dimmed_ = false;
        } else {
            day_brightness_ = clamped;
        }
        xSemaphoreGive(s_state_mtx);
    }
}

void Application::RequestSaveBrightness(uint8_t percent) {
    uint8_t clamped = std::clamp<uint8_t>(percent, 10, 100);
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        pending_save_brightness_ = clamped;
        xSemaphoreGive(s_state_mtx);
    }
}

void Application::RequestSaveVolume(uint8_t percent) {
    uint8_t clamped = std::clamp<uint8_t>(percent, 0, 100);
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        pending_save_volume_ = clamped;
        xSemaphoreGive(s_state_mtx);
    }
}

void Application::ToggleFocusMode(uint32_t duration_sec) {
    bool next_active = false;
    uint32_t rem_sec = 0;
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        if (focus_active_) {
            focus_active_ = false;
            focus_until_ms_ = 0;
            next_active = false;
            rem_sec = 0;
        } else {
            uint32_t dur = (duration_sec > 0) ? duration_sec : 1800U;
            focus_active_ = true;
            focus_until_ms_ = now_ms() + static_cast<int64_t>(dur) * 1000LL;
            next_active = true;
            rem_sec = dur;
        }
        xSemaphoreGive(s_state_mtx);
    }
    xiaozhi_set_focus_mode(next_active);
    door_set_quiet_mode(next_active);
    ui_lcd_set_focus_mode(next_active, rem_sec);
    ESP_LOGI(TAG, "Focus Mode %s (%us)", next_active ? "ON" : "OFF", static_cast<unsigned>(rem_sec));
}

bool Application::IsFocusModeActive() const {
    if (!s_state_mtx) return focus_active_;
    xSemaphoreTake(s_state_mtx, portMAX_DELAY);
    bool a = focus_active_;
    xSemaphoreGive(s_state_mtx);
    return a;
}

uint32_t Application::GetFocusRemainingSec() const {
    if (!s_state_mtx) return 0;
    xSemaphoreTake(s_state_mtx, portMAX_DELAY);
    uint32_t rem = 0;
    if (focus_active_ && focus_until_ms_ > 0) {
        int64_t diff = focus_until_ms_ - now_ms();
        if (diff > 0) rem = static_cast<uint32_t>((diff + 999LL) / 1000LL);
    }
    xSemaphoreGive(s_state_mtx);
    return rem;
}

void Application::SetAutoNightModeEnabled(bool enabled) {
    bool restore = false;
    uint8_t restore_b = 90;
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        auto_night_enabled_ = enabled;
        if (!enabled && night_window_active_) {
            night_window_active_ = false;
            night_dimmed_ = false;
            restore = true;
            restore_b = day_brightness_;
        }
        xSemaphoreGive(s_state_mtx);
    }
    if (restore) {
        board_lcd_set_brightness(restore_b);
        ui_lcd_set_night_mode(false);
    }
}

bool Application::IsNightModeActive() const {
    if (!s_state_mtx) return night_window_active_;
    xSemaphoreTake(s_state_mtx, portMAX_DELAY);
    bool n = night_window_active_;
    xSemaphoreGive(s_state_mtx);
    return n;
}

void Application::OnDoorEvent(DoorUiEvent evt, const char* actor, const char* detail) {
    NotifyUserInteraction();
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
    if (state == XiaozhiState::Connecting || state == XiaozhiState::Listening ||
        state == XiaozhiState::Thinking || state == XiaozhiState::Speaking ||
        state == XiaozhiState::FollowUp) {
        NotifyUserInteraction();
    }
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

void Application::OnXiaozhiToolActivity(const char* tool_name, bool active) {
    ui_lcd_set_xiaozhi_tool(tool_name, active);
}

void Application::UpdateNightAndFocus1s() {
    const int64_t t_ms = now_ms();

    // 1. Focus Mode 30m countdown
    bool focus_expired = false;
    bool focus_now = false;
    uint32_t focus_rem = 0;
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        if (focus_active_) {
            if (t_ms >= focus_until_ms_) {
                focus_active_ = false;
                focus_until_ms_ = 0;
                focus_expired = true;
            } else {
                focus_now = true;
                focus_rem = static_cast<uint32_t>((focus_until_ms_ - t_ms + 999LL) / 1000LL);
            }
        }
        xSemaphoreGive(s_state_mtx);
    }
    if (focus_expired) {
        xiaozhi_set_focus_mode(false);
        door_set_quiet_mode(false);
        ui_lcd_set_focus_mode(false, 0);
        ESP_LOGI(TAG, "Focus Mode 30m expired -> restored Wake Word & Doorbell");
    } else if (focus_now) {
        ui_lcd_set_focus_mode(true, focus_rem);
    }

    // 2. Auto Night Mode (22:00..06:30 via PCF85063 RTC)
    struct tm tm_now = {};
    bool rtc_ok = (board_rtc_get(&tm_now) == ESP_OK);
    bool in_night = rtc_ok && is_in_night_hours(tm_now);
    bool ai_busy = xiaozhi_is_session_busy();

    int set_bright = -1;
    int set_night_ui = -1;

    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        if (auto_night_enabled_) {
            if (in_night && !night_window_active_) {
                night_window_active_ = true;
                set_night_ui = 1;
                if (!ai_busy && t_ms >= night_wake_until_ms_) {
                    night_dimmed_ = true;
                    set_bright = NIGHT_DIM_BRIGHTNESS;
                }
            } else if (!in_night && night_window_active_) {
                night_window_active_ = false;
                night_dimmed_ = false;
                night_wake_until_ms_ = 0;
                set_night_ui = 0;
                set_bright = day_brightness_;
            } else if (night_window_active_) {
                if (!ai_busy && !night_dimmed_ && t_ms >= night_wake_until_ms_) {
                    night_dimmed_ = true;
                    set_bright = NIGHT_DIM_BRIGHTNESS;
                }
            }
        }
        xSemaphoreGive(s_state_mtx);
    }

    if (set_night_ui >= 0) {
        ui_lcd_set_night_mode(set_night_ui == 1);
    }
    if (set_bright >= 0) {
        board_lcd_set_brightness(static_cast<uint8_t>(set_bright));
    }
}

void Application::Tick1s() {
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        if (state_ == AppState::DoorEvent && now_ms() >= door_event_until_ms_) {
            state_ = base_state_;
        }
        xSemaphoreGive(s_state_mtx);
    }

    // Persist deferred slider changes on app_status (internal SRAM stack, flash-safe)
    int save_b = -1;
    int save_v = -1;
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        save_b = pending_save_brightness_;
        save_v = pending_save_volume_;
        pending_save_brightness_ = -1;
        pending_save_volume_ = -1;
        xSemaphoreGive(s_state_mtx);
    }
    if (save_b >= 0 || save_v >= 0) {
        door_set_display_audio(save_b, save_v);
    }

    UpdateNightAndFocus1s();
    door_tick_schedule_latch();

    DoorStatus status = GetEnrichedStatus();
    static bool s_prev_sta = false;
    if (status.sta_connected && !s_prev_sta && !status.xiaozhi_connected) {
        static XiaozhiConfig s_xz = {};
        if (door_get_xiaozhi_config(&s_xz) == ESP_OK) {
            xiaozhi_apply_runtime_config(s_xz.ota_url, s_xz.ws_url, s_xz.volume, s_xz.brightness,
                                         s_xz.wake_word_enabled, s_xz.aec_enabled, s_xz.follow_up_sec);
            xiaozhi_apply_wake_config(s_xz.wake_word_enabled, s_xz.aec_enabled,
                                      s_xz.wake_mode, s_xz.wake_model,
                                      s_xz.wake_phrase, s_xz.wake_sensitivity);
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
