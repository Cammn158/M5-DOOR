#include "ui_kit.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "board/core2_board.h"
#include "esp_timer.h"
#include "screen_alarm.h"
#include "screen_door_alert.h"
#include "screen_qr.h"
#include "screen_quick_drawer.h"

lv_font_t kit_font_22;

namespace kit {
namespace {

lv_font_t s_symbols;

// The button that is being held
lv_obj_t* s_held = nullptr;
int64_t s_held_since = 0;
lv_timer_t* s_hold_timer = nullptr;

void release() {
    if (s_hold_timer) lv_timer_del(s_hold_timer);
    s_hold_timer = nullptr;
    if (s_held) lv_bar_set_value(lv_obj_get_child(s_held, 1), 0, LV_ANIM_OFF);
    s_held = nullptr;
}

void unlock(lv_obj_t* button) {
    const auto opened = reinterpret_cast<void (*)()>(lv_obj_get_user_data(button));
    if (ui_lcd_unlock_from_panel() && opened) opened();
}

void on_hold_tick(lv_timer_t*) {
    const int64_t held = now_ms() - s_held_since;
    lv_bar_set_value(lv_obj_get_child(s_held, 1), static_cast<int>(std::min(held, HOLD_MS)), LV_ANIM_OFF);
    if (held < HOLD_MS) return;
    lv_obj_t* button = s_held;
    release();
    if (lv_indev_t* touch = lv_indev_get_next(nullptr)) lv_indev_wait_release(touch);
    unlock(button);
}

void on_unlock(lv_event_t* e) {
    lv_obj_t* button = lv_event_get_target(e);
    switch (lv_event_get_code(e)) {
        case LV_EVENT_PRESSED:
            ui_lcd_note_user_touch();
            release();
            if (!ui_lcd_unlock_needs_hold()) break;
            s_held = button;
            s_held_since = now_ms();
            s_hold_timer = lv_timer_create(on_hold_tick, 30, nullptr);
            break;
        case LV_EVENT_RELEASED:
        case LV_EVENT_PRESS_LOST:
        case LV_EVENT_DELETE:
            if (s_held == button) release();
            break;
        case LV_EVENT_CLICKED:
            if (!ui_lcd_unlock_needs_hold()) unlock(button);
            break;
        default:
            break;
    }
}

void on_swipe(lv_event_t* e) {
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) return ui_lcd_note_user_touch();
    lv_indev_t* touch = lv_indev_get_act();
    if (!touch) return;
    ui_lcd_note_user_touch();
    const lv_dir_t dir = lv_indev_get_gesture_dir(touch);
    lv_indev_wait_release(touch);
    if (dir == LV_DIR_LEFT) ui_lcd_nav_next();
    else if (dir == LV_DIR_RIGHT) ui_lcd_nav_prev();
    else if (dir == LV_DIR_TOP) ui_lcd_open_drawer();
}

}  // namespace

int64_t now_ms() { return esp_timer_get_time() / 1000; }

