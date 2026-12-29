#include "ui_lcd_bridge.h"

#include <cstdio>
#include <cstring>

#include "application.h"
#include "contracts/assist_bridge.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lab_door/nuc_hub_client.h"
#include "lvgl.h"
#include "screen_alarm.h"
#include "screen_clock.h"
#include "screen_dashboard.h"
#include "screen_door_alert.h"
#include "screen_eyes.h"
#include "screen_music.h"
#include "screen_phone.h"
#include "screen_qr.h"
#include "screen_quick_drawer.h"
#include "ui_lcd_internal.h"

namespace {

enum class UiFace : uint8_t {
    Eyes = 0,
    Clock = 1,
    Dashboard = 2,
    Music = 3,  // only reachable while there is music
    Phone = 4,  // the home screen in phone mode, instead of the eyes
};

struct PendingUiUpdates {
    bool dirty_status = false;
    DoorStatus status = {};
    BatteryStatus batt = {};
    bool has_status = false;
    bool has_batt = false;

    bool dirty_xz = false;
    XiaozhiState xz_state = XiaozhiState::Idle;
    char xz_sub[160] = {};

    bool dirty_tool = false;
    char tool_name[48] = {};
    bool tool_active = false;

    bool dirty_emotion = false;
    XiaozhiEmotion emotion = XiaozhiEmotion::Neutral;

    bool dirty_eyes_cfg = false;
    EyesConfig eyes_cfg = {};

    bool dirty_test_emotion = false;
    XiaozhiEmotion test_emotion = XiaozhiEmotion::Neutral;
    uint32_t test_emotion_duration_ms = 4000;

    bool dirty_show_dash = false;
    bool dirty_show_eyes = false;
    bool dirty_show_clock = false;

    bool dirty_focus = false;
    bool focus_active = false;
    uint32_t focus_rem_sec = 0;

    bool dirty_night = false;
    bool night_active = false;

    bool dirty_phone = false;
    bool phone_mode = false;

    bool dirty_context_qr = false;
    bool dirty_qr_show = false;
    bool dirty_qr_hide = false;
    char qr_ssid[40] = {};
    char qr_pass[72] = {};
    char qr_url[96] = {};

