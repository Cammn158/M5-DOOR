#include "application.h"

#include <algorithm>
#include <cstring>
#include <ctime>

#include "board_hal.h"
#include "contracts/assist_bridge.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "iot/now_hub.h"
#include "nvs.h"
#include "lab_door/nuc_hub_client.h"
#include "net_portal/dns_captive_server.h"
#include "net_portal/wifi_dual_manager.h"
#include "ui_lcd_bridge.h"

namespace {

constexpr const char* TAG = "app_4b";
constexpr const char* NVS_NS_PANEL = "panel_ui";
constexpr const char* NVS_KEY_HANDS_FREE = "hands_free";
constexpr const char* NVS_KEY_NAME_REQUIRED = "need_name";
constexpr const char* NVS_KEY_PHONE_MODE = "phone_mode";
constexpr const char* NVS_KEY_SNAKE_BEST = "snake_best";
constexpr uint32_t LVGL_LOOP_PERIOD_MS = 20;
constexpr uint32_t STATUS_LOOP_PERIOD_MS = 1000;
constexpr uint32_t DOOR_ALERT_DEFAULT_MS = 3000;
constexpr uint32_t DOOR_ALERT_BELL_MS = 15000;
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

// Flash-safe: defer NVS write to app_status (internal SRAM stack)
esp_err_t cb_set_door_latch(bool enabled) {
    Application::GetInstance().RequestSaveLatchMode(enabled);
    return ESP_OK;
}

void cb_get_panel_state(XiaozhiPanelState* out) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));
    uint8_t bright = 90, vol = 80;
    door_get_display_audio(&bright, &vol);
    out->brightness = bright;
    out->volume = vol;
    auto& app = Application::GetInstance();
    out->focus_active = app.IsFocusModeActive();
    out->focus_remaining_sec = app.GetFocusRemainingSec();
    out->night_mode_active = app.IsNightModeActive();
    BatteryStatus batt = {};
    if (board_pmic_get_battery(&batt) == ESP_OK) {
        out->battery_percent = batt.percent;
        out->usb_powered = batt.usb_powered;
    } else {
        out->battery_percent = 100;
        out->usb_powered = true;
    }
    EyesConfig ecfg = {};
    if (door_get_eyes_config(&ecfg) == ESP_OK) {
        out->eyes_style = ecfg.style;
    }
    out->latch_mode = door_get_latch_mode();
    out->latched_open = door_is_latched_open();
}

esp_err_t cb_set_audio_display(int volume, int brightness) {
    auto& app = Application::GetInstance();
    if (volume >= 0) {
        uint8_t v = static_cast<uint8_t>(std::clamp(volume, 0, 100));
        board_audio_set_volume(v);
        app.RequestSaveVolume(v);
    }
    if (brightness >= 0) {
        uint8_t b = static_cast<uint8_t>(std::clamp(brightness, 10, 100));
        board_lcd_set_brightness(b);
        app.NotifyManualBrightness(b);
        app.RequestSaveBrightness(b);
    }
    return ESP_OK;
}

esp_err_t cb_adjust_audio_display(int volume_delta, int brightness_delta, uint8_t* out_vol, uint8_t* out_bright) {
    uint8_t cur_b = 90, cur_v = 80;
    auto& app = Application::GetInstance();
    app.GetEffectiveDisplayAudio(&cur_b, &cur_v);
    if (volume_delta != 0) {
        int next_v = std::clamp(static_cast<int>(cur_v) + volume_delta, 0, 100);
        cur_v = static_cast<uint8_t>(next_v);
        board_audio_set_volume(cur_v);
        app.RequestSaveVolume(cur_v);
    }
    if (brightness_delta != 0) {
        int next_b = std::clamp(static_cast<int>(cur_b) + brightness_delta, 10, 100);
        cur_b = static_cast<uint8_t>(next_b);
        board_lcd_set_brightness(cur_b);
        app.NotifyManualBrightness(cur_b);
        app.RequestSaveBrightness(cur_b);
    }
    if (out_vol) *out_vol = cur_v;
    if (out_bright) *out_bright = cur_b;
    return ESP_OK;
}

esp_err_t cb_switch_screen(const char* screen_name) {
    if (!screen_name || !screen_name[0]) return ESP_ERR_INVALID_ARG;
    Application::GetInstance().NotifyUserInteraction();
    if (std::strcmp(screen_name, "eyes") == 0) {
        ui_lcd_hide_qr();
        ui_lcd_show_eyes();
        return ESP_OK;
    }
    if (std::strcmp(screen_name, "clock") == 0) {
        ui_lcd_hide_qr();
        ui_lcd_show_clock();
        return ESP_OK;
    }
    if (std::strcmp(screen_name, "dashboard") == 0) {
        ui_lcd_hide_qr();
        ui_lcd_show_dashboard();
        return ESP_OK;
    }
    if (std::strcmp(screen_name, "qr") == 0) {
        ui_lcd_open_context_qr();
        return ESP_OK;
    }
    return ESP_ERR_INVALID_ARG;
}

