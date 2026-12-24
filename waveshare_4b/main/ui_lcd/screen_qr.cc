#include "screen_qr.h"

#include <cstdio>
#include <cstring>

#include "vn_font_16.h"

namespace {

lv_obj_t* s_overlay = nullptr;

void on_close_click(lv_event_t* e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        screen_qr_hide();
    }
}

}  // namespace

void screen_qr_show(lv_obj_t* parent, const char* ssid, const char* pass, const char* url) {
    screen_qr_hide();
    if (!parent) return;

    s_overlay = lv_obj_create(parent);
    lv_obj_set_size(s_overlay, 480, 480);
    lv_obj_set_pos(s_overlay, 0, 0);
    lv_obj_set_style_bg_color(s_overlay, lv_color_hex(0x020617), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_90, 0);
    lv_obj_set_style_border_width(s_overlay, 0, 0);
    lv_obj_set_style_radius(s_overlay, 0, 0);
    lv_obj_clear_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_overlay, on_close_click, LV_EVENT_CLICKED, nullptr);

    lv_obj_t* card = lv_obj_create(s_overlay);
    lv_obj_set_size(card, 400, 420);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_text_font(card, &vn_font_16, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* title = lv_label_create(card);
    lv_label_set_text(title, "Quét QR mở trang Quản trị / Wi-Fi");
    lv_obj_set_style_text_color(title, lv_color_hex(0x38BDF8), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 4);

    const char* qr_data = (url && url[0]) ? url : "http://192.168.4.1/";
    lv_obj_t* qr = lv_qrcode_create(card, 220, lv_color_hex(0x000000), lv_color_hex(0xFFFFFF));
    lv_qrcode_update(qr, qr_data, static_cast<uint32_t>(std::strlen(qr_data)));
    lv_obj_set_style_border_color(qr, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(qr, 8, 0);
    lv_obj_align(qr, LV_ALIGN_CENTER, 0, -24);

    char info[192];
    std::snprintf(info, sizeof(info), "Wi-Fi: %s  |  MK: %s\nURL: %s",
                  (ssid && ssid[0]) ? ssid : "--",
                  (pass && pass[0]) ? pass : "(không mật khẩu)",
                  qr_data);
    lv_obj_t* lbl = lv_label_create(card);
    lv_label_set_text(lbl, info);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xE2E8F0), 0);
    lv_obj_align(lbl, LV_ALIGN_BOTTOM_MID, 0, -34);

    lv_obj_t* hint = lv_label_create(card);
    lv_label_set_text(hint, "Chạm bất kỳ đâu để đóng");
    lv_obj_set_style_text_color(hint, lv_color_hex(0x94A3B8), 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -4);
}

void screen_qr_hide(void) {
    if (s_overlay) {
        lv_obj_del(s_overlay);
        s_overlay = nullptr;
    }
}