    bool dirty_alert = false;
    DoorUiEvent alert_evt = DoorUiEvent::UnlockOk;
    char alert_actor[48] = {};
    char alert_detail[96] = {};
    uint32_t alert_duration_ms = 3000;
};

SemaphoreHandle_t g_ui_mtx = nullptr;
PendingUiUpdates g_pending;
lv_obj_t* g_eyes_scr = nullptr;
lv_obj_t* g_clock_scr = nullptr;
lv_obj_t* g_dash_scr = nullptr;
lv_obj_t* g_music_scr = nullptr;
lv_obj_t* g_phone_scr = nullptr;
bool g_phone_mode = false;
int g_snake_best = 0;
UiFace g_cur_face = UiFace::Eyes;
bool g_initialized = false;
bool g_ai_auto_switched = false;
UiFace g_ai_return_face = UiFace::Eyes;
int64_t g_ai_return_at_ms = 0;
int64_t g_ai_focus_suppress_until_ms = 0;

DoorStatus g_cached_status = {};
bool g_has_cached_status = false;
bool g_focus_active = false;
uint32_t g_focus_rem_sec = 0;
bool g_night_active = false;

AssistView g_assist = {};
bool g_music_on = false;          // there is something to show on the music face
bool g_music_wanted = false;      // it just started: show it when the conversation is over
UiFace g_music_return_face = UiFace::Eyes;
XiaozhiState g_xz_state = XiaozhiState::Idle;
uint32_t g_sync_count = 0;

int64_t g_bell_edge_until_ms = 0;
int64_t g_unlock_edge_until_ms = 0;
int64_t g_denied_edge_until_ms = 0;

int64_t now_ms() { return esp_timer_get_time() / 1000LL; }

lv_obj_t* screen_for_face(UiFace face) {
    switch (face) {
        case UiFace::Clock:     return g_clock_scr;
        case UiFace::Dashboard: return g_dash_scr;
        case UiFace::Music:     return g_music_scr;
        case UiFace::Phone:     return g_phone_scr;
        default:                return g_eyes_scr;
    }
}

UiFace home_face() { return g_phone_mode ? UiFace::Phone : UiFace::Eyes; }

void switch_to_face(UiFace target, lv_scr_load_anim_t anim, uint32_t anim_ms) {
    if (target == UiFace::Music && !g_music_on) target = g_music_return_face;
    lv_obj_t* scr = screen_for_face(target);
    if (!scr) return;
    screen_quick_drawer_hide();
    screen_qr_hide();
    g_cur_face = target;
    if (target == UiFace::Dashboard) {
        screen_dashboard_touch_activity();
    }
    if (lv_scr_act() != scr) {
        lv_scr_load_anim(scr, anim, anim_ms, 0, false);
    }
}

void open_context_qr_on_lvgl(void) {
    screen_quick_drawer_hide();
    WifiConfig wcfg = {};
    door_get_wifi_config(&wcfg);
    DoorStatus st = g_has_cached_status ? g_cached_status : door_get_status();

    const char* ssid = wcfg.ap_ssid[0] ? wcfg.ap_ssid : DEFAULT_AP_SETUP_SSID;
    const char* pass = wcfg.ap_pass[0] ? wcfg.ap_pass : DEFAULT_AP_SETUP_PASS;
    char url[64] = {};
    if (st.sta_connected && st.sta_ip[0] != '\0') {
        std::snprintf(url, sizeof(url), "http://%s/admin", st.sta_ip);
        if (wcfg.sta_ssid[0] != '\0') {
            ssid = wcfg.sta_ssid;
            pass = wcfg.sta_pass;
        }
    } else if (st.ap_ip[0] != '\0') {
        std::snprintf(url, sizeof(url), "http://%s/", st.ap_ip);
    } else {
        std::snprintf(url, sizeof(url), "http://192.168.4.1/");
    }
    screen_qr_show(lv_scr_act(), ssid, pass, url);
}

// Music, alarms and reminders: shown on their own, whatever face is on.
void sync_assist() {
    assist_get_view(&g_assist);
    screen_alarm_update(&g_assist);
    const bool on = g_assist.music != AssistMusic::Off || g_assist.problem[0] != '\0';
    if (on != g_music_on) {
        g_music_on = on;
        g_music_wanted = on;
        if (!on && g_cur_face == UiFace::Music) switch_to_face(g_music_return_face, LV_SCR_LOAD_ANIM_FADE_IN, 180);
    }
    screen_music_update(&g_assist);
    char next[sizeof(g_assist.next) + 32] = "";
    if (g_assist.reminders > 1) {
        std::snprintf(next, sizeof(next), LV_SYMBOL_BELL " %s (và %u nữa)", g_assist.next, static_cast<unsigned>(g_assist.reminders - 1));
    } else if (g_assist.reminders == 1) {
        std::snprintf(next, sizeof(next), LV_SYMBOL_BELL " %s", g_assist.next);
    }
    screen_clock_set_reminder(next);
    screen_phone_sync(&g_assist);
    if (g_music_wanted && g_xz_state == XiaozhiState::Idle && !screen_qr_is_open() && !screen_quick_drawer_is_open()) {
        g_music_wanted = false;
        const bool busy = g_cur_face == UiFace::Phone && screen_phone_is_busy();
        if (g_cur_face != UiFace::Music && !busy) {
            g_music_return_face = g_ai_auto_switched ? g_ai_return_face : g_cur_face;
            if (g_music_return_face == UiFace::Music) g_music_return_face = home_face();
            g_ai_auto_switched = false;
            g_ai_return_at_ms = 0;
            switch_to_face(UiFace::Music, LV_SCR_LOAD_ANIM_FADE_IN, 180);
        }
    }
}

void ui_sync_timer_cb(lv_timer_t* /*timer*/) {
    if (!g_ui_mtx || !g_eyes_scr || !g_clock_scr || !g_dash_scr || !g_music_scr || !g_phone_scr) return;

    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    PendingUiUpdates snap = g_pending;
    g_pending.dirty_status = false;
    g_pending.dirty_xz = false;
    g_pending.dirty_tool = false;
    g_pending.dirty_emotion = false;
    g_pending.dirty_eyes_cfg = false;
    g_pending.dirty_test_emotion = false;
    g_pending.dirty_show_dash = false;
    g_pending.dirty_show_eyes = false;
    g_pending.dirty_show_clock = false;
    g_pending.dirty_focus = false;
    g_pending.dirty_night = false;
    g_pending.dirty_phone = false;
    g_pending.dirty_context_qr = false;
    g_pending.dirty_qr_show = false;
    g_pending.dirty_qr_hide = false;
    g_pending.dirty_alert = false;
    xSemaphoreGive(g_ui_mtx);

    if (snap.dirty_eyes_cfg) {
        screen_eyes_apply_config(&snap.eyes_cfg);
        screen_dashboard_set_idle_return_sec(snap.eyes_cfg.idle_return_sec);
    }
    if (snap.dirty_focus) {
        g_focus_active = snap.focus_active;
        g_focus_rem_sec = snap.focus_rem_sec;
        screen_clock_refresh_indicators();
        screen_quick_drawer_refresh_state();
    }
    if (snap.dirty_night) {
        g_night_active = snap.night_active;
        screen_clock_refresh_indicators();
    }
    if (snap.dirty_phone && snap.phone_mode != g_phone_mode) {
        g_phone_mode = snap.phone_mode;
        g_ai_auto_switched = false;
        g_ai_return_at_ms = 0;
        g_music_return_face = home_face();
        screen_phone_home();
        switch_to_face(home_face(), LV_SCR_LOAD_ANIM_FADE_IN, 180);
    }
    if (snap.dirty_show_dash) {
        g_ai_auto_switched = false;
        g_ai_return_at_ms = 0;
        g_ai_focus_suppress_until_ms = now_ms() + 15000;
        switch_to_face(UiFace::Dashboard, LV_SCR_LOAD_ANIM_FADE_IN, 140);
    } else if (snap.dirty_show_clock) {
        g_ai_auto_switched = false;
        g_ai_return_at_ms = 0;
        g_ai_focus_suppress_until_ms = now_ms() + 15000;
        switch_to_face(UiFace::Clock, LV_SCR_LOAD_ANIM_FADE_IN, 140);
    } else if (snap.dirty_show_eyes) {
        g_ai_auto_switched = false;
        g_ai_return_at_ms = 0;
        g_ai_focus_suppress_until_ms = 0;
        switch_to_face(home_face(), LV_SCR_LOAD_ANIM_FADE_IN, 140);
    }
    if (snap.dirty_status) {
        if (snap.has_status) {
            g_cached_status = snap.status;
            g_has_cached_status = true;
        }
        const DoorStatus* st = snap.has_status ? &snap.status : nullptr;
        const BatteryStatus* bt = snap.has_batt ? &snap.batt : nullptr;
        screen_eyes_update_status(st, bt);
        screen_clock_update_status(st, bt);
        screen_dashboard_update_status(st, bt);
        screen_phone_update_status(st, bt);
        screen_quick_drawer_refresh_state();
    }
    if (snap.dirty_xz) {
        g_xz_state = snap.xz_state;
        screen_eyes_set_state(snap.xz_state, snap.xz_sub);
        screen_clock_set_xiaozhi_state(snap.xz_state);
        screen_dashboard_set_xiaozhi_state(snap.xz_state, snap.xz_sub);
        screen_phone_set_xiaozhi_state(snap.xz_state, snap.xz_sub);

        const bool ai_engaging = (snap.xz_state == XiaozhiState::Connecting ||
                                  snap.xz_state == XiaozhiState::Listening);
        if (ai_engaging) {
            g_ai_return_at_ms = 0;
            if (g_cur_face != UiFace::Eyes && g_cur_face != UiFace::Phone && !screen_qr_is_open() && !screen_quick_drawer_is_open() &&
                now_ms() >= g_ai_focus_suppress_until_ms) {
                g_ai_return_face = g_cur_face;
                g_ai_auto_switched = true;
                switch_to_face(UiFace::Eyes, LV_SCR_LOAD_ANIM_NONE, 0);
            }
        } else if (snap.xz_state == XiaozhiState::Idle) {
            if (g_ai_auto_switched && g_cur_face == UiFace::Eyes) {
                g_ai_return_at_ms = now_ms() + 4500;
            }
        } else {
            g_ai_return_at_ms = 0;
        }
    }
    if (snap.dirty_tool) {
        screen_eyes_set_tool_activity(snap.tool_name, snap.tool_active);
    }
    if (g_ai_auto_switched && g_ai_return_at_ms > 0 && now_ms() >= g_ai_return_at_ms) {
        g_ai_return_at_ms = 0;
        g_ai_auto_switched = false;
        if (g_cur_face == UiFace::Eyes && !ui_lcd_is_idle_frozen() && !xiaozhi_is_session_busy()) {
            switch_to_face(g_ai_return_face, LV_SCR_LOAD_ANIM_FADE_IN, 180);
        }
    }
    if (snap.dirty_emotion) {
        screen_eyes_set_emotion(snap.emotion);
    }
    if (snap.dirty_test_emotion) {
        switch_to_face(UiFace::Eyes, LV_SCR_LOAD_ANIM_FADE_IN, 140);
        screen_eyes_test_emotion(snap.test_emotion, snap.test_emotion_duration_ms);
    }
    if (snap.dirty_qr_hide) {
        screen_qr_hide();
    }
    if (snap.dirty_context_qr) {
        open_context_qr_on_lvgl();
    } else if (snap.dirty_qr_show) {
        screen_quick_drawer_hide();
        screen_qr_show(lv_scr_act(), snap.qr_ssid, snap.qr_pass, snap.qr_url);
    }
    if (++g_sync_count % 6 == 0) sync_assist();
    if (snap.dirty_alert) {
        ui_lcd_notify_door_event_edge(snap.alert_evt);
        screen_eyes_on_door_event(snap.alert_evt, snap.alert_actor, snap.alert_detail);
        screen_door_alert_show(lv_layer_top(), snap.alert_evt, snap.alert_actor,
                               snap.alert_detail, snap.alert_duration_ms);
    }
}

}  // namespace