esp_err_t cb_set_focus_mode(bool enabled, uint32_t duration_sec) {
    Application::GetInstance().SetFocusMode(enabled, duration_sec);
    return ESP_OK;
}

// Flash-safe: apply EyesConfig to LVGL immediately, defer NVS persistence to app_status
esp_err_t cb_set_eyes_expression(XiaozhiEmotion emotion, int style, uint32_t duration_ms) {
    auto& app = Application::GetInstance();
    app.NotifyUserInteraction();
    if (style >= 0 && style <= 4) {
        EyesConfig ecfg = {};
        if (door_get_eyes_config(&ecfg) == ESP_OK) {
            ecfg.style = static_cast<uint8_t>(style);
            ui_lcd_set_eyes_config(&ecfg);
            app.RequestSaveEyesStyle(ecfg.style);
        }
    }
    ui_lcd_hide_qr();
    ui_lcd_test_emotion(emotion, (duration_ms > 0) ? duration_ms : 8000U);
    return ESP_OK;
}

size_t cb_get_recent_logs(AccessLogEntry* out_entries, size_t max_entries) {
    return door_logs_get_recent(out_entries, max_entries);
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

    nvs_handle_t nvs = 0;
    if (nvs_open(NVS_NS_PANEL, NVS_READONLY, &nvs) == ESP_OK) {
        uint8_t on = 1;
        if (nvs_get_u8(nvs, NVS_KEY_HANDS_FREE, &on) == ESP_OK) xiaozhi_set_hands_free(on != 0);
        if (nvs_get_u8(nvs, NVS_KEY_NAME_REQUIRED, &on) == ESP_OK) xiaozhi_set_name_required(on != 0);
        if (nvs_get_u8(nvs, NVS_KEY_PHONE_MODE, &on) == ESP_OK) ui_lcd_set_phone_mode(on != 0);
        uint16_t best = 0;
        if (nvs_get_u16(nvs, NVS_KEY_SNAKE_BEST, &best) == ESP_OK) ui_lcd_set_snake_best(best);
        nvs_close(nvs);
    }

    door_register_event_callback(cb_on_door_event);

    XiaozhiReadOnlyCallbacks cbs = {};
    cbs.get_status = cb_get_status;
    cbs.get_week_schedule = cb_get_week_schedule;
    cbs.ring_doorbell = cb_ring_doorbell;
    cbs.unlock_door = cb_unlock_door;
    cbs.lock_door = cb_lock_door;
    cbs.set_door_latch = cb_set_door_latch;
    cbs.get_panel_state = cb_get_panel_state;
    cbs.set_audio_display = cb_set_audio_display;
    cbs.adjust_audio_display = cb_adjust_audio_display;
    cbs.switch_screen = cb_switch_screen;
    cbs.set_focus_mode = cb_set_focus_mode;
    cbs.set_eyes_expression = cb_set_eyes_expression;
    cbs.list_devices = now_hub_list;
    cbs.control_device = now_hub_control;
    cbs.get_recent_logs = cb_get_recent_logs;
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
        xTaskCreatePinnedToCoreWithCaps(lvgl_task_fn, "app_lvgl", 8192, nullptr, 2, &s_lvgl_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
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
    st.iot_online = static_cast<uint8_t>(now_hub_online_count());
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

void Application::GetEffectiveDisplayAudio(uint8_t* out_brightness, uint8_t* out_volume) const {
    uint8_t b = 90, v = 80;
    door_get_display_audio(&b, &v);
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        if (pending_save_brightness_ >= 0) b = static_cast<uint8_t>(pending_save_brightness_);
        if (pending_save_volume_ >= 0) v = static_cast<uint8_t>(pending_save_volume_);
        xSemaphoreGive(s_state_mtx);
    }
    if (out_brightness) *out_brightness = b;
    if (out_volume) *out_volume = v;
}

void Application::RequestSaveLatchMode(bool enabled) {
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        pending_save_latch_ = enabled ? 1 : 0;
        xSemaphoreGive(s_state_mtx);
    }
}

void Application::SetHandsFree(bool enabled) {
    xiaozhi_set_hands_free(enabled);
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        pending_save_hands_free_ = enabled ? 1 : 0;
        xSemaphoreGive(s_state_mtx);
    }
}

void Application::SetNameRequired(bool required) {
    xiaozhi_set_name_required(required);
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        pending_save_name_required_ = required ? 1 : 0;
        xSemaphoreGive(s_state_mtx);
    }
}

