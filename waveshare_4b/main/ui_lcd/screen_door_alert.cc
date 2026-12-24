#include "screen_door_alert.h"

#include <cstdio>

#include "lab_door/nuc_hub_client.h"
#include "vn_font_16.h"

namespace {

lv_obj_t* s_alert = nullptr;
lv_timer_t* s_timer = nullptr;

void on_timer_cb(lv_timer_t* /*t*/) {
    screen_door_alert_hide();
}

void on_dismiss_click(lv_event_t* e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        screen_door_alert_hide();
    }
}

void on_bell_unlock_click(lv_event_t* e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        lv_event_stop_bubbling(e);
        door_desk_unlock_async("panel_4b");
        screen_door_alert_hide();
    }
}

void on_bell_intercom_click(lv_event_t* e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        lv_event_stop_bubbling(e);
        nuc_hub_intercom_toggle();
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
    lv_obj_set_size(s_alert, 420, show_quick_unlock ? 210 : 148);
    lv_obj_align(s_alert, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_alert, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(s_alert, LV_OPA_90, 0);
    lv_obj_set_style_radius(s_alert, 18, 0);
    lv_obj_set_style_border_width(s_alert, 3, 0);
    lv_obj_set_style_border_color(s_alert, lv_color_hex(border_hex), 0);
    lv_obj_set_style_text_font(s_alert, &vn_font_16, 0);
    lv_obj_clear_flag(s_alert, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_alert, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_alert, on_dismiss_click, LV_EVENT_CLICKED, nullptr);

    lv_obj_t* lbl_title = lv_label_create(s_alert);
    lv_label_set_text(lbl_title, title_txt);
    lv_obj_set_style_text_color(lbl_title, lv_color_hex(border_hex), 0);
    lv_obj_align(lbl_title, LV_ALIGN_TOP_MID, 0, 6);

    char body[160];
    std::snprintf(body, sizeof(body), "%s\n%s",
                  (actor && actor[0]) ? actor : "",
                  (detail && detail[0]) ? detail : "");
    lv_obj_t* lbl_body = lv_label_create(s_alert);
    lv_label_set_text(lbl_body, body);
    lv_obj_set_width(lbl_body, 384);
    lv_label_set_long_mode(lbl_body, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(lbl_body, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(lbl_body, lv_color_hex(0xF8FAFC), 0);
    lv_obj_align(lbl_body, LV_ALIGN_TOP_MID, 0, 42);

    if (show_quick_unlock) {
        lv_obj_t* btn = lv_btn_create(s_alert);
        lv_obj_set_size(btn, 180, 48);
        lv_obj_set_style_radius(btn, 12, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0x16A34A), 0);
        lv_obj_align(btn, LV_ALIGN_BOTTOM_LEFT, 8, -4);
        lv_obj_add_event_cb(btn, on_bell_unlock_click, LV_EVENT_CLICKED, nullptr);
        lv_obj_t* lb = lv_label_create(btn);
        lv_label_set_text(lb, LV_SYMBOL_OK " MỞ CỬA");
        lv_obj_center(lb);

        lv_obj_t* btn_ic = lv_btn_create(s_alert);
        lv_obj_set_size(btn_ic, 180, 48);
        lv_obj_set_style_radius(btn_ic, 12, 0);
        lv_obj_set_style_bg_color(btn_ic, lv_color_hex(0x0284C7), 0);
        lv_obj_align(btn_ic, LV_ALIGN_BOTTOM_RIGHT, -8, -4);
        lv_obj_add_event_cb(btn_ic, on_bell_intercom_click, LV_EVENT_CLICKED, nullptr);
        lv_obj_t* lic = lv_label_create(btn_ic);
        lv_label_set_text(lic, LV_SYMBOL_CALL " ĐÀM THOẠI");
        lv_obj_center(lic);
    }

    uint32_t dur = (duration_ms > 500) ? duration_ms : 3000;
    s_timer = lv_timer_create(on_timer_cb, dur, nullptr);
    lv_timer_set_repeat_count(s_timer, 1);
}

void screen_door_alert_hide(void) {
    if (s_timer) {
        lv_timer_del(s_timer);
        s_timer = nullptr;
    }
    if (s_alert) {
        lv_obj_del(s_alert);
        s_alert = nullptr;
    }
}