void ui_lcd_nav_next(void) {
    g_ai_auto_switched = false;
    g_ai_return_at_ms = 0;
    if (g_phone_mode) return switch_to_face(UiFace::Phone, LV_SCR_LOAD_ANIM_MOVE_LEFT, 140);
    const uint8_t faces = g_music_on ? 4U : 3U;
    uint8_t idx = (static_cast<uint8_t>(g_cur_face) + 1U) % faces;
    switch_to_face(static_cast<UiFace>(idx), LV_SCR_LOAD_ANIM_MOVE_LEFT, 140);
}

void ui_lcd_nav_prev(void) {
    g_ai_auto_switched = false;
    g_ai_return_at_ms = 0;
    if (g_phone_mode) return switch_to_face(UiFace::Phone, LV_SCR_LOAD_ANIM_MOVE_RIGHT, 140);
    const uint8_t faces = g_music_on ? 4U : 3U;
    uint8_t idx = (static_cast<uint8_t>(g_cur_face) + faces - 1U) % faces;
    switch_to_face(static_cast<UiFace>(idx), LV_SCR_LOAD_ANIM_MOVE_RIGHT, 140);
}

void ui_lcd_open_drawer(void) {
    if (screen_quick_drawer_is_open()) return;
    screen_qr_hide();
    screen_quick_drawer_show(lv_scr_act());
}

