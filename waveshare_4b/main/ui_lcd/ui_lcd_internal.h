#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "door_service.h"
#include "lvgl.h"
#include "xiaozhi_bridge.h"

struct AmbientEdge {
    lv_obj_t* top = nullptr;
    lv_obj_t* bot = nullptr;
    lv_obj_t* left = nullptr;
    lv_obj_t* right = nullptr;
    uint32_t last_color = 0xFFFFFFFFU;
    lv_opa_t last_opa = LV_OPA_TRANSP;
    bool visible = false;

    void create(lv_obj_t* parent) {
        auto make_strip = [parent](lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h) {
            lv_obj_t* s = lv_obj_create(parent);
            lv_obj_set_pos(s, x, y);
            lv_obj_set_size(s, w, h);
            lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(s, 0, 0);
            lv_obj_set_style_radius(s, 0, 0);
            lv_obj_set_style_pad_all(s, 0, 0);
            lv_obj_set_style_shadow_width(s, 0, 0);
            lv_obj_clear_flag(s, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_flag(s, LV_OBJ_FLAG_HIDDEN);
            return s;
        };
        top = make_strip(0, 0, 480, 3);
        bot = make_strip(0, 477, 480, 3);
        left = make_strip(0, 3, 3, 474);
        right = make_strip(477, 3, 3, 474);
        last_color = 0xFFFFFFFFU;
        last_opa = LV_OPA_TRANSP;
        visible = false;
    }

    void apply(bool show, uint32_t color_hex, lv_opa_t opa = LV_OPA_COVER) {
        lv_obj_t* strips[4] = {top, bot, left, right};
        if (!show || opa == LV_OPA_TRANSP) {
            if (visible) {
                for (auto* s : strips) {
                    if (s) lv_obj_add_flag(s, LV_OBJ_FLAG_HIDDEN);
                }
                visible = false;
            }
            return;
        }
        bool need_color = (color_hex != last_color);
        bool need_opa = (opa != last_opa);
        lv_color_t col = lv_color_hex(color_hex);
        for (auto* s : strips) {
            if (!s) continue;
            if (need_color) lv_obj_set_style_bg_color(s, col, 0);
            if (need_opa) lv_obj_set_style_bg_opa(s, opa, 0);
            if (!visible) lv_obj_clear_flag(s, LV_OBJ_FLAG_HIDDEN);
        }
        last_color = color_hex;
        last_opa = opa;
        visible = true;
    }
};

// Navigation & overlays (call from LVGL task only)
void ui_lcd_nav_next(void);
void ui_lcd_nav_prev(void);
void ui_lcd_open_drawer(void);
void ui_lcd_trigger_context_qr(void);

// Idle & state queries (LVGL task)
bool ui_lcd_is_idle_frozen(void);
void ui_lcd_note_user_touch(void);
void ui_lcd_note_manual_brightness(uint8_t percent);
void ui_lcd_request_save_brightness(uint8_t percent);
void ui_lcd_request_save_volume(uint8_t percent);
void ui_lcd_request_toggle_focus_30m(void);
bool ui_lcd_get_focus_state(uint32_t* out_rem_sec);
bool ui_lcd_is_night_mode(void);
const DoorStatus* ui_lcd_get_cached_status(void);
void ui_lcd_notify_door_event_edge(DoorUiEvent evt);
void ui_lcd_compute_ambient_edge(XiaozhiState xz_state,
                                 uint32_t listen_hex,
                                 uint32_t think_hex,
                                 bool* out_show,
                                 uint32_t* out_color,
                                 lv_opa_t* out_opa);
