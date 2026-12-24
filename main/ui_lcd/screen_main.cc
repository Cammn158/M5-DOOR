#include "screen_main.h"

#include <stdio.h>
#include <string.h>

#include "vn_font_16.h"

namespace {

lv_obj_t* s_root = nullptr;
lv_obj_t* s_lbl_clock = nullptr;
lv_obj_t* s_lbl_icons = nullptr;
lv_obj_t* s_badge_door = nullptr;
lv_obj_t* s_lbl_badge = nullptr;
lv_obj_t* s_lbl_hours = nullptr;
lv_obj_t* s_lbl_net = nullptr;
lv_obj_t* s_card_xz = nullptr;
lv_obj_t* s_lbl_xz_state = nullptr;
lv_obj_t* s_lbl_xz_sub = nullptr;
lv_obj_t* s_btn_talk = nullptr;
lv_obj_t* s_btn_bell = nullptr;
lv_obj_t* s_lbl_bell = nullptr;
DoorStatus s_cached_status = {};
bool s_has_cached_status = false;

void on_talk_event(lv_event_t* e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        xiaozhi_on_touch_press();
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        xiaozhi_on_touch_release();
    }
}

void on_unlock_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    esp_err_t err = door_desk_unlock_async("m5_desk");
    if (err == ESP_ERR_TIMEOUT) {
        ui_lcd_show_door_alert(DoorUiEvent::UnlockDenied, "M5 tại bàn",
                               "Đang xử lý lệnh mở cửa...", 1500);
    }
}

void on_qr_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    WifiConfig wcfg = {};
    door_get_wifi_config(&wcfg);
    DoorStatus st = s_has_cached_status ? s_cached_status : door_get_status();

    const char* ssid = wcfg.ap_ssid[0] ? wcfg.ap_ssid : DEFAULT_AP_SETUP_SSID;
    const char* pass = wcfg.ap_pass[0] ? wcfg.ap_pass : DEFAULT_AP_SETUP_PASS;
    char url[64] = {};
    if (st.ap_ip[0] != '\0') {
        // When SoftAP is active (AP+STA or fallback), QR connects phones straight to the door hotspot
        snprintf(url, sizeof(url), "http://%s/", st.ap_ip);
    } else if (st.sta_connected && st.sta_ip[0] != '\0') {
        snprintf(url, sizeof(url), "http://%s/", st.sta_ip);
        if (wcfg.sta_ssid[0] != '\0') {
            ssid = wcfg.sta_ssid;
            pass = wcfg.sta_pass;
        }
    } else {
        snprintf(url, sizeof(url), "http://192.168.4.1/");
    }
    ui_lcd_show_qr(ssid, pass, url);
}