void ui_lcd_trigger_context_qr(void) {
    open_context_qr_on_lvgl();
}

bool ui_lcd_unlock_needs_hold(void) {
    return g_has_cached_status && (g_cached_status.lockdown || !g_cached_status.allowed_now);
}

bool ui_lcd_unlock_from_panel(void) {
    esp_err_t err = door_desk_unlock_async("panel_4b");
    if (err == ESP_OK) return true;
    ui_lcd_show_door_alert(DoorUiEvent::UnlockDenied, "Panel 4B",
                           err == ESP_ERR_TIMEOUT ? "Đang xử lý lệnh trước, thử lại sau giây lát"
                                                  : "Không gửi được lệnh mở cửa",
                           2000);
    return false;
}

void ui_lcd_get_display_audio(uint8_t* out_brightness, uint8_t* out_volume) {
    Application::GetInstance().GetEffectiveDisplayAudio(out_brightness, out_volume);
}

AiPillLook ui_lcd_ai_pill_look(void) {
    AiPillLook look = {};
    XiaozhiDeviceInfo info = {};
    xiaozhi_get_device_info(&info);
    if (!info.connected && info.activation_code[0] != '\0') {
        std::snprintf(look.text, sizeof(look.text), "Mã %.6s", info.activation_code);
        look.border = 0xF59E0B;
        look.color = 0xFDE68A;
        return look;
    }
    switch (xiaozhi_get_link()) {
        case XiaozhiLink::Online:
            std::snprintf(look.text, sizeof(look.text), LV_SYMBOL_OK " AI");
            look.border = 0x38BDF8;
            look.color = 0x7DD3FC;
            break;
        case XiaozhiLink::Connecting:
            std::snprintf(look.text, sizeof(look.text), LV_SYMBOL_REFRESH " AI");
            look.border = 0xF59E0B;
            look.color = 0xFDE68A;
            break;
        default:
            std::snprintf(look.text, sizeof(look.text), LV_SYMBOL_CLOSE " AI");
            look.border = 0xEF4444;
            look.color = 0xFCA5A5;
            break;
    }
    return look;
}

