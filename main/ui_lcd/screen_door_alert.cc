#include "screen_door_alert.h"

#include <stdio.h>

#include "vn_font_16.h"

namespace {

lv_obj_t* s_modal = nullptr;
lv_obj_t* s_card = nullptr;
lv_obj_t* s_lbl_title = nullptr;
lv_obj_t* s_lbl_body = nullptr;
lv_timer_t* s_hide_timer = nullptr;

void hide_timer_cb(lv_timer_t* t) {
    (void)t;
    screen_door_alert_hide();
}

void on_modal_click(lv_event_t* e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        screen_door_alert_hide();
    }
}

void event_appearance(DoorUiEvent evt, const char** out_title, uint32_t* out_color) {
    switch (evt) {
        case DoorUiEvent::UnlockOk:
            *out_title = LV_SYMBOL_OK " MỞ CỬA THÀNH CÔNG";
            *out_color = 0x16A34A;
            break;
        case DoorUiEvent::UnlockDenied:
            *out_title = LV_SYMBOL_CLOSE " TỪ CHỐI MỞ CỬA";
            *out_color = 0xDC2626;
            break;
        case DoorUiEvent::DoorbellRung:
            *out_title = LV_SYMBOL_BELL " CÓ KHÁCH BẤM CHUÔNG";
            *out_color = 0xD97706;
            break;
        case DoorUiEvent::FaceMatched:
            *out_title = LV_SYMBOL_OK " NHẬN DIỆN KHUÔN MẶT";
            *out_color = 0x16A34A;
            break;
        case DoorUiEvent::FaceDenied:
        default:
            *out_title = LV_SYMBOL_WARNING " KHUÔN MẶT BỊ TỪ CHỐI";
            *out_color = 0xDC2626;
            break;
    }
}

}  // namespace

void screen_door_alert_show(lv_obj_t* parent,
                            DoorUiEvent evt,
                            const char* actor,
                            const char* detail,
                            uint32_t duration_ms) {
    if (parent == nullptr) {
        return;
    }

    if (s_modal == nullptr) {
        s_modal = lv_obj_create(parent);
        lv_obj_set_pos(s_modal, 0, 0);
        lv_obj_set_size(s_modal, 320, 240);
        lv_obj_set_style_bg_color(s_modal, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(s_modal, LV_OPA_60, 0);
        lv_obj_set_style_border_width(s_modal, 0, 0);
        lv_obj_set_style_radius(s_modal, 0, 0);
        lv_obj_set_style_text_font(s_modal, &vn_font_16, 0);
        lv_obj_clear_flag(s_modal, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(s_modal, on_modal_click, LV_EVENT_CLICKED, nullptr);

        s_card = lv_obj_create(s_modal);
        lv_obj_set_size(s_card, 276, 136);
        lv_obj_center(s_card);
        lv_obj_set_style_radius(s_card, 12, 0);
        lv_obj_set_style_border_width(s_card, 2, 0);
        lv_obj_set_style_border_color(s_card, lv_color_white(), 0);
        lv_obj_set_style_pad_all(s_card, 12, 0);
        lv_obj_clear_flag(s_card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(s_card, on_modal_click, LV_EVENT_CLICKED, nullptr);

        s_lbl_title = lv_label_create(s_card);
        lv_obj_align(s_lbl_title, LV_ALIGN_TOP_MID, 0, 4);
        lv_obj_set_style_text_color(s_lbl_title, lv_color_white(), 0);

        s_lbl_body = lv_label_create(s_card);
        lv_obj_set_width(s_lbl_body, 248);
        lv_label_set_long_mode(s_lbl_body, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(s_lbl_body, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(s_lbl_body, lv_color_hex(0xF8FAFC), 0);
        lv_obj_align(s_lbl_body, LV_ALIGN_CENTER, 0, 14);
    }

    const char* title = "";
    uint32_t bg_color = 0x1E293B;
    event_appearance(evt, &title, &bg_color);

    lv_obj_set_style_bg_color(s_card, lv_color_hex(bg_color), 0);
    lv_label_set_text(s_lbl_title, title);

    char body[160] = {};
    snprintf(body, sizeof(body), "%s\n%s",
             (actor && actor[0]) ? actor : "Hệ thống",
             (detail && detail[0]) ? detail : "");
    lv_label_set_text(s_lbl_body, body);

    lv_obj_clear_flag(s_modal, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_modal);

    uint32_t ms = (duration_ms == 0) ? 3000 : duration_ms;
    // Keep default infinite repeat (-1) and pause on hide: in LVGL 8.x, repeat_count=1
    // auto-deletes the timer after its first firing, turning s_hide_timer into a dangling pointer.
    if (s_hide_timer == nullptr) {
        s_hide_timer = lv_timer_create(hide_timer_cb, ms, nullptr);
    } else {
        lv_timer_set_period(s_hide_timer, ms);
        lv_timer_reset(s_hide_timer);
        lv_timer_resume(s_hide_timer);
    }
}

void screen_door_alert_hide(void) {
    if (s_modal != nullptr) {
        lv_obj_add_flag(s_modal, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_hide_timer != nullptr) {
        lv_timer_pause(s_hide_timer);
    }
}
