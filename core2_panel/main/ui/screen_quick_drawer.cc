#include "screen_quick_drawer.h"

#include <algorithm>
#include <cstdio>

#include "board_hal.h"
#include "ui_kit.h"

namespace {

using namespace kit;

lv_obj_t* s_cover = nullptr;
lv_obj_t* s_focus = nullptr;
lv_obj_t* s_hands = nullptr;
lv_obj_t* s_unlock = nullptr;
bool s_dragging = false;

void set_percent(lv_obj_t* label, int value) {
    char text[8];
    std::snprintf(text, sizeof(text), "%d%%", value);
    ui_set_text(label, text);
}

void on_slider(lv_event_t* e) {
    const lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_VALUE_CHANGED && code != LV_EVENT_RELEASED && code != LV_EVENT_PRESS_LOST) return;
    ui_lcd_note_user_touch();
    s_dragging = code == LV_EVENT_PRESSED || code == LV_EVENT_VALUE_CHANGED;
    if (code == LV_EVENT_PRESSED) return;
    lv_obj_t* slider = lv_event_get_target(e);
    const auto value = static_cast<uint8_t>(lv_slider_get_value(slider));
    const bool light = lv_slider_get_min_value(slider) > 0;  // the screen never goes dark
    set_percent(static_cast<lv_obj_t*>(lv_event_get_user_data(e)), value);
    if (light) {
        board_lcd_set_brightness(value);
        ui_lcd_note_manual_brightness(value);
        if (!s_dragging) ui_lcd_request_save_brightness(value);
    } else {
        board_audio_set_volume(value);
        if (s_dragging) return;
        ui_lcd_request_save_volume(value);
        if (value) board_audio_play_tone(880, 25);
    }
}

void make_slider(lv_obj_t* sheet, lv_coord_t y, const char* name, uint32_t color, int low, int value) {
    label_in(sheet, 10, y, 44, 21, &vn_font_16, color, LV_TEXT_ALIGN_LEFT);
    lv_label_set_text(lv_obj_get_child(sheet, -1), name);
    lv_obj_t* percent = label_in(sheet, 256, y, 48, 21, &vn_font_16, WHITE, LV_TEXT_ALIGN_RIGHT);
    set_percent(percent, value);
    lv_obj_t* slider = lv_slider_create(sheet);
    lv_obj_remove_style_all(slider);
    lv_obj_set_pos(slider, 66, y + 6);
    lv_obj_set_size(slider, 178, 10);
    for (const lv_style_selector_t part : {LV_PART_MAIN, LV_PART_INDICATOR, LV_PART_KNOB}) {
        lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, part);
        lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, part);
        lv_obj_set_style_bg_color(slider, lv_color_hex(part == LV_PART_MAIN ? LINE : part == LV_PART_INDICATOR ? color : WHITE), part);
    }
    lv_obj_set_style_pad_all(slider, 6, LV_PART_KNOB);
    lv_obj_clear_flag(slider, LV_OBJ_FLAG_GESTURE_BUBBLE);  // sliding is not a swipe
    lv_obj_set_ext_click_area(slider, 13);
    lv_slider_set_range(slider, low, 100);
    lv_slider_set_value(slider, value, LV_ANIM_OFF);
    lv_obj_add_event_cb(slider, on_slider, LV_EVENT_ALL, percent);
}

void on_focus(lv_event_t*) {
    ui_lcd_note_user_touch();
    ui_lcd_request_toggle_focus_30m();
    screen_quick_drawer_refresh_state();
}

void on_hands(lv_event_t*) {
    ui_lcd_note_user_touch();
    // Answers to everybody -> only when called by name -> off
    const bool on = xiaozhi_get_hands_free(), by_name = xiaozhi_get_name_required();
    ui_lcd_set_name_required(on && !by_name);
    ui_lcd_set_hands_free(!(on && by_name));
    screen_quick_drawer_refresh_state();
}

void on_qr(lv_event_t*) {
    ui_lcd_note_user_touch();
    screen_quick_drawer_hide();
    ui_lcd_trigger_context_qr();
}