bool ui_lcd_is_covered(void) {
    return screen_quick_drawer_is_open() || screen_quick_drawer_is_dragging() || screen_qr_is_open() ||
           screen_door_alert_is_open() || screen_alarm_is_open();
}

void ui_lcd_phone_go(PhoneLink where) {
    const UiFace face = where == PhoneLink::Clock       ? UiFace::Clock
                        : where == PhoneLink::Dashboard ? UiFace::Dashboard
                        : where == PhoneLink::Music     ? UiFace::Music
                                                        : UiFace::Eyes;
    switch_to_face(face, LV_SCR_LOAD_ANIM_FADE_IN, 140);
}

bool ui_lcd_is_phone_mode(void) { return g_phone_mode; }
void ui_lcd_request_phone_mode(bool on) { Application::GetInstance().SetPhoneMode(on); }
int ui_lcd_get_snake_best(void) { return g_snake_best; }
void ui_lcd_save_snake_best(uint16_t score) {
    g_snake_best = score;
    Application::GetInstance().SaveSnakeBest(score);
}
const AssistView* ui_lcd_get_assist(void) { return &g_assist; }

bool ui_lcd_is_idle_frozen(void) {
    if (ui_lcd_is_covered()) return true;
    if (nuc_hub_intercom_is_active()) return true;
    lv_indev_t* indev = lv_indev_get_next(nullptr);
    while (indev) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER &&
            indev->proc.state == LV_INDEV_STATE_PRESSED) {
            return true;
        }
        indev = lv_indev_get_next(indev);
    }
    return false;
}

void ui_lcd_note_user_touch(void) {
    Application::GetInstance().NotifyUserInteraction();
    if (g_cur_face == UiFace::Dashboard) {
        screen_dashboard_touch_activity();
    }
}

void ui_lcd_note_manual_brightness(uint8_t percent) {
    Application::GetInstance().NotifyManualBrightness(percent);
}

void ui_lcd_request_save_brightness(uint8_t percent) {
    Application::GetInstance().RequestSaveBrightness(percent);
}

void ui_lcd_request_save_volume(uint8_t percent) {
    Application::GetInstance().RequestSaveVolume(percent);
}

void ui_lcd_set_hands_free(bool enabled) {
    Application::GetInstance().SetHandsFree(enabled);
}

void ui_lcd_set_name_required(bool required) {
    Application::GetInstance().SetNameRequired(required);
}

void ui_lcd_request_toggle_focus_30m(void) {
    Application::GetInstance().ToggleFocusMode(1800);
}

bool ui_lcd_get_focus_state(uint32_t* out_rem_sec) {
    if (out_rem_sec) *out_rem_sec = g_focus_rem_sec;
    return g_focus_active;
}

bool ui_lcd_is_night_mode(void) {
    return g_night_active;
}

