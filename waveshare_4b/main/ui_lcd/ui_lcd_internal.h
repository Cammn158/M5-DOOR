#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "contracts/assist_bridge.h"
#include "door_service.h"
#include "lvgl.h"
#include "xiaozhi_bridge.h"

// Setters that skip unchanged values: LVGL redraws the object on every plain set call, and the
// screens refresh their status every second.
inline void ui_set_text(lv_obj_t* lbl, const char* txt) {
    if (lbl && txt && strcmp(lv_label_get_text(lbl), txt) != 0) lv_label_set_text(lbl, txt);
}
inline void ui_set_bg(lv_obj_t* obj, uint32_t hex) {
    const lv_color_t c = lv_color_hex(hex);
    if (obj && lv_obj_get_style_bg_color(obj, LV_PART_MAIN).full != c.full) lv_obj_set_style_bg_color(obj, c, 0);
}
inline void ui_set_border(lv_obj_t* obj, uint32_t hex) {
    const lv_color_t c = lv_color_hex(hex);
    if (obj && lv_obj_get_style_border_color(obj, LV_PART_MAIN).full != c.full) lv_obj_set_style_border_color(obj, c, 0);
}
inline void ui_set_text_color(lv_obj_t* obj, uint32_t hex) {
    const lv_color_t c = lv_color_hex(hex);
    if (obj && lv_obj_get_style_text_color(obj, LV_PART_MAIN).full != c.full) lv_obj_set_style_text_color(obj, c, 0);
}

// Three dots at the bottom edge: which face is showing (Eyes, Clock, Dashboard).
inline lv_obj_t* ui_make_page_dots(lv_obj_t* parent, int active, uint32_t on_hex, uint32_t off_hex) {
    lv_obj_t* box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, 52, 6);
    lv_obj_set_pos(box, (UI_LCD_W - 52) / 2, UI_LCD_H - 11);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_coord_t x = 0;
    for (int i = 0; i < 3; ++i) {
        const lv_coord_t w = (i == active) ? 20 : 6;
        lv_obj_t* d = lv_obj_create(box);
        lv_obj_remove_style_all(d);
        lv_obj_set_pos(d, x, 0);
        lv_obj_set_size(d, w, 6);
        lv_obj_set_style_radius(d, 3, 0);
        lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(d, lv_color_hex(i == active ? on_hex : off_hex), 0);
        lv_obj_clear_flag(d, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        x += w + 10;
    }
    return box;
}

struct AiPillLook {
    char text[24];
    uint32_t border;
    uint32_t color;
};
// Text and colors of the "AI" status pill, from the real state of the connection.
AiPillLook ui_lcd_ai_pill_look(void);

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
        top = make_strip(0, 0, UI_LCD_W, 3);
        bot = make_strip(0, UI_LCD_H - 3, UI_LCD_W, 3);
        left = make_strip(0, 3, 3, UI_LCD_H - 6);
        right = make_strip(UI_LCD_W - 3, 3, 3, UI_LCD_H - 6);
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

// Sends the unlock command; shows an alert and returns false when it could not be sent.
bool ui_lcd_unlock_from_panel(void);
// Outside opening hours or in lockdown the unlock button must be held, not tapped.
bool ui_lcd_unlock_needs_hold(void);

// Phone mode (screen_phone.h): its menu also leads to the panel's other faces; a swipe there comes back.
enum class PhoneLink : uint8_t { Eyes, Clock, Dashboard, Music };
void ui_lcd_phone_go(PhoneLink where);
bool ui_lcd_is_phone_mode(void);
void ui_lcd_request_phone_mode(bool on);
int ui_lcd_get_snake_best(void);
void ui_lcd_save_snake_best(uint16_t score);
const AssistView* ui_lcd_get_assist(void);  // music and reminders, at most a quarter of a second old

// Idle & state queries (LVGL task)
bool ui_lcd_is_idle_frozen(void);
bool ui_lcd_is_covered(void);  // by the drawer, an alert, an alarm...
void ui_lcd_note_user_touch(void);
void ui_lcd_note_manual_brightness(uint8_t percent);
void ui_lcd_request_save_brightness(uint8_t percent);
void ui_lcd_request_save_volume(uint8_t percent);
void ui_lcd_request_toggle_focus_30m(void);
void ui_lcd_set_hands_free(bool enabled);
void ui_lcd_set_name_required(bool required);
// Current values, including changes made by voice or not yet written to flash.
void ui_lcd_get_display_audio(uint8_t* out_brightness, uint8_t* out_volume);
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
