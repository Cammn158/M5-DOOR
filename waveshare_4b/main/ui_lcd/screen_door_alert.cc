#include "screen_door_alert.h"

#include <algorithm>
#include <cstdio>

#include "esp_timer.h"
#include "lab_door/nuc_hub_client.h"
#include "ui_lcd_internal.h"
#include "vn_font_16.h"

namespace {

lv_obj_t* s_alert = nullptr;
lv_obj_t* s_bar_cd = nullptr;
lv_timer_t* s_timer = nullptr;
int64_t s_start_ms = 0;
uint32_t s_total_ms = 3000;
int64_t s_unlock_press_ms = 0;  // 0 = the unlock button is not being held

// The popup may appear right under a finger that was aiming at something else.
constexpr int64_t kIgnoreTouchMs = 500;
constexpr int64_t kUnlockHoldMs = 800;

int64_t now_ms() { return esp_timer_get_time() / 1000LL; }

void on_timer_cb(lv_timer_t* /*t*/) {
    if (!s_alert) {
        screen_door_alert_hide();
        return;
    }
    int64_t elapsed = now_ms() - s_start_ms;
    if (elapsed >= static_cast<int64_t>(s_total_ms)) {
        screen_door_alert_hide();
        return;
    }
    if (s_bar_cd && s_total_ms > 0) {
        int rem_pct = static_cast<int>(std::clamp<int64_t>(
            100LL - (elapsed * 100LL) / static_cast<int64_t>(s_total_ms), 0LL, 100LL));
        lv_bar_set_value(s_bar_cd, rem_pct, LV_ANIM_OFF);
    }
}

void on_dismiss_click(lv_event_t* e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        ui_lcd_note_user_touch();
        if (now_ms() - s_start_ms < kIgnoreTouchMs) return;
        screen_door_alert_hide();
    }
}

// Same rule as the dashboard: a tap during opening hours, a 0.8 s hold otherwise.
void on_bell_unlock_event(lv_event_t* e) {
    const lv_event_code_t code = lv_event_get_code(e);
    const int64_t t = now_ms();
    if (code == LV_EVENT_PRESSED) {
        ui_lcd_note_user_touch();
        s_unlock_press_ms = (t - s_start_ms >= kIgnoreTouchMs) ? t : 0;
        return;
    }
    if (code == LV_EVENT_PRESS_LOST) {
        s_unlock_press_ms = 0;
        return;
    }
    if (code != LV_EVENT_PRESSING && code != LV_EVENT_CLICKED) return;
    if (s_unlock_press_ms == 0) return;
    if (ui_lcd_unlock_needs_hold() ? (t - s_unlock_press_ms < kUnlockHoldMs) : (code != LV_EVENT_CLICKED)) return;
    s_unlock_press_ms = 0;
    lv_indev_wait_release(lv_indev_get_act());
    ui_lcd_unlock_from_panel();
    screen_door_alert_hide();
}

void on_bell_intercom_click(lv_event_t* e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        lv_event_stop_bubbling(e);
        ui_lcd_note_user_touch();
        if (now_ms() - s_start_ms < kIgnoreTouchMs) return;
        // Start 2-way Intercom (auto-pauses Xiaozhi/music via xiaozhi_set_mic_paused)
        // and dismiss popup while keeping the red Ambient Edge Frame active.
        if (!nuc_hub_intercom_is_active()) {
            nuc_hub_intercom_start();
        }
        screen_door_alert_hide();
    }
}

}  // namespace

