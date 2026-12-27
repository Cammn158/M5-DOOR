#include "screen_qr.h"

#include <cstdio>
#include <cstring>

#include "vn_font_16.h"

namespace {

constexpr uint32_t kAutoCloseMs = 60000;  // it shows the Wi-Fi password

lv_obj_t* s_overlay = nullptr;
lv_timer_t* s_close_timer = nullptr;

void on_auto_close(lv_timer_t* /*t*/) { screen_qr_hide(); }

// In a WIFI: code these characters must be escaped or phones read the wrong name or password.
void append_escaped(char* out, size_t cap, const char* src) {
    size_t n = std::strlen(out);
    for (; *src && n + 2 < cap; ++src) {
        if (std::strchr("\\;,:\"", *src)) out[n++] = '\\';
        out[n++] = *src;
    }
    out[n] = '\0';
}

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
    lv_obj_set_style_pad_all(s_overlay, 0, 0);
    lv_obj_set_style_border_width(s_overlay, 0, 0);
    lv_obj_set_style_radius(s_overlay, 0, 0);
    lv_obj_clear_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_overlay, on_close_click, LV_EVENT_CLICKED, nullptr);

    // 400x420 card, border=2, pad=14 -> inner content box = 368x388
    lv_obj_t* card = lv_obj_create(s_overlay);
    lv_obj_set_size(card, 400, 420);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_pad_all(card, 14, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_style_text_font(card, &vn_font_16, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(card, LV_OBJ_FLAG_EVENT_BUBBLE);

    const bool is_admin_url = (url && std::strstr(url, "/admin") != nullptr);
    lv_obj_t* title = lv_label_create(card);
    lv_label_set_text(title, is_admin_url ? "Quét QR mở trang Quản trị (/admin)"
                                          : "Quét QR kết nối Wi-Fi cứu hộ");
    lv_obj_set_size(title, 368, 24);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0x38BDF8), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    const char* url_str = (url && url[0]) ? url : "http://192.168.4.1/";
    char qr_buf[256] = {};
    if (is_admin_url || !ssid || !ssid[0]) {
        std::snprintf(qr_buf, sizeof(qr_buf), "%s", url_str);
    } else {
        const bool secured = pass && pass[0];
        std::snprintf(qr_buf, sizeof(qr_buf), "WIFI:T:%s;S:", secured ? "WPA" : "nopass");
        append_escaped(qr_buf, sizeof(qr_buf) - 8, ssid);
        if (secured) {
            std::strcat(qr_buf, ";P:");
            append_escaped(qr_buf, sizeof(qr_buf) - 3, pass);
        }
        std::strcat(qr_buf, ";;");
    }
    lv_obj_t* qr = lv_qrcode_create(card, 196, lv_color_hex(0x000000), lv_color_hex(0xFFFFFF));
    lv_qrcode_update(qr, qr_buf, static_cast<uint32_t>(std::strlen(qr_buf)));
    lv_obj_set_style_border_color(qr, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(qr, 6, 0);
    lv_obj_align(qr, LV_ALIGN_TOP_MID, 0, 32);
    lv_obj_add_flag(qr, LV_OBJ_FLAG_EVENT_BUBBLE);

    char info[192];
    std::snprintf(info, sizeof(info), "Wi-Fi: %s\nMK: %s\nURL: %s",
                  (ssid && ssid[0]) ? ssid : "--",
                  (pass && pass[0]) ? pass : "(không mật khẩu)",
                  url_str);
    lv_obj_t* lbl = lv_label_create(card);
    lv_label_set_text(lbl, info);
    lv_obj_set_size(lbl, 368, 108);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xE2E8F0), 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 248);

    lv_obj_t* hint = lv_label_create(card);
    lv_label_set_text(hint, "Chạm bất kỳ đâu để đóng");
    lv_obj_set_size(hint, 368, 22);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x94A3B8), 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, 0);

    s_close_timer = lv_timer_create(on_auto_close, kAutoCloseMs, nullptr);
}

void screen_qr_hide(void) {
    if (s_close_timer) {
        lv_timer_del(s_close_timer);
        s_close_timer = nullptr;
    }
    if (s_overlay) {
        lv_obj_del(s_overlay);
        s_overlay = nullptr;
    }
}

bool screen_qr_is_open(void) {
    return s_overlay != nullptr;
}