lv_obj_t* screen(uint32_t color) {
    if (!kit_font_22.line_height) {
        kit_font_22 = vn_22;
        kit_font_22.fallback = &s_symbols;
        s_symbols = lv_font_montserrat_20;
        s_symbols.fallback = &vn_font_16;
    }
    lv_obj_t* root = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(root, lv_color_hex(color), 0);
    lv_obj_set_style_text_font(root, &vn_font_16, 0);
    lv_obj_set_style_text_color(root, lv_color_hex(WHITE), 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(root, LV_OBJ_FLAG_CLICKABLE);
    return root;
}

lv_obj_t* box(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, uint32_t color, lv_coord_t radius) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

lv_obj_t* label(lv_obj_t* parent, const lv_font_t* font, uint32_t color, const char* text) {
    lv_obj_t* o = lv_label_create(parent);
    lv_obj_set_style_text_font(o, font, 0);
    lv_obj_set_style_text_color(o, lv_color_hex(color), 0);
    lv_label_set_text(o, text);
    return o;
}

lv_obj_t* label_in(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, const lv_font_t* font, uint32_t color,
                   lv_text_align_t align) {
    lv_obj_t* o = label(parent, font, color);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_label_set_long_mode(o, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(o, align, 0);
    return o;
}

lv_obj_t* button(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, uint32_t color, const lv_font_t* font,
                 const char* text, lv_event_cb_t action, void* data, lv_coord_t radius) {
    lv_obj_t* o = box(parent, x, y, w, h, color, radius);
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_opa(o, LV_OPA_70, LV_STATE_PRESSED);
    lv_obj_t* t = label(o, font, WHITE, text);
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(t);
    if (action) lv_obj_add_event_cb(o, action, LV_EVENT_CLICKED, data);
    return o;
}

lv_obj_t* bar(lv_obj_t* parent, lv_coord_t w, lv_coord_t h, uint32_t color) {
    lv_obj_t* o = lv_bar_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, w, h);
    for (const lv_style_selector_t part : {LV_PART_MAIN, LV_PART_INDICATOR}) {
        lv_obj_set_style_bg_opa(o, LV_OPA_COVER, part);
        lv_obj_set_style_bg_color(o, lv_color_hex(part == LV_PART_MAIN ? CARD : color), part);
        lv_obj_set_style_radius(o, h / 2, part);
    }
    return o;
}

void show(lv_obj_t* obj, bool on) {
    if (on == !lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) return;
    if (on) lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

void navigate_by_swipes(lv_obj_t* root) {
    lv_obj_add_event_cb(root, on_swipe, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(root, on_swipe, LV_EVENT_GESTURE, nullptr);
}

void make_unlock_button(lv_obj_t* button, void (*opened)()) {
    lv_obj_t* progress = bar(button, lv_obj_get_style_width(button, 0) - 24, 5, 0x4ADE80);
    lv_bar_set_range(progress, 0, static_cast<int>(HOLD_MS));
    lv_obj_align(progress, LV_ALIGN_BOTTOM_MID, 0, -4);
    lv_obj_set_user_data(button, reinterpret_cast<void*>(opened));
    lv_obj_add_event_cb(button, on_unlock, LV_EVENT_ALL, nullptr);
    refresh_unlock_button(button);
}

void refresh_unlock_button(lv_obj_t* button) {
    const bool hold = ui_lcd_unlock_needs_hold();
    ui_set_text(text_of(button), hold ? LV_SYMBOL_WARNING " Giữ để mở" : LV_SYMBOL_OK " Mở cửa");
    ui_set_bg(button, hold ? 0xB45309 : GREEN);
    show(lv_obj_get_child(button, 1), hold);
}

bool is_unlock_held() { return s_held != nullptr; }

void battery_text(char* out, size_t len, const BatteryStatus* battery) {
    if (battery->usb_powered && battery->voltage_v < 2.5f) {  // no battery
        std::snprintf(out, len, LV_SYMBOL_USB " USB");
        return;
    }
    std::snprintf(out, len, "%s %u%%", battery->charging ? LV_SYMBOL_CHARGE : LV_SYMBOL_BATTERY_FULL, static_cast<unsigned>(battery->percent));
}
const char* ai_text(const AiPillLook& look) {
    const char* code = std::strpbrk(look.text, "0123456789");
    return code ? code : look.text;
}
uint32_t battery_color(const BatteryStatus* battery) {
    return battery->percent <= 20 ? 0xEF4444 : battery->percent <= 45 ? 0xF59E0B : 0x22C55E;
}

}  // namespace kit

// ---- The three circles ----
namespace {

void on_button_timer(lv_timer_t*) {
    const int which = core2_board_take_button();
    if (which < 0) return;
    ui_lcd_note_user_touch();
    // What covers the screen goes away first.
    if (screen_alarm_is_open()) return assist_silence_alarm();
    if (screen_door_alert_is_open()) return screen_door_alert_hide();
    if (screen_qr_is_open()) return screen_qr_hide();
    if (screen_quick_drawer_is_open()) {
        screen_quick_drawer_hide();
        if (which == 0) return;
    }
    if (screen_eyes_take_button(which) || screen_phone_take_button(which) || screen_music_take_button(which)) return;
    if (which == 0) ui_lcd_nav_prev();
    else if (which == 1) xiaozhi_toggle_chat();
    else ui_lcd_nav_next();
}

}  // namespace

void ui_buttons_start(void) { lv_timer_create(on_button_timer, 40, nullptr); }
