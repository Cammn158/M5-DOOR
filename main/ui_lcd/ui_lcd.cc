#include "ui_lcd_bridge.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lvgl.h"
#include "esp_heap_caps.h"
#include "screen_cam_preview.h"
#include "screen_door_alert.h"
#include "screen_main.h"
#include "screen_qr.h"

namespace {

struct PendingUiUpdates {
    bool dirty_status = false;
    bool has_status = false;
    DoorStatus status = {};
    bool has_batt = false;
    BatteryStatus batt = {};

    bool dirty_xz = false;
    XiaozhiState xz_state = XiaozhiState::Idle;
    char xz_sub[160] = {};

    bool dirty_qr_show = false;
    bool dirty_qr_hide = false;
    char qr_ssid[64] = {};
    char qr_pass[65] = {};
    char qr_url[128] = {};

    bool dirty_alert = false;
    DoorUiEvent alert_evt = DoorUiEvent::UnlockOk;
    char alert_actor[48] = {};
    char alert_detail[96] = {};
    uint32_t alert_duration_ms = 3000;

    bool dirty_cam_show = false;
    bool dirty_cam_hide = false;
    bool dirty_cam_frame = false;
    char cam_title[48] = {};
    char cam_status[96] = {};
    uint16_t cam_w = 0;
    uint16_t cam_h = 0;
    bool cam_has_box = false;
    uint8_t cam_bx0 = 0;
    uint8_t cam_by0 = 0;
    uint8_t cam_bx1 = 0;
    uint8_t cam_by1 = 0;
    size_t cam_jpg_len = 0;
};

constexpr size_t MAX_CAM_PREVIEW_JPG = 16384;
uint8_t* g_cam_jpg_stage = nullptr;
uint8_t* g_cam_jpg_draw = nullptr;

SemaphoreHandle_t g_ui_mtx = nullptr;
PendingUiUpdates g_pending;
lv_obj_t* g_main_scr = nullptr;
bool g_initialized = false;

void ui_sync_timer_cb(lv_timer_t* timer) {
    (void)timer;
    if (g_ui_mtx == nullptr || g_main_scr == nullptr) {
        return;
    }

    size_t copy_jpg_len = 0;
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    PendingUiUpdates snap = g_pending;
    g_pending.dirty_status = false;
    g_pending.dirty_xz = false;
    g_pending.dirty_qr_show = false;
    g_pending.dirty_qr_hide = false;
    g_pending.dirty_alert = false;
    g_pending.dirty_cam_show = false;
    g_pending.dirty_cam_hide = false;
    g_pending.dirty_cam_frame = false;
    if (snap.dirty_cam_frame && g_cam_jpg_stage && g_cam_jpg_draw && snap.cam_jpg_len > 0) {
        copy_jpg_len = snap.cam_jpg_len;
        memcpy(g_cam_jpg_draw, g_cam_jpg_stage, copy_jpg_len);
    }
    xSemaphoreGive(g_ui_mtx);

    if (snap.dirty_status) {
        screen_main_update_status(snap.has_status ? &snap.status : nullptr,
                                  snap.has_batt ? &snap.batt : nullptr);
    }
    if (snap.dirty_xz) {
        screen_main_set_xiaozhi_state(snap.xz_state, snap.xz_sub);
    }
    if (snap.dirty_qr_hide) {
        screen_qr_hide();
    }
    if (snap.dirty_qr_show) {
        screen_qr_show(g_main_scr, snap.qr_ssid, snap.qr_pass, snap.qr_url);
    }
    if (snap.dirty_alert) {
        screen_door_alert_show(g_main_scr, snap.alert_evt, snap.alert_actor,
                               snap.alert_detail, snap.alert_duration_ms);
    }
    if (snap.dirty_cam_hide) {
        screen_cam_preview_hide();
    }
    if (snap.dirty_cam_show) {
        screen_cam_preview_show(g_main_scr, snap.cam_title, snap.cam_status);
    }
    if (snap.dirty_cam_frame) {
        screen_cam_preview_update(g_main_scr,
                                  (copy_jpg_len > 0) ? g_cam_jpg_draw : nullptr,
                                  copy_jpg_len,
                                  snap.cam_w, snap.cam_h,
                                  snap.cam_has_box,
                                  snap.cam_bx0, snap.cam_by0, snap.cam_bx1, snap.cam_by1,
                                  snap.cam_status);
    }
}

}  // namespace