void on_phone(lv_event_t*) {
    ui_lcd_note_user_touch();
    ui_lcd_request_phone_mode(!ui_lcd_is_phone_mode());
    screen_quick_drawer_hide();
}

void on_close(lv_event_t*) { screen_quick_drawer_hide(); }

void on_swipe(lv_event_t*) {
    lv_indev_t* touch = lv_indev_get_act();
    if (!touch || lv_indev_get_gesture_dir(touch) != LV_DIR_BOTTOM) return;
    lv_indev_wait_release(touch);
    screen_quick_drawer_hide();
}

}  // namespace

void screen_quick_drawer_show(lv_obj_t* parent) {
    if (!parent) return;
    screen_quick_drawer_hide();
    uint8_t light = 90, volume = 80;
    ui_lcd_get_display_audio(&light, &volume);

    s_cover = box(parent, 0, 0, UI_LCD_W, UI_LCD_H, 0x0F172A);
    lv_obj_add_flag(s_cover, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_cover, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_style_text_font(s_cover, &vn_font_16, 0);
    lv_obj_add_event_cb(s_cover, on_swipe, LV_EVENT_GESTURE, nullptr);
    lv_obj_set_pos(label(s_cover, &vn_font_16, GREY, "Điều khiển nhanh"), 10, 10);
    button(s_cover, 262, 4, 52, 32, CARD, &vn_font_16, LV_SYMBOL_CLOSE, on_close);
    make_slider(s_cover, 48, "Sáng", AMBER, 10, std::clamp<int>(light, 10, 100));
    make_slider(s_cover, 86, "Loa", 0x38BDF8, 0, std::min<int>(volume, 100));

    s_focus = button(s_cover, 6, 122, 100, 52, LINE, &vn_font_16, "", on_focus);
    s_hands = button(s_cover, 110, 122, 100, 52, LINE, &vn_font_16, "", on_hands);
    button(s_cover, 214, 122, 100, 52, BLUE, &vn_font_16, LV_SYMBOL_WIFI "\nMã QR", on_qr);
    s_unlock = button(s_cover, 6, 182, 151, 50, GREEN, &vn_font_16, "", nullptr);
    make_unlock_button(s_unlock, screen_quick_drawer_hide);
    button(s_cover, 163, 182, 151, 50, 0x1D4ED8, &vn_font_16, ui_lcd_is_phone_mode() ? LV_SYMBOL_EYE_OPEN " Trợ lý" : LV_SYMBOL_CALL " Điện thoại", on_phone);
    screen_quick_drawer_refresh_state();
}

void screen_quick_drawer_hide(void) {
    s_dragging = false;
    if (s_cover) lv_obj_del_async(s_cover);  // the touched button is part of it
    if (s_cover) lv_obj_add_flag(s_cover, LV_OBJ_FLAG_HIDDEN);
    s_cover = nullptr;
}

bool screen_quick_drawer_is_open(void) { return s_cover != nullptr; }
bool screen_quick_drawer_is_dragging(void) { return s_cover && (s_dragging || is_unlock_held()); }

void screen_quick_drawer_refresh_state(void) {
    if (!s_cover) return;
    uint32_t left_s = 0;
    char text[32] = LV_SYMBOL_BELL "\nHọp 30p";
    const bool focus = ui_lcd_get_focus_state(&left_s);
    if (focus) std::snprintf(text, sizeof(text), LV_SYMBOL_MUTE "\nHọp %up", static_cast<unsigned>((left_s + 59) / 60));
    ui_set_text(text_of(s_focus), text);
    ui_set_bg(s_focus, focus ? 0xD97706 : LINE);
    const bool hands = xiaozhi_get_hands_free();
    ui_set_text(text_of(s_hands), !hands                        ? LV_SYMBOL_AUDIO "\nNghe: tắt"
                                  : xiaozhi_get_name_required() ? LV_SYMBOL_AUDIO "\nGọi tên"
                                                                : LV_SYMBOL_AUDIO "\nTự nghe");
    ui_set_bg(s_hands, hands ? 0x0F766E : LINE);
    refresh_unlock_button(s_unlock);
}