const DoorStatus* ui_lcd_get_cached_status(void) {
    return g_has_cached_status ? &g_cached_status : nullptr;
}

void ui_lcd_notify_door_event_edge(DoorUiEvent evt) {
    int64_t t = now_ms();
    if (evt == DoorUiEvent::DoorbellRung) {
        g_bell_edge_until_ms = t + 15000;
    } else if (evt == DoorUiEvent::UnlockOk || evt == DoorUiEvent::FaceMatched) {
        g_unlock_edge_until_ms = t + 4000;
    } else if (evt == DoorUiEvent::UnlockDenied || evt == DoorUiEvent::FaceDenied) {
        g_denied_edge_until_ms = t + 3000;
    }
}

void ui_lcd_compute_ambient_edge(XiaozhiState xz_state,
                                 uint32_t listen_hex,
                                 uint32_t think_hex,
                                 bool* out_show,
                                 uint32_t* out_color,
                                 lv_opa_t* out_opa) {
    if (!out_show || !out_color || !out_opa) return;
    const int64_t t = now_ms();
    *out_show = false;
    *out_color = 0x38BDF8;
    *out_opa = LV_OPA_COVER;

    if (nuc_hub_intercom_is_active()) {
        *out_show = true;
        *out_color = 0xEF4444;
        *out_opa = ((t / 400) % 2 == 0) ? LV_OPA_COVER : LV_OPA_60;
        return;
    }
    if (t < g_bell_edge_until_ms) {
        *out_show = true;
        *out_color = 0xF59E0B;
        *out_opa = ((t / 250) % 2 == 0) ? LV_OPA_COVER : LV_OPA_20;
        return;
    }
    if (t < g_denied_edge_until_ms) {
        *out_show = true;
        *out_color = 0xEF4444;
        *out_opa = LV_OPA_COVER;
        return;
    }
    if (t < g_unlock_edge_until_ms || (g_has_cached_status && g_cached_status.latched_open)) {
        *out_show = true;
        *out_color = 0x22C55E;
        *out_opa = LV_OPA_COVER;
        return;
    }
    if (xz_state == XiaozhiState::Error) {
        *out_show = true;
        *out_color = 0xEF4444;
        *out_opa = LV_OPA_80;
        return;
    }
    if (xz_state == XiaozhiState::Connecting) {
        *out_show = true;
        *out_color = 0xF59E0B;
        *out_opa = ((t / 280) % 2 == 0) ? LV_OPA_COVER : LV_OPA_40;
        return;
    }
    if (xz_state == XiaozhiState::Listening) {
        *out_show = true;
        *out_color = listen_hex;
        *out_opa = LV_OPA_COVER;
        return;
    }
    if (xz_state == XiaozhiState::FollowUp) {
        *out_show = true;
        *out_color = listen_hex;
        *out_opa = ((t / 500) % 2 == 0) ? LV_OPA_80 : LV_OPA_30;
        return;
    }
    if (xz_state == XiaozhiState::Thinking) {
        *out_show = true;
        *out_color = think_hex;
        *out_opa = LV_OPA_90;
        return;
    }
    if (g_focus_active) {
        *out_show = true;
        *out_color = 0xF59E0B;
        *out_opa = ((t / 900) % 2 == 0) ? LV_OPA_80 : LV_OPA_40;
        return;
    }
}

esp_err_t ui_lcd_init(void) {
    if (g_initialized) return ESP_OK;
    g_ui_mtx = xSemaphoreCreateMutex();
    if (!g_ui_mtx) return ESP_ERR_NO_MEM;

    g_eyes_scr = screen_eyes_create();
    g_clock_scr = screen_clock_create();
    g_dash_scr = screen_dashboard_create();
    g_music_scr = screen_music_create();
    g_phone_scr = screen_phone_create();
    if (!g_eyes_scr || !g_clock_scr || !g_dash_scr || !g_music_scr || !g_phone_scr) return ESP_FAIL;

    EyesConfig init_cfg = {};
    if (door_get_eyes_config(&init_cfg) != ESP_OK) {
        door_get_default_eyes_config(&init_cfg);
    }
    screen_eyes_apply_config(&init_cfg);
    screen_dashboard_set_idle_return_sec(init_cfg.idle_return_sec);

    g_cur_face = UiFace::Eyes;
    lv_scr_load(g_eyes_scr);
    lv_timer_create(ui_sync_timer_cb, 40, nullptr);

    g_initialized = true;
    return ESP_OK;
}

