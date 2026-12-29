#include "screen_quick_drawer.h"

#include <algorithm>
#include <cstdio>

#include "board_hal.h"
#include "door_service.h"
#include "esp_timer.h"
#include "ui_lcd_bridge.h"
#include "ui_lcd_internal.h"
#include "vn_font_16.h"

namespace {

constexpr int64_t kLockdownHoldMs = 800;

lv_obj_t* s_backdrop = nullptr;
lv_obj_t* s_sheet = nullptr;
lv_obj_t* s_sld_bright = nullptr;
lv_obj_t* s_lbl_bright = nullptr;
lv_obj_t* s_sld_vol = nullptr;
lv_obj_t* s_lbl_vol = nullptr;
lv_obj_t* s_btn_focus = nullptr;
lv_obj_t* s_lbl_focus = nullptr;
lv_obj_t* s_btn_hands = nullptr;
lv_obj_t* s_lbl_hands = nullptr;
lv_obj_t* s_btn_unlock = nullptr;
lv_obj_t* s_lbl_unlock = nullptr;
lv_obj_t* s_bar_unlock = nullptr;
lv_timer_t* s_hold_timer = nullptr;

bool s_dragging = false;
bool s_unlock_holding = false;
bool s_unlock_fired = false;
int64_t s_unlock_press_ms = 0;

int64_t now_ms() { return esp_timer_get_time() / 1000LL; }

bool requires_hold_to_unlock() {
    return ui_lcd_unlock_needs_hold();
}

void save_brightness_nvs(uint8_t val) {
    ui_lcd_request_save_brightness(val);
}

void save_volume_nvs(uint8_t val) {
    ui_lcd_request_save_volume(val);
}

void update_focus_button_ui() {
    if (!s_btn_focus || !s_lbl_focus) return;
    uint32_t rem_sec = 0;
    bool active = ui_lcd_get_focus_state(&rem_sec);
    if (active) {
        uint32_t rem_min = (rem_sec + 59U) / 60U;
        if (rem_min < 1) rem_min = 1;
        char buf[32];
        std::snprintf(buf, sizeof(buf), LV_SYMBOL_MUTE "\nHọp %up", static_cast<unsigned>(rem_min));
        ui_set_text(s_lbl_focus, buf);
        ui_set_bg(s_btn_focus, 0xD97706);
    } else {
        ui_set_text(s_lbl_focus, LV_SYMBOL_BELL "\nHọp 30p");
        ui_set_bg(s_btn_focus, 0x334155);
    }
}

void update_hands_free_button_ui() {
    if (!s_btn_hands || !s_lbl_hands) return;
    const bool on = xiaozhi_get_hands_free();
    ui_set_text(s_lbl_hands, !on                           ? LV_SYMBOL_AUDIO "\nNghe: tắt"
                             : xiaozhi_get_name_required() ? LV_SYMBOL_AUDIO "\nGọi tên"
                                                           : LV_SYMBOL_AUDIO "\nTự nghe");
    ui_set_bg(s_btn_hands, on ? 0x0F766E : 0x334155);
}

void update_unlock_button_ui() {
    if (!s_btn_unlock || !s_lbl_unlock || !s_bar_unlock) return;
    bool hold_req = requires_hold_to_unlock();
    if (hold_req) {
        ui_set_text(s_lbl_unlock, LV_SYMBOL_OK "\nGiữ 0.8s");
        ui_set_bg(s_btn_unlock, 0xB45309);
        lv_obj_clear_flag(s_bar_unlock, LV_OBJ_FLAG_HIDDEN);
    } else {
        ui_set_text(s_lbl_unlock, LV_SYMBOL_OK "\nMở cửa");
        ui_set_bg(s_btn_unlock, 0x16A34A);
        lv_obj_add_flag(s_bar_unlock, LV_OBJ_FLAG_HIDDEN);
    }
}

void stop_hold_timer() {
    s_unlock_holding = false;
    s_unlock_fired = false;
    if (s_hold_timer) {
        lv_timer_del(s_hold_timer);
        s_hold_timer = nullptr;
    }
    if (s_bar_unlock) {
        lv_bar_set_value(s_bar_unlock, 0, LV_ANIM_OFF);
    }
}

void unlock_hold_tick_cb(lv_timer_t* /*t*/) {
    if (!s_unlock_holding || s_unlock_fired || !s_bar_unlock) {
        stop_hold_timer();
        return;
    }
    int64_t elapsed = now_ms() - s_unlock_press_ms;
    int pct = static_cast<int>(std::clamp<int64_t>((elapsed * 100LL) / kLockdownHoldMs, 0LL, 100LL));
    lv_bar_set_value(s_bar_unlock, pct, LV_ANIM_OFF);
    if (elapsed >= kLockdownHoldMs) {
        s_unlock_fired = true;
        stop_hold_timer();
        ui_lcd_unlock_from_panel();
        screen_quick_drawer_hide();
    }
}

void on_backdrop_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (lv_event_get_target(e) == s_backdrop) {
        screen_quick_drawer_hide();
    }
}