esp_err_t ui_lcd_init(void) {
    if (g_initialized) {
        return ESP_OK;
    }
    g_ui_mtx = xSemaphoreCreateMutex();
    if (g_ui_mtx == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    g_main_scr = screen_main_create();
    if (g_main_scr == nullptr) {
        return ESP_FAIL;
    }
    lv_scr_load(g_main_scr);
    lv_timer_create(ui_sync_timer_cb, 50, nullptr);

    g_initialized = true;
    return ESP_OK;
}

void ui_lcd_update_status(const DoorStatus* status, const BatteryStatus* batt) {
    if (!g_initialized || g_ui_mtx == nullptr) {
        return;
    }
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    if (status != nullptr) {
        g_pending.status = *status;
        g_pending.has_status = true;
    }
    if (batt != nullptr) {
        g_pending.batt = *batt;
        g_pending.has_batt = true;
    }
    g_pending.dirty_status = true;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_set_xiaozhi_state(XiaozhiState state, const char* subtitle) {
    if (!g_initialized || g_ui_mtx == nullptr) {
        return;
    }
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.xz_state = state;
    snprintf(g_pending.xz_sub, sizeof(g_pending.xz_sub), "%s", subtitle ? subtitle : "");
    g_pending.dirty_xz = true;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_show_qr(const char* ssid, const char* pass, const char* url) {
    if (!g_initialized || g_ui_mtx == nullptr) {
        return;
    }
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    snprintf(g_pending.qr_ssid, sizeof(g_pending.qr_ssid), "%s", ssid ? ssid : "");
    snprintf(g_pending.qr_pass, sizeof(g_pending.qr_pass), "%s", pass ? pass : "");
    snprintf(g_pending.qr_url, sizeof(g_pending.qr_url), "%s", url ? url : "");
    g_pending.dirty_qr_show = true;
    g_pending.dirty_qr_hide = false;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_hide_qr(void) {
    if (!g_initialized || g_ui_mtx == nullptr) {
        return;
    }
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.dirty_qr_hide = true;
    g_pending.dirty_qr_show = false;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_show_door_alert(DoorUiEvent evt, const char* actor, const char* detail, uint32_t duration_ms) {
    if (!g_initialized || g_ui_mtx == nullptr) {
        return;
    }
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.alert_evt = evt;
    snprintf(g_pending.alert_actor, sizeof(g_pending.alert_actor), "%s", actor ? actor : "");
    snprintf(g_pending.alert_detail, sizeof(g_pending.alert_detail), "%s", detail ? detail : "");
    g_pending.alert_duration_ms = duration_ms;
    g_pending.dirty_alert = true;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_show_cam_preview(const char* title, const char* status) {
    if (!g_initialized || g_ui_mtx == nullptr) {
        return;
    }
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    snprintf(g_pending.cam_title, sizeof(g_pending.cam_title), "%s", title ? title : "CAMERA XEM THỬ");
    snprintf(g_pending.cam_status, sizeof(g_pending.cam_status), "%s",
             status ? status : "Đang chờ ảnh từ AtomS3R-Cam...");
    g_pending.dirty_cam_show = true;
    g_pending.dirty_cam_hide = false;
    xSemaphoreGive(g_ui_mtx);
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
    if (!g_initialized || g_ui_mtx == nullptr) {
        return;
    }
    if (!g_cam_jpg_stage) {
        g_cam_jpg_stage = static_cast<uint8_t*>(
            heap_caps_malloc(MAX_CAM_PREVIEW_JPG, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!g_cam_jpg_stage) g_cam_jpg_stage = static_cast<uint8_t*>(malloc(MAX_CAM_PREVIEW_JPG));
    }
    if (!g_cam_jpg_draw) {
        g_cam_jpg_draw = static_cast<uint8_t*>(
            heap_caps_malloc(MAX_CAM_PREVIEW_JPG, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!g_cam_jpg_draw) g_cam_jpg_draw = static_cast<uint8_t*>(malloc(MAX_CAM_PREVIEW_JPG));
    }
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    if (jpg_data && jpg_len > 0 && jpg_len <= MAX_CAM_PREVIEW_JPG && g_cam_jpg_stage) {
        memcpy(g_cam_jpg_stage, jpg_data, jpg_len);
        g_pending.cam_jpg_len = jpg_len;
        g_pending.cam_w = width;
        g_pending.cam_h = height;
    }
    g_pending.cam_has_box = has_box;
    g_pending.cam_bx0 = bx0;
    g_pending.cam_by0 = by0;
    g_pending.cam_bx1 = bx1;
    g_pending.cam_by1 = by1;
    if (status) {
        snprintf(g_pending.cam_status, sizeof(g_pending.cam_status), "%s", status);
    }
    g_pending.dirty_cam_frame = true;
    g_pending.dirty_cam_hide = false;
    xSemaphoreGive(g_ui_mtx);
}

void ui_lcd_hide_cam_preview(void) {
    if (!g_initialized || g_ui_mtx == nullptr) {
        return;
    }
    xSemaphoreTake(g_ui_mtx, portMAX_DELAY);
    g_pending.dirty_cam_hide = true;
    g_pending.dirty_cam_show = false;
    g_pending.dirty_cam_frame = false;
    xSemaphoreGive(g_ui_mtx);
}