void ui_lcd_update_status(const DoorStatus* status, const BatteryStatus* batt) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    if (status) {
        g_pending.status = *status;
        g_pending.has_status = true;
    }
    if (batt) {
        g_pending.batt = *batt;
        g_pending.has_batt = true;
    }
    g_pending.dirty_status = true;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_set_xiaozhi_state(XiaozhiState state, const char* subtitle) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.xz_state = state;
    std::snprintf(g_pending.xz_sub, sizeof(g_pending.xz_sub), "%s", subtitle ? subtitle : "");
    g_pending.dirty_xz = true;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_set_xiaozhi_tool(const char* tool_name, bool active) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    std::snprintf(g_pending.tool_name, sizeof(g_pending.tool_name), "%s", tool_name ? tool_name : "");
    g_pending.tool_active = active;
    g_pending.dirty_tool = true;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_set_emotion(XiaozhiEmotion emotion) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.emotion = emotion;
    g_pending.dirty_emotion = true;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_set_eyes_config(const EyesConfig* cfg) {
    if (!g_initialized || !g_ui_mtx || !cfg) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.eyes_cfg = *cfg;
    g_pending.dirty_eyes_cfg = true;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_test_emotion(XiaozhiEmotion emotion, uint32_t duration_ms) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.test_emotion = emotion;
    g_pending.test_emotion_duration_ms = (duration_ms > 0) ? duration_ms : 4000;
    g_pending.dirty_test_emotion = true;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_show_dashboard(void) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.dirty_show_dash = true;
    g_pending.dirty_show_eyes = false;
    g_pending.dirty_show_clock = false;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_show_eyes(void) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.dirty_show_eyes = true;
    g_pending.dirty_show_dash = false;
    g_pending.dirty_show_clock = false;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_show_clock(void) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.dirty_show_clock = true;
    g_pending.dirty_show_eyes = false;
    g_pending.dirty_show_dash = false;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_set_focus_mode(bool active, uint32_t remaining_sec) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.focus_active = active;
    g_pending.focus_rem_sec = remaining_sec;
    g_pending.dirty_focus = true;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_set_night_mode(bool active) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.night_active = active;
    g_pending.dirty_night = true;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_set_phone_mode(bool on) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.phone_mode = on;
    g_pending.dirty_phone = true;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_set_snake_best(uint16_t score) { g_snake_best = score; }

void ui_lcd_open_context_qr(void) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.dirty_context_qr = true;
    g_pending.dirty_qr_hide = false;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_show_qr(const char* ssid, const char* pass, const char* url) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    std::snprintf(g_pending.qr_ssid, sizeof(g_pending.qr_ssid), "%s", ssid ? ssid : "");
    std::snprintf(g_pending.qr_pass, sizeof(g_pending.qr_pass), "%s", pass ? pass : "");
    std::snprintf(g_pending.qr_url, sizeof(g_pending.qr_url), "%s", url ? url : "");
    g_pending.dirty_qr_show = true;
    g_pending.dirty_qr_hide = false;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_hide_qr(void) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.dirty_qr_hide = true;
    g_pending.dirty_qr_show = false;
    g_pending.dirty_context_qr = false;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_show_door_alert(DoorUiEvent evt, const char* actor, const char* detail, uint32_t duration_ms) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.alert_evt = evt;
    std::snprintf(g_pending.alert_actor, sizeof(g_pending.alert_actor), "%s", actor ? actor : "");
    std::snprintf(g_pending.alert_detail, sizeof(g_pending.alert_detail), "%s", detail ? detail : "");
    g_pending.alert_duration_ms = duration_ms;
    g_pending.dirty_alert = true;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_show_cam_preview(const char*, const char*) {}
void ui_lcd_update_cam_preview(const uint8_t*, size_t, uint16_t, uint16_t, bool, uint8_t, uint8_t, uint8_t, uint8_t, const char*) {}
void ui_lcd_hide_cam_preview(void) {}
