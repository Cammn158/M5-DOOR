#include "screen_qr.h"

#include <stdio.h>
#include <string.h>

#include "ui_lcd_bridge.h"
#include "vn_font_16.h"

namespace {

lv_obj_t* s_overlay = nullptr;
lv_obj_t* s_qr = nullptr;
lv_obj_t* s_lbl_info = nullptr;

void on_close_click(lv_event_t* e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        ui_lcd_hide_qr();
    }
}

void format_wifi_qr_payload(const char* ssid, const char* pass, const char* url, char* out, size_t out_len) {
    if (ssid != nullptr && ssid[0] != '\0') {
        if (pass != nullptr && pass[0] != '\0') {
            snprintf(out, out_len, "WIFI:T:WPA;S:%s;P:%s;;", ssid, pass);
        } else {
            snprintf(out, out_len, "WIFI:T:nopass;S:%s;;", ssid);
        }
    } else if (url != nullptr && url[0] != '\0') {
        snprintf(out, out_len, "%s", url);
    } else {
        snprintf(out, out_len, "http://192.168.4.1/");
    }
}

}  // namespace

void screen_qr_show(lv_obj_t* parent, const char* ssid, const char* pass, const char* url) {
    if (parent == nullptr) {
        return;
    }

    if (s_overlay == nullptr) {
        s_overlay = lv_obj_create(parent);
        lv_obj_set_pos(s_overlay, 0, 0);
        lv_obj_set_size(s_overlay, 320, 240);
        lv_obj_set_style_bg_color(s_overlay, lv_color_hex(0x0F172A), 0);
        lv_obj_set_style_bg_opa(s_overlay, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_overlay, 0, 0);
        lv_obj_set_style_radius(s_overlay, 0, 0);
        lv_obj_set_style_pad_all(s_overlay, 10, 0);
        lv_obj_set_style_text_font(s_overlay, &vn_font_16, 0);
        lv_obj_clear_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);

        s_qr = lv_qrcode_create(s_overlay, 140, lv_color_black(), lv_color_white());
        lv_obj_set_pos(s_qr, 8, 22);
        lv_obj_set_style_border_color(s_qr, lv_color_white(), 0);
        lv_obj_set_style_border_width(s_qr, 6, 0);

        s_lbl_info = lv_label_create(s_overlay);
        lv_obj_set_pos(s_lbl_info, 160, 22);
        lv_obj_set_width(s_lbl_info, 146);
        lv_label_set_long_mode(s_lbl_info, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_color(s_lbl_info, lv_color_hex(0xF8FAFC), 0);

        lv_obj_t* btn_close = lv_btn_create(s_overlay);
        lv_obj_set_pos(btn_close, 160, 176);
        lv_obj_set_size(btn_close, 142, 42);
        lv_obj_set_style_bg_color(btn_close, lv_color_hex(0x0284C7), 0);
        lv_obj_set_style_radius(btn_close, 8, 0);
        lv_obj_add_event_cb(btn_close, on_close_click, LV_EVENT_CLICKED, nullptr);
        lv_obj_t* lbl_close = lv_label_create(btn_close);
        lv_label_set_text(lbl_close, "Đóng");
        lv_obj_center(lbl_close);
    }

    char payload[256] = {};
    format_wifi_qr_payload(ssid, pass, url, payload, sizeof(payload));
    lv_qrcode_update(s_qr, payload, strlen(payload));

    char info[256] = {};
    snprintf(info, sizeof(info), "Quét mã Wi-Fi:\nSSID: %s\nMK: %s\n\nURL:\n%s",
             (ssid && ssid[0]) ? ssid : "-",
             (pass && pass[0]) ? pass : "(Không)",
             (url && url[0]) ? url : "http://192.168.4.1/");
    lv_label_set_text(s_lbl_info, info);

    lv_obj_clear_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_overlay);
}

void screen_qr_hide(void) {
    if (s_overlay != nullptr) {
        lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
    }
}