void screen_door_alert_show(lv_obj_t* parent, DoorUiEvent evt, const char* actor, const char* detail, uint32_t duration_ms) {
    screen_door_alert_hide();
    if (!parent) return;

    uint32_t border_hex = 0x22C55E;
    const char* title_txt = "ĐÃ MỞ CỬA";
    bool show_quick_unlock = false;

    switch (evt) {
        case DoorUiEvent::UnlockOk:
            border_hex = 0x22C55E;
            title_txt = LV_SYMBOL_OK " ĐÃ MỞ CỬA";
            break;
        case DoorUiEvent::FaceMatched:
            border_hex = 0x10B981;
            title_txt = LV_SYMBOL_OK " NHẬN DIỆN KHUÔN MẶT";
            break;
        case DoorUiEvent::DoorbellRung:
            border_hex = 0xF59E0B;
            title_txt = LV_SYMBOL_BELL " CÓ KHÁCH BẤM CHUÔNG!";
            show_quick_unlock = true;
            break;
        case DoorUiEvent::FaceDenied:
            border_hex = 0xEF4444;
            title_txt = LV_SYMBOL_CLOSE " TỪ CHỐI KHUÔN MẶT";
            break;
        case DoorUiEvent::UnlockDenied:
        default:
            border_hex = 0xEF4444;
            title_txt = LV_SYMBOL_CLOSE " TỪ CHỐI / ĐÃ KHÓA";
            break;
    }

    s_alert = lv_obj_create(parent);
    lv_obj_set_size(s_alert, 420, show_quick_unlock ? 216 : 152);
    lv_obj_align(s_alert, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_alert, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(s_alert, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_alert, 18, 0);
    lv_obj_set_style_border_width(s_alert, 3, 0);
    lv_obj_set_style_border_color(s_alert, lv_color_hex(border_hex), 0);
    lv_obj_set_style_shadow_width(s_alert, 0, 0);
    lv_obj_set_style_text_font(s_alert, &vn_font_16, 0);
    lv_obj_clear_flag(s_alert, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_alert, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_alert, on_dismiss_click, LV_EVENT_CLICKED, nullptr);

    lv_obj_t* lbl_title = lv_label_create(s_alert);
    lv_label_set_text(lbl_title, title_txt);
    lv_obj_set_style_text_color(lbl_title, lv_color_hex(border_hex), 0);
    lv_obj_align(lbl_title, LV_ALIGN_TOP_MID, 0, 4);

    char body[160];
    std::snprintf(body, sizeof(body), "%s%s%s",
                  (actor && actor[0]) ? actor : "",
                  (actor && actor[0] && detail && detail[0]) ? "\n" : "",
                  (detail && detail[0]) ? detail : "");
    lv_obj_t* lbl_body = lv_label_create(s_alert);
    lv_label_set_text(lbl_body, body);
    lv_obj_set_width(lbl_body, 384);
    lv_label_set_long_mode(lbl_body, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(lbl_body, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(lbl_body, lv_color_hex(0xF8FAFC), 0);
    lv_obj_align(lbl_body, LV_ALIGN_TOP_MID, 0, 38);

    if (show_quick_unlock) {
        lv_obj_t* btn = lv_btn_create(s_alert);
        lv_obj_set_size(btn, 184, 56);
        lv_obj_set_style_radius(btn, 12, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0x16A34A), 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_align(btn, LV_ALIGN_BOTTOM_LEFT, 0, -14);
        lv_obj_add_event_cb(btn, on_bell_unlock_event, LV_EVENT_ALL, nullptr);
        lv_obj_t* lb = lv_label_create(btn);
        lv_label_set_text(lb, ui_lcd_unlock_needs_hold() ? LV_SYMBOL_WARNING " GIỮ ĐỂ MỞ" : LV_SYMBOL_OK " MỞ CỬA");
        if (ui_lcd_unlock_needs_hold()) lv_obj_set_style_bg_color(btn, lv_color_hex(0xB45309), 0);
        lv_obj_center(lb);

        lv_obj_t* btn_ic = lv_btn_create(s_alert);
        lv_obj_set_size(btn_ic, 184, 56);
        lv_obj_set_style_radius(btn_ic, 12, 0);
        lv_obj_set_style_bg_color(btn_ic, lv_color_hex(0x0284C7), 0);
        lv_obj_set_style_shadow_width(btn_ic, 0, 0);
        lv_obj_align(btn_ic, LV_ALIGN_BOTTOM_RIGHT, 0, -14);
        lv_obj_add_event_cb(btn_ic, on_bell_intercom_click, LV_EVENT_CLICKED, nullptr);
        lv_obj_t* lic = lv_label_create(btn_ic);
        lv_label_set_text(lic, LV_SYMBOL_CALL " NÓI CHUYỆN");
        lv_obj_center(lic);
    }

    // 4px smooth countdown bar at bottom edge
    s_bar_cd = lv_bar_create(s_alert);
    lv_obj_set_size(s_bar_cd, 384, 4);
    lv_obj_align(s_bar_cd, LV_ALIGN_BOTTOM_MID, 0, -2);
    lv_bar_set_range(s_bar_cd, 0, 100);
    lv_bar_set_value(s_bar_cd, 100, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bar_cd, lv_color_hex(0x1E293B), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_bar_cd, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar_cd, lv_color_hex(border_hex), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_bar_cd, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_bar_cd, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bar_cd, 2, LV_PART_INDICATOR);
    lv_obj_set_style_shadow_width(s_bar_cd, 0, LV_PART_MAIN);

    s_total_ms = (duration_ms > 500) ? duration_ms : 3000;
    s_start_ms = now_ms();
    s_unlock_press_ms = 0;
    s_timer = lv_timer_create(on_timer_cb, 50, nullptr);
}

void screen_door_alert_hide(void) {
    if (s_timer) {
        lv_timer_del(s_timer);
        s_timer = nullptr;
    }
    if (s_alert) {
        lv_obj_del(s_alert);
        s_alert = nullptr;
        s_bar_cd = nullptr;
    }
}

bool screen_door_alert_is_open(void) {
    return s_alert != nullptr;
}
