#include "ui_lcd_bridge.h"

#include <cstdio>
#include <cstring>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lvgl.h"
#include "screen_dashboard.h"
#include "screen_door_alert.h"
#include "screen_eyes.h"
#include "screen_qr.h"

namespace {

struct PendingUiUpdates {
    bool dirty_status = false;
    DoorStatus status = {};
    BatteryStatus batt = {};
    bool has_status = false;
    bool has_batt = false;

    bool dirty_xz = false;
    XiaozhiState xz_state = XiaozhiState::Idle;
    char xz_sub[160] = {};

    bool dirty_emotion = false;
    XiaozhiEmotion emotion = XiaozhiEmotion::Neutral;

    bool dirty_show_dash = false;
    bool dirty_show_eyes = false;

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
lv_obj_t* g_dash_scr = nullptr;
bool g_initialized = false;

void ui_sync_timer_cb(lv_timer_t* /*timer*/) {
    if (!g_ui_mtx || !g_eyes_scr || !g_dash_scr) return;

    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    PendingUiUpdates snap = g_pending;
    g_pending.dirty_status = false;
    g_pending.dirty_xz = false;
    g_pending.dirty_emotion = false;
    g_pending.dirty_show_dash = false;
    g_pending.dirty_show_eyes = false;
    g_pending.dirty_qr_show = false;
    g_pending.dirty_qr_hide = false;
    g_pending.dirty_alert = false;
    xSemaphoreGive(g_ui_mtx);

    if (snap.dirty_show_dash) {
        screen_dashboard_touch_activity();
        lv_scr_load_anim(g_dash_scr, LV_SCR_LOAD_ANIM_FADE_IN, 160, 0, false);
    }
    if (snap.dirty_show_eyes) {
        screen_qr_hide();
        lv_scr_load_anim(g_eyes_scr, LV_SCR_LOAD_ANIM_FADE_IN, 180, 0, false);
    }
    if (snap.dirty_status) {
        const DoorStatus* st = snap.has_status ? &snap.status : nullptr;
        const BatteryStatus* bt = snap.has_batt ? &snap.batt : nullptr;
        screen_eyes_update_status(st, bt);
        screen_dashboard_update_status(st, bt);
    }
    if (snap.dirty_xz) {
        screen_eyes_set_state(snap.xz_state, snap.xz_sub);
        screen_dashboard_set_xiaozhi_state(snap.xz_state, snap.xz_sub);
    }
    if (snap.dirty_emotion) {
        screen_eyes_set_emotion(snap.emotion);
    }
    if (snap.dirty_qr_hide) {
        screen_qr_hide();
    }
    if (snap.dirty_qr_show) {
        screen_qr_show(lv_scr_act(), snap.qr_ssid, snap.qr_pass, snap.qr_url);
    }
    if (snap.dirty_alert) {
        screen_eyes_on_door_event(snap.alert_evt, snap.alert_actor, snap.alert_detail);
        screen_door_alert_show(lv_scr_act(), snap.alert_evt, snap.alert_actor,
                               snap.alert_detail, snap.alert_duration_ms);
    }
}

}  // namespace

esp_err_t ui_lcd_init(void) {
    if (g_initialized) return ESP_OK;
    g_ui_mtx = xSemaphoreCreateMutex();
    if (!g_ui_mtx) return ESP_ERR_NO_MEM;

    g_eyes_scr = screen_eyes_create();
    g_dash_scr = screen_dashboard_create();
    if (!g_eyes_scr || !g_dash_scr) return ESP_FAIL;

    // Boot directly into full-screen expressive Eyes!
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

void ui_lcd_set_emotion(XiaozhiEmotion emotion) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.emotion = emotion;
    g_pending.dirty_emotion = true;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_show_dashboard(void) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.dirty_show_dash = true;
    g_pending.dirty_show_eyes = false;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_show_eyes(void) {
    if (!g_initialized || !g_ui_mtx) return;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.dirty_show_eyes = true;
    g_pending.dirty_show_dash = false;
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