void Application::SetPhoneMode(bool on) {
    ui_lcd_set_phone_mode(on);
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        pending_save_phone_mode_ = on ? 1 : 0;
        xSemaphoreGive(s_state_mtx);
    }
}

void Application::SaveSnakeBest(uint16_t score) {
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        pending_save_snake_best_ = score;
        xSemaphoreGive(s_state_mtx);
    }
}

void Application::RequestSaveEyesStyle(uint8_t style) {
    if (style > 4) return;
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        pending_save_eyes_style_ = style;
        xSemaphoreGive(s_state_mtx);
    }
}

void Application::SetFocusMode(bool enabled, uint32_t duration_sec) {
    uint32_t rem_sec = 0;
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        if (enabled) {
            uint32_t dur = (duration_sec > 0) ? duration_sec : 1800U;
            focus_active_ = true;
            focus_until_ms_ = now_ms() + static_cast<int64_t>(dur) * 1000LL;
            rem_sec = dur;
        } else {
            focus_active_ = false;
            focus_until_ms_ = 0;
            rem_sec = 0;
        }
        xSemaphoreGive(s_state_mtx);
    }
    xiaozhi_set_focus_mode(enabled);
    door_set_quiet_mode(enabled);
    ui_lcd_set_focus_mode(enabled, rem_sec);
    ESP_LOGI(TAG, "Focus Mode %s (%us)", enabled ? "ON" : "OFF", static_cast<unsigned>(rem_sec));
}

void Application::ToggleFocusMode(uint32_t duration_sec) {
    SetFocusMode(!IsFocusModeActive(), duration_sec);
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
    assist_on_door_event(evt);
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

    // Persist deferred slider & MCP NVS changes on app_status (internal SRAM stack, flash-safe)
    int save_b = -1;
    int save_v = -1;
    int save_latch = -1;
    int save_style = -1;
    int save_hands_free = -1;
    int save_name_required = -1;
    int save_phone_mode = -1;
    int save_snake_best = -1;
    if (s_state_mtx) {
        xSemaphoreTake(s_state_mtx, portMAX_DELAY);
        save_b = pending_save_brightness_;
        save_v = pending_save_volume_;
        save_latch = pending_save_latch_;
        save_style = pending_save_eyes_style_;
        pending_save_brightness_ = -1;
        pending_save_volume_ = -1;
        pending_save_latch_ = -1;
        pending_save_eyes_style_ = -1;
        save_hands_free = pending_save_hands_free_;
        pending_save_hands_free_ = -1;
        save_name_required = pending_save_name_required_;
        pending_save_name_required_ = -1;
        save_phone_mode = pending_save_phone_mode_;
        pending_save_phone_mode_ = -1;
        save_snake_best = pending_save_snake_best_;
        pending_save_snake_best_ = -1;
        xSemaphoreGive(s_state_mtx);
    }
    if (save_b >= 0 || save_v >= 0) {
        door_set_display_audio(save_b, save_v);
    }
    assist_tick_1s();
    if (save_hands_free >= 0 || save_name_required >= 0 || save_phone_mode >= 0 || save_snake_best >= 0) {
        nvs_handle_t h = 0;
        esp_err_t err = nvs_open(NVS_NS_PANEL, NVS_READWRITE, &h);
        if (err == ESP_OK) {
            if (save_hands_free >= 0) err = nvs_set_u8(h, NVS_KEY_HANDS_FREE, static_cast<uint8_t>(save_hands_free));
            if (err == ESP_OK && save_name_required >= 0) {
                err = nvs_set_u8(h, NVS_KEY_NAME_REQUIRED, static_cast<uint8_t>(save_name_required));
            }
            if (err == ESP_OK && save_phone_mode >= 0) {
                err = nvs_set_u8(h, NVS_KEY_PHONE_MODE, static_cast<uint8_t>(save_phone_mode));
            }
            if (err == ESP_OK && save_snake_best >= 0) {
                err = nvs_set_u16(h, NVS_KEY_SNAKE_BEST, static_cast<uint16_t>(save_snake_best));
            }
            if (err == ESP_OK) err = nvs_commit(h);
            nvs_close(h);
        }
        if (err != ESP_OK) ESP_LOGE(TAG, "Saving hands-free failed: %s", esp_err_to_name(err));
    }
    if (save_latch >= 0) {
        door_set_latch_mode(save_latch == 1);
    }
    if (save_style >= 0 && save_style <= 4) {
        EyesConfig ecfg = {};
        if (door_get_eyes_config(&ecfg) == ESP_OK) {
            ecfg.style = static_cast<uint8_t>(save_style);
            door_set_eyes_config(&ecfg);
        }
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