void on_sheet_gesture(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_GESTURE) return;
    lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_get_act());
    if (dir == LV_DIR_BOTTOM) {
        lv_indev_wait_release(lv_indev_get_act());
        screen_quick_drawer_hide();
    }
}

void on_phone_btn(lv_event_t* /*e*/) {
    ui_lcd_note_user_touch();
    ui_lcd_request_phone_mode(!ui_lcd_is_phone_mode());
    screen_quick_drawer_hide();
}

void on_close_btn(lv_event_t* e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        screen_quick_drawer_hide();
    }
}

void on_bright_slider(lv_event_t* e) {
    lv_event_code_t code = lv_event_get_code(e);
    ui_lcd_note_user_touch();
    if (code == LV_EVENT_PRESSED) {
        s_dragging = true;
        return;
    }
    uint8_t val = static_cast<uint8_t>(std::clamp<int>(lv_slider_get_value(s_sld_bright), 10, 100));
    if (code == LV_EVENT_VALUE_CHANGED) {
        s_dragging = true;
        board_lcd_set_brightness(val);
        ui_lcd_note_manual_brightness(val);
        if (s_lbl_bright) {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%u%%", static_cast<unsigned>(val));
            lv_label_set_text(s_lbl_bright, buf);
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_dragging = false;
        board_lcd_set_brightness(val);
        ui_lcd_note_manual_brightness(val);
        save_brightness_nvs(val);
    }
}

void on_vol_slider(lv_event_t* e) {
    lv_event_code_t code = lv_event_get_code(e);
    ui_lcd_note_user_touch();
    if (code == LV_EVENT_PRESSED) {
        s_dragging = true;
        return;
    }
    uint8_t val = static_cast<uint8_t>(std::clamp<int>(lv_slider_get_value(s_sld_vol), 0, 100));
    if (code == LV_EVENT_VALUE_CHANGED) {
        s_dragging = true;
        board_audio_set_volume(val);
        if (s_lbl_vol) {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%u%%", static_cast<unsigned>(val));
            lv_label_set_text(s_lbl_vol, buf);
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_dragging = false;
        board_audio_set_volume(val);
        save_volume_nvs(val);
        if (val > 0) {
            board_audio_play_tone(880, 25);
        }
    }
}

void on_focus_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ui_lcd_note_user_touch();
    ui_lcd_request_toggle_focus_30m();
    update_focus_button_ui();
}

void on_hands_free_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ui_lcd_note_user_touch();
    // Answers to everybody -> only when called by name -> off
    const bool on = xiaozhi_get_hands_free(), by_name = xiaozhi_get_name_required();
    ui_lcd_set_name_required(on && !by_name);
    ui_lcd_set_hands_free(!(on && by_name));
    update_hands_free_button_ui();
}