void apply_card_style(lv_obj_t* obj, uint32_t bg_hex) {
    lv_obj_set_style_bg_color(obj, lv_color_hex(bg_hex), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(obj, 1, 0);
    lv_obj_set_style_border_color(obj, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(obj, 10, 0);
    lv_obj_set_style_pad_all(obj, 8, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

}  // namespace

lv_obj_t* screen_main_create(void) {
    s_root = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(s_root, &vn_font_16, 0);
    lv_obj_set_style_text_color(s_root, lv_color_hex(0xF8FAFC), 0);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);

    // Top status bar
    lv_obj_t* top_bar = lv_obj_create(s_root);
    lv_obj_set_pos(top_bar, 0, 0);
    lv_obj_set_size(top_bar, 320, 30);
    lv_obj_set_style_bg_color(top_bar, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_width(top_bar, 0, 0);
    lv_obj_set_style_radius(top_bar, 0, 0);
    lv_obj_set_style_pad_hor(top_bar, 8, 0);
    lv_obj_set_style_pad_ver(top_bar, 4, 0);
    lv_obj_clear_flag(top_bar, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_clock = lv_label_create(top_bar);
    lv_label_set_text(s_lbl_clock, "--:--:--");
    lv_obj_align(s_lbl_clock, LV_ALIGN_LEFT_MID, 0, 0);

    s_lbl_icons = lv_label_create(top_bar);
    lv_label_set_text(s_lbl_icons, LV_SYMBOL_WIFI "  --%");
    lv_obj_set_style_text_color(s_lbl_icons, lv_color_hex(0x94A3B8), 0);
    lv_obj_align(s_lbl_icons, LV_ALIGN_RIGHT_MID, 0, 0);

    // Door status card
    lv_obj_t* card_door = lv_obj_create(s_root);
    lv_obj_set_pos(card_door, 8, 36);
    lv_obj_set_size(card_door, 304, 62);
    apply_card_style(card_door, 0x1E293B);

    s_badge_door = lv_obj_create(card_door);
    lv_obj_set_pos(s_badge_door, 0, 0);
    lv_obj_set_size(s_badge_door, 114, 26);
    lv_obj_set_style_bg_color(s_badge_door, lv_color_hex(0x16A34A), 0);
    lv_obj_set_style_border_width(s_badge_door, 0, 0);
    lv_obj_set_style_radius(s_badge_door, 6, 0);
    lv_obj_set_style_pad_all(s_badge_door, 2, 0);
    lv_obj_clear_flag(s_badge_door, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_badge = lv_label_create(s_badge_door);
    lv_label_set_text(s_lbl_badge, "Trong giờ");
    lv_obj_center(s_lbl_badge);

    s_lbl_net = lv_label_create(card_door);
    lv_label_set_text(s_lbl_net, "192.168.4.1");
    lv_obj_set_style_text_color(s_lbl_net, lv_color_hex(0x94A3B8), 0);
    lv_obj_align(s_lbl_net, LV_ALIGN_TOP_RIGHT, 0, 2);

    s_lbl_hours = lv_label_create(card_door);
    lv_label_set_text(s_lbl_hours, "Giờ mở cửa: 08:00 - 21:30");
    lv_obj_set_style_text_color(s_lbl_hours, lv_color_hex(0xCBD5E1), 0);
    lv_obj_align(s_lbl_hours, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    // Xiaozhi AI touch-and-hold card
    s_card_xz = lv_obj_create(s_root);
    lv_obj_set_pos(s_card_xz, 8, 104);
    lv_obj_set_size(s_card_xz, 304, 74);
    apply_card_style(s_card_xz, 0x172554);
    lv_obj_add_flag(s_card_xz, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_card_xz, on_talk_event, LV_EVENT_ALL, nullptr);

    s_lbl_xz_state = lv_label_create(s_card_xz);
    lv_label_set_text(s_lbl_xz_state, LV_SYMBOL_AUDIO " Xiaozhi • Sẵn sàng");
    lv_obj_set_style_text_color(s_lbl_xz_state, lv_color_hex(0x38BDF8), 0);
    lv_obj_align(s_lbl_xz_state, LV_ALIGN_TOP_LEFT, 0, 0);

    s_lbl_xz_sub = lv_label_create(s_card_xz);
    lv_label_set_text(s_lbl_xz_sub, "Giữ nút Nói hoặc khung này để trò chuyện");
    lv_label_set_long_mode(s_lbl_xz_sub, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_lbl_xz_sub, 284);
    lv_obj_set_style_text_color(s_lbl_xz_sub, lv_color_hex(0xE2E8F0), 0);
    lv_obj_align(s_lbl_xz_sub, LV_ALIGN_TOP_LEFT, 0, 22);

    // Bottom 3 touch buttons
    s_btn_talk = lv_btn_create(s_root);
    lv_obj_set_pos(s_btn_talk, 8, 184);
    lv_obj_set_size(s_btn_talk, 98, 48);
    lv_obj_set_style_bg_color(s_btn_talk, lv_color_hex(0x0284C7), 0);
    lv_obj_set_style_bg_color(s_btn_talk, lv_color_hex(0x0369A1), LV_STATE_PRESSED);
    lv_obj_set_style_radius(s_btn_talk, 10, 0);
    lv_obj_add_event_cb(s_btn_talk, on_talk_event, LV_EVENT_ALL, nullptr);
    lv_obj_t* lbl_talk = lv_label_create(s_btn_talk);
    lv_label_set_text(lbl_talk, LV_SYMBOL_AUDIO " Nói");
    lv_obj_center(lbl_talk);

    s_btn_bell = lv_btn_create(s_root);
    lv_obj_set_pos(s_btn_bell, 111, 184);
    lv_obj_set_size(s_btn_bell, 98, 48);
    lv_obj_set_style_bg_color(s_btn_bell, lv_color_hex(0x16A34A), 0);
    lv_obj_set_style_bg_color(s_btn_bell, lv_color_hex(0x15803D), LV_STATE_PRESSED);
    lv_obj_set_style_radius(s_btn_bell, 10, 0);
    lv_obj_add_event_cb(s_btn_bell, on_unlock_click, LV_EVENT_CLICKED, nullptr);
    s_lbl_bell = lv_label_create(s_btn_bell);
    lv_label_set_text(s_lbl_bell, LV_SYMBOL_OK " Mở cửa");
    lv_obj_center(s_lbl_bell);

    lv_obj_t* btn_qr = lv_btn_create(s_root);
    lv_obj_set_pos(btn_qr, 214, 184);
    lv_obj_set_size(btn_qr, 98, 48);
    lv_obj_set_style_bg_color(btn_qr, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(btn_qr, 10, 0);
    lv_obj_add_event_cb(btn_qr, on_qr_click, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* lbl_qr = lv_label_create(btn_qr);
    lv_label_set_text(lbl_qr, "QR Wi-Fi");
    lv_obj_center(lbl_qr);

    return s_root;
}

void screen_main_update_status(const DoorStatus* status, const BatteryStatus* batt) {
    if (status != nullptr) {
        s_cached_status = *status;
        s_has_cached_status = true;
    }
    if (s_root == nullptr) {
        return;
    }
    if (status != nullptr) {
        // Extract HH:MM:SS from rtc_iso ("YYYY-MM-DDTHH:MM:SS") if available
        const char* tpart = strchr(status->rtc_iso, 'T');
        if (tpart != nullptr && strlen(tpart + 1) >= 8) {
            char clk[16] = {};
            snprintf(clk, sizeof(clk), "%.8s", tpart + 1);
            lv_label_set_text(s_lbl_clock, clk);
        } else if (status->rtc_iso[0] != '\0') {
            lv_label_set_text(s_lbl_clock, status->rtc_iso);
        }

        if (status->lockdown) {
            lv_obj_set_style_bg_color(s_badge_door, lv_color_hex(0xDC2626), 0);
            lv_label_set_text(s_lbl_badge, "Lockdown");
        } else if (status->latched_open) {
            lv_obj_set_style_bg_color(s_badge_door, lv_color_hex(0x0284C7), 0);
            lv_label_set_text(s_lbl_badge, "Đang giữ mở");
        } else if (status->allowed_now) {
            lv_obj_set_style_bg_color(s_badge_door, lv_color_hex(0x16A34A), 0);
            lv_label_set_text(s_lbl_badge, "Trong giờ");
        } else {
            lv_obj_set_style_bg_color(s_badge_door, lv_color_hex(0xD97706), 0);
            lv_label_set_text(s_lbl_badge, "Ngoài giờ");
        }

        if (s_btn_bell != nullptr && s_lbl_bell != nullptr) {
            if (status->hub_enabled && !status->hub_online) {
                lv_obj_set_style_bg_color(s_btn_bell, lv_color_hex(0xD97706), 0);
                lv_label_set_text(s_lbl_bell, LV_SYMBOL_WARNING " Mở cửa");
            } else {
                lv_obj_set_style_bg_color(s_btn_bell, lv_color_hex(0x16A34A), 0);
                lv_label_set_text(s_lbl_bell, LV_SYMBOL_OK " Mở cửa");
            }
        }

        char hrs[48] = {};
        if (status->today.enabled) {
            snprintf(hrs, sizeof(hrs), "Hôm nay: %02u:%02u - %02u:%02u",
                     (unsigned)(status->today.open_hhmm / 100),
                     (unsigned)(status->today.open_hhmm % 100),
                     (unsigned)(status->today.close_hhmm / 100),
                     (unsigned)(status->today.close_hhmm % 100));
        } else {
            snprintf(hrs, sizeof(hrs), "Hôm nay: Nghỉ");
        }
        lv_label_set_text(s_lbl_hours, hrs);

        if (status->hub_enabled) {
            if (status->hub_online && status->cam_online) {
                lv_label_set_text(s_lbl_net, "NUC+Atom: OK");
                lv_obj_set_style_text_color(s_lbl_net, lv_color_hex(0x4ADE80), 0);
            } else if (status->hub_online) {
                lv_label_set_text(s_lbl_net, "NUC OK / Atom Off");
                lv_obj_set_style_text_color(s_lbl_net, lv_color_hex(0xFBBF24), 0);
            } else {
                lv_label_set_text(s_lbl_net, "NUC: Offline");
                lv_obj_set_style_text_color(s_lbl_net, lv_color_hex(0xF87171), 0);
            }
        } else {
            const char* ip = (status->sta_connected && status->sta_ip[0] != '\0')
                                 ? status->sta_ip
                                 : (status->ap_ip[0] != '\0' ? status->ap_ip : "192.168.4.1");
            lv_label_set_text(s_lbl_net, ip);
            lv_obj_set_style_text_color(s_lbl_net, lv_color_hex(0x94A3B8), 0);
        }
    }

    if (batt != nullptr || status != nullptr) {
        const char* wifi_sym = (status && status->sta_connected) ? LV_SYMBOL_WIFI : "AP";
        const char* ai_txt = (status && status->xiaozhi_connected) ? "AI" : "--";
        const char* cam_txt = (status && status->cam_online) ? "Cam" : "";
        uint8_t pct = batt ? batt->percent : 100;
        const char* chg = (batt && batt->charging) ? LV_SYMBOL_CHARGE : LV_SYMBOL_BATTERY_FULL;

        char top_info[48] = {};
        snprintf(top_info, sizeof(top_info), "%s %s %s %s %u%%",
                 wifi_sym, ai_txt, cam_txt, chg, (unsigned)pct);
        lv_label_set_text(s_lbl_icons, top_info);

        if (status && static_cast<XiaozhiState>(status->xiaozhi_state) == XiaozhiState::Idle) {
            if (status->xiaozhi_connected) {
                lv_label_set_text(s_lbl_xz_state, LV_SYMBOL_AUDIO " Xiaozhi • Sẵn sàng");
                lv_obj_set_style_text_color(s_lbl_xz_state, lv_color_hex(0x38BDF8), 0);
            } else {
                lv_label_set_text(s_lbl_xz_state, LV_SYMBOL_AUDIO " Xiaozhi • Offline");
                lv_obj_set_style_text_color(s_lbl_xz_state, lv_color_hex(0xFBBF24), 0);
            }
        }
    }
}

void screen_main_set_xiaozhi_state(XiaozhiState state, const char* subtitle) {
    if (s_root == nullptr) {
        return;
    }
    switch (state) {
        case XiaozhiState::Listening:
            lv_label_set_text(s_lbl_xz_state, LV_SYMBOL_AUDIO " Xiaozhi • Đang nghe...");
            lv_obj_set_style_text_color(s_lbl_xz_state, lv_color_hex(0x38BDF8), 0);
            lv_obj_set_style_border_color(s_card_xz, lv_color_hex(0x38BDF8), 0);
            break;
        case XiaozhiState::Speaking:
            lv_label_set_text(s_lbl_xz_state, LV_SYMBOL_VOLUME_MAX " Xiaozhi • Đang nói");
            lv_obj_set_style_text_color(s_lbl_xz_state, lv_color_hex(0x4ADE80), 0);
            lv_obj_set_style_border_color(s_card_xz, lv_color_hex(0x22C55E), 0);
            break;
        case XiaozhiState::Error:
            lv_label_set_text(s_lbl_xz_state, LV_SYMBOL_WARNING " Xiaozhi • Lỗi");
            lv_obj_set_style_text_color(s_lbl_xz_state, lv_color_hex(0xF87171), 0);
            lv_obj_set_style_border_color(s_card_xz, lv_color_hex(0xEF4444), 0);
            break;
        case XiaozhiState::Idle:
        default:
            if (s_has_cached_status && !s_cached_status.xiaozhi_connected) {
                lv_label_set_text(s_lbl_xz_state, LV_SYMBOL_AUDIO " Xiaozhi • Offline");
                lv_obj_set_style_text_color(s_lbl_xz_state, lv_color_hex(0xFBBF24), 0);
            } else {
                lv_label_set_text(s_lbl_xz_state, LV_SYMBOL_AUDIO " Xiaozhi • Sẵn sàng");
                lv_obj_set_style_text_color(s_lbl_xz_state, lv_color_hex(0x93C5FD), 0);
            }
            lv_obj_set_style_border_color(s_card_xz, lv_color_hex(0x334155), 0);
            break;
    }
    if (subtitle != nullptr && subtitle[0] != '\0') {
        lv_label_set_text(s_lbl_xz_sub, subtitle);
    }
}
