#include "screen_qr.h"

#include <cstdio>
#include <cstring>

#include "ui_kit.h"

namespace {

using namespace kit;

constexpr uint32_t AUTO_CLOSE_MS = 60000;  // it shows the Wi-Fi password

lv_obj_t* s_overlay = nullptr;
lv_timer_t* s_timer = nullptr;

// In a WIFI: code these characters must be escaped or phones read the wrong name or password.
void append_escaped(char* out, size_t cap, const char* src) {
    size_t n = std::strlen(out);
    for (; *src && n + 2 < cap; ++src) {
        if (std::strchr("\\;,:\"", *src)) out[n++] = '\\';
        out[n++] = *src;
    }
    out[n] = '\0';
}

}  // namespace

void screen_qr_show(lv_obj_t* parent, const char* ssid, const char* pass, const char* url) {
    screen_qr_hide();
    if (!parent) return;
    const bool admin = url && std::strstr(url, "/admin");
    if (!url || !url[0]) url = "http://192.168.4.1/";

    s_overlay = box(parent, 0, 0, UI_LCD_W, UI_LCD_H, BACK);
    lv_obj_set_style_text_font(s_overlay, &vn_font_16, 0);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_overlay, [](lv_event_t*) { screen_qr_hide(); }, LV_EVENT_CLICKED, nullptr);

    char code[256] = "";
    if (admin || !ssid || !ssid[0]) {
        std::snprintf(code, sizeof(code), "%s", url);
    } else {
        const bool secured = pass && pass[0];
        std::snprintf(code, sizeof(code), "WIFI:T:%s;S:", secured ? "WPA" : "nopass");
        append_escaped(code, sizeof(code) - 8, ssid);
        if (secured) {
            std::strcat(code, ";P:");
            append_escaped(code, sizeof(code) - 3, pass);
        }
        std::strcat(code, ";;");
    }
    lv_obj_t* qr = lv_qrcode_create(s_overlay, 152, lv_color_black(), lv_color_white());
    lv_qrcode_update(qr, code, std::strlen(code));
    lv_obj_set_style_border_color(qr, lv_color_white(), 0);
    lv_obj_set_style_border_width(qr, 6, 0);
    lv_obj_set_pos(qr, 8, 36);

    lv_label_set_text(label_in(s_overlay, 8, 8, 304, 21, &vn_font_16, 0x38BDF8), admin ? "Quét để mở trang quản trị" : "Quét để nối Wi-Fi của máy");
    char text[192];
    std::snprintf(text, sizeof(text), "Wi-Fi:\n%s\nMật khẩu:\n%s", ssid && ssid[0] ? ssid : "--", pass && pass[0] ? pass : "(không có)");
    lv_label_set_text(label_in(s_overlay, 180, 36, 134, 164, &vn_font_16, 0xE2E8F0, LV_TEXT_ALIGN_LEFT), text);
    lv_label_set_text(label_in(s_overlay, 4, 206, 312, 21, &vn_font_16, GREY), url);
    s_timer = lv_timer_create([](lv_timer_t*) { screen_qr_hide(); }, AUTO_CLOSE_MS, nullptr);
}

void screen_qr_hide(void) {
    if (s_timer) lv_timer_del(s_timer);
    if (s_overlay) lv_obj_del(s_overlay);
    s_timer = nullptr;
    s_overlay = nullptr;
}

bool screen_qr_is_open(void) { return s_overlay != nullptr; }