void on_unlock_event(lv_event_t* e) {
    lv_event_code_t code = lv_event_get_code(e);
    ui_lcd_note_user_touch();
    if (code == LV_EVENT_PRESSED) {
        if (requires_hold_to_unlock()) {
            s_unlock_holding = true;
            s_unlock_fired = false;
            s_unlock_press_ms = now_ms();
            if (!s_hold_timer) {
                s_hold_timer = lv_timer_create(unlock_hold_tick_cb, 30, nullptr);
            }
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (s_unlock_holding) {
            stop_hold_timer();
        }
    } else if (code == LV_EVENT_CLICKED) {
        if (!requires_hold_to_unlock()) {
            ui_lcd_unlock_from_panel();
            screen_quick_drawer_hide();
        }
    }
}

void on_qr_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ui_lcd_note_user_touch();
    screen_quick_drawer_hide();
    ui_lcd_trigger_context_qr();
}

void style_slider(lv_obj_t* sld, uint32_t ind_hex) {
    lv_obj_set_size(sld, 276, 12);
    lv_obj_set_style_bg_color(sld, lv_color_hex(0x334155), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sld, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(sld, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(sld, 0, LV_PART_MAIN);

    lv_obj_set_style_bg_color(sld, lv_color_hex(ind_hex), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(sld, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(sld, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);

    lv_obj_set_style_bg_color(sld, lv_color_hex(0xF8FAFC), LV_PART_KNOB);
    lv_obj_set_style_pad_all(sld, 7, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(sld, 0, LV_PART_KNOB);
    lv_obj_clear_flag(sld, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_ext_click_area(sld, 14);
}

lv_obj_t* make_quick_btn(lv_obj_t* parent, int x, int w, uint32_t bg_hex,
                         const char* txt, lv_obj_t** out_lbl) {
    lv_obj_t* btn = lv_btn_create(parent);
    lv_obj_set_pos(btn, x, 152);
    lv_obj_set_size(btn, w, 72);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg_hex), 0);
    lv_obj_set_style_radius(btn, 14, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 4, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* lbl = lv_label_create(btn);
    lv_label_set_text(lbl, txt);
    lv_obj_set_width(lbl, w - 8);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(lbl);
    if (out_lbl) *out_lbl = lbl;
    return btn;
}

}  // namespace

void screen_quick_drawer_show(lv_obj_t* parent) {
    if (!parent) return;
    screen_quick_drawer_hide();

    uint8_t cur_bright = 90;
    uint8_t cur_vol = 80;
    ui_lcd_get_display_audio(&cur_bright, &cur_vol);
    cur_bright = std::clamp<uint8_t>(cur_bright, 10, 100);
    cur_vol = std::clamp<uint8_t>(cur_vol, 0, 100);

    s_backdrop = lv_obj_create(parent);
    lv_obj_set_size(s_backdrop, 480, 480);
    lv_obj_set_pos(s_backdrop, 0, 0);
    lv_obj_set_style_bg_color(s_backdrop, lv_color_hex(0x020617), 0);
    lv_obj_set_style_bg_opa(s_backdrop, LV_OPA_60, 0);
    lv_obj_set_style_border_width(s_backdrop, 0, 0);
    lv_obj_set_style_radius(s_backdrop, 0, 0);
    lv_obj_set_style_pad_all(s_backdrop, 0, 0);
    lv_obj_set_style_shadow_width(s_backdrop, 0, 0);
    lv_obj_clear_flag(s_backdrop, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_backdrop, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_backdrop, on_backdrop_click, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(s_backdrop, on_sheet_gesture, LV_EVENT_GESTURE, nullptr);

    // Bottom sheet: 440x250 px, #0F172A, border #334155, zero shadow blur
    s_sheet = lv_obj_create(s_backdrop);
    lv_obj_set_size(s_sheet, 440, 250);
    lv_obj_align(s_sheet, LV_ALIGN_BOTTOM_MID, 0, -14);
    lv_obj_set_style_bg_color(s_sheet, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(s_sheet, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_sheet, 2, 0);
    lv_obj_set_style_border_color(s_sheet, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(s_sheet, 20, 0);
    lv_obj_set_style_pad_all(s_sheet, 12, 0);
    lv_obj_set_style_shadow_width(s_sheet, 0, 0);
    lv_obj_set_style_text_font(s_sheet, &vn_font_16, 0);
    lv_obj_set_style_text_color(s_sheet, lv_color_hex(0xF8FAFC), 0);
    lv_obj_clear_flag(s_sheet, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_sheet, on_sheet_gesture, LV_EVENT_GESTURE, nullptr);

    // Handle bar + title + close
    lv_obj_t* grab = lv_obj_create(s_sheet);
    lv_obj_set_size(grab, 48, 4);
    lv_obj_align(grab, LV_ALIGN_TOP_MID, 0, -4);
    lv_obj_set_style_bg_color(grab, lv_color_hex(0x475569), 0);
    lv_obj_set_style_bg_opa(grab, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(grab, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(grab, 0, 0);
    lv_obj_clear_flag(grab, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* title = lv_label_create(s_sheet);
    lv_label_set_text(title, "Điều khiển nhanh");
    lv_obj_set_style_text_color(title, lv_color_hex(0x94A3B8), 0);
    lv_obj_set_pos(title, 4, 8);

    lv_obj_t* btn_phone = lv_btn_create(s_sheet);
    lv_obj_set_size(btn_phone, 150, 32);
    lv_obj_set_ext_click_area(btn_phone, 8);
    lv_obj_align(btn_phone, LV_ALIGN_TOP_RIGHT, -64, 2);
    lv_obj_set_style_bg_color(btn_phone, lv_color_hex(0x1D4ED8), 0);
    lv_obj_set_style_radius(btn_phone, 8, 0);
    lv_obj_set_style_pad_all(btn_phone, 0, 0);
    lv_obj_set_style_shadow_width(btn_phone, 0, 0);
    lv_obj_add_event_cb(btn_phone, on_phone_btn, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* lp = lv_label_create(btn_phone);
    lv_label_set_text(lp, ui_lcd_is_phone_mode() ? LV_SYMBOL_EYE_OPEN "  Trợ lý" : LV_SYMBOL_CALL "  Điện thoại");
    lv_obj_center(lp);

    lv_obj_t* btn_close = lv_btn_create(s_sheet);
    lv_obj_set_size(btn_close, 48, 32);
    lv_obj_set_ext_click_area(btn_close, 12);
    lv_obj_align(btn_close, LV_ALIGN_TOP_RIGHT, 0, 2);
    lv_obj_set_style_bg_color(btn_close, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_radius(btn_close, 8, 0);
    lv_obj_set_style_pad_all(btn_close, 0, 0);
    lv_obj_set_style_shadow_width(btn_close, 0, 0);
    lv_obj_add_event_cb(btn_close, on_close_btn, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* lx = lv_label_create(btn_close);
    lv_label_set_text(lx, LV_SYMBOL_CLOSE);
    lv_obj_center(lx);

    // Row 1: Brightness slider (y=50)
    lv_obj_t* lb_icon = lv_label_create(s_sheet);
    lv_label_set_text(lb_icon, "Sáng");
    lv_obj_set_style_text_color(lb_icon, lv_color_hex(0xFBBF24), 0);
    lv_obj_set_pos(lb_icon, 4, 48);

    s_sld_bright = lv_slider_create(s_sheet);
    style_slider(s_sld_bright, 0xF59E0B);
    lv_slider_set_range(s_sld_bright, 10, 100);
    lv_slider_set_value(s_sld_bright, cur_bright, LV_ANIM_OFF);
    lv_obj_set_pos(s_sld_bright, 64, 52);
    lv_obj_add_event_cb(s_sld_bright, on_bright_slider, LV_EVENT_ALL, nullptr);

    s_lbl_bright = lv_label_create(s_sheet);
    char btxt[16];
    std::snprintf(btxt, sizeof(btxt), "%u%%", static_cast<unsigned>(cur_bright));
    lv_label_set_text(s_lbl_bright, btxt);
    lv_obj_set_size(s_lbl_bright, 56, 22);
    lv_obj_set_style_text_align(s_lbl_bright, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(s_lbl_bright, 352, 48);

    // Row 2: Volume slider (y=98)
    lv_obj_t* lv_icon = lv_label_create(s_sheet);
    lv_label_set_text(lv_icon, "Loa");
    lv_obj_set_style_text_color(lv_icon, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_pos(lv_icon, 4, 98);

    s_sld_vol = lv_slider_create(s_sheet);
    style_slider(s_sld_vol, 0x38BDF8);
    lv_slider_set_range(s_sld_vol, 0, 100);
    lv_slider_set_value(s_sld_vol, cur_vol, LV_ANIM_OFF);
    lv_obj_set_pos(s_sld_vol, 64, 102);
    lv_obj_add_event_cb(s_sld_vol, on_vol_slider, LV_EVENT_ALL, nullptr);

    s_lbl_vol = lv_label_create(s_sheet);
    char vtxt[16];
    std::snprintf(vtxt, sizeof(vtxt), "%u%%", static_cast<unsigned>(cur_vol));
    lv_label_set_text(s_lbl_vol, vtxt);
    lv_obj_set_size(s_lbl_vol, 56, 22);
    lv_obj_set_style_text_align(s_lbl_vol, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(s_lbl_vol, 352, 98);

    // Row 3: 4 Quick Action Buttons (inner width = 440 - 4 - 24 = 412 px -> 4 x 97 + 3 x 8 = 412)
    s_btn_focus = make_quick_btn(s_sheet, 0, 97, 0x334155, LV_SYMBOL_BELL "\nHọp 30p", &s_lbl_focus);
    lv_obj_add_event_cb(s_btn_focus, on_focus_click, LV_EVENT_CLICKED, nullptr);

    s_btn_hands = make_quick_btn(s_sheet, 105, 97, 0x334155, LV_SYMBOL_AUDIO "\nTự nghe", &s_lbl_hands);
    lv_obj_add_event_cb(s_btn_hands, on_hands_free_click, LV_EVENT_CLICKED, nullptr);

    s_btn_unlock = make_quick_btn(s_sheet, 210, 97, 0x16A34A, LV_SYMBOL_OK "\nMở cửa", &s_lbl_unlock);
    lv_obj_add_event_cb(s_btn_unlock, on_unlock_event, LV_EVENT_ALL, nullptr);
    s_bar_unlock = lv_bar_create(s_btn_unlock);
    lv_obj_set_size(s_bar_unlock, 81, 6);
    lv_obj_align(s_bar_unlock, LV_ALIGN_BOTTOM_MID, 0, -2);
    lv_bar_set_range(s_bar_unlock, 0, 100);
    lv_bar_set_value(s_bar_unlock, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bar_unlock, lv_color_hex(0x1E293B), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar_unlock, lv_color_hex(0x4ADE80), LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_bar_unlock, 3, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bar_unlock, 3, LV_PART_INDICATOR);
    lv_obj_add_flag(s_bar_unlock, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* btn_qr = make_quick_btn(s_sheet, 315, 97, 0x0284C7, LV_SYMBOL_WIFI "\nQR Admin", nullptr);
    lv_obj_add_event_cb(btn_qr, on_qr_click, LV_EVENT_CLICKED, nullptr);

    update_focus_button_ui();
    update_hands_free_button_ui();
    update_unlock_button_ui();
}

void screen_quick_drawer_hide(void) {
    stop_hold_timer();
    s_dragging = false;
    if (s_backdrop) {
        lv_obj_del(s_backdrop);
        s_backdrop = nullptr;
        s_sheet = nullptr;
        s_sld_bright = nullptr;
        s_lbl_bright = nullptr;
        s_sld_vol = nullptr;
        s_lbl_vol = nullptr;
        s_btn_focus = nullptr;
        s_lbl_focus = nullptr;
        s_btn_hands = nullptr;
        s_lbl_hands = nullptr;
        s_btn_unlock = nullptr;
        s_lbl_unlock = nullptr;
        s_bar_unlock = nullptr;
    }
}

bool screen_quick_drawer_is_open(void) {
    return s_backdrop != nullptr;
}

bool screen_quick_drawer_is_dragging(void) {
    return s_dragging || s_unlock_holding;
}

void screen_quick_drawer_refresh_state(void) {
    if (!s_backdrop) return;
    update_focus_button_ui();
    update_hands_free_button_ui();
    update_unlock_button_ui();
}
