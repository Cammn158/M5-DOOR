#include "screen_dashboard.h"

#include <cstdio>
#include <cstring>

#include "esp_timer.h"
#include "lab_door/nuc_hub_client.h"
#include "ui_lcd_bridge.h"
#include "vn_font_16.h"

namespace {

constexpr int64_t kIdleReturnMs = 15000;  // Auto-return to Eyes screen after 15s inactivity

lv_obj_t* s_root = nullptr;
lv_obj_t* s_lbl_clock = nullptr;
lv_obj_t* s_lbl_icons = nullptr;
lv_obj_t* s_badge_door = nullptr;
lv_obj_t* s_lbl_badge = nullptr;
lv_obj_t* s_lbl_hours = nullptr;
lv_obj_t* s_lbl_net = nullptr;
lv_obj_t* s_lbl_xz_state = nullptr;
lv_obj_t* s_lbl_xz_sub = nullptr;
lv_obj_t* s_btn_talk = nullptr;
lv_obj_t* s_lbl_talk = nullptr;
lv_obj_t* s_btn_ic = nullptr;
lv_obj_t* s_lbl_ic = nullptr;
lv_timer_t* s_idle_timer = nullptr;

DoorStatus s_cached_status = {};
bool s_has_cached_status = false;
int64_t s_last_activity_ms = 0;

int64_t now_ms() { return esp_timer_get_time() / 1000LL; }

void bump_activity() { s_last_activity_ms = now_ms(); }

void on_any_touch(lv_event_t* e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED || code == LV_EVENT_CLICKED) {
        bump_activity();
    }
}

void on_back_eyes(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ui_lcd_show_eyes();
}

void on_unlock_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    bump_activity();
    esp_err_t err = door_desk_unlock_async("panel_4b");
    if (err == ESP_ERR_TIMEOUT) {
        ui_lcd_show_door_alert(DoorUiEvent::UnlockDenied, "Panel 4B", "Đang xử lý lệnh mở cửa...", 1500);
    }
}

void on_lock_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    bump_activity();
    door_desk_lock_async("panel_4b");
}

void on_talk_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    bump_activity();
    xiaozhi_toggle_chat();
}

void on_intercom_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    bump_activity();
    nuc_hub_intercom_toggle();
    if (s_lbl_ic && s_btn_ic) {
        bool on = nuc_hub_intercom_is_active();
        lv_label_set_text(s_lbl_ic, on ? LV_SYMBOL_CALL " Tắt loa" : LV_SYMBOL_CALL " Cửa");
        lv_obj_set_style_bg_color(s_btn_ic, lv_color_hex(on ? 0xDC2626 : 0x0D9488), 0);
    }
}

void on_qr_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    bump_activity();
    WifiConfig wcfg = {};
    door_get_wifi_config(&wcfg);
    DoorStatus st = s_has_cached_status ? s_cached_status : door_get_status();

    const char* ssid = wcfg.ap_ssid[0] ? wcfg.ap_ssid : DEFAULT_AP_SETUP_SSID;
    const char* pass = wcfg.ap_pass[0] ? wcfg.ap_pass : DEFAULT_AP_SETUP_PASS;
    char url[64] = {};
    if (st.sta_connected && st.sta_ip[0] != '\0') {
        std::snprintf(url, sizeof(url), "http://%s/admin", st.sta_ip);
        if (wcfg.sta_ssid[0] != '\0') {
            ssid = wcfg.sta_ssid;
            pass = wcfg.sta_pass;
        }
    } else if (st.ap_ip[0] != '\0') {
        std::snprintf(url, sizeof(url), "http://%s/", st.ap_ip);
    } else {
        std::snprintf(url, sizeof(url), "http://192.168.4.1/");
    }
    ui_lcd_show_qr(ssid, pass, url);
}

void idle_check_cb(lv_timer_t* /*t*/) {
    if (!s_root || lv_scr_act() != s_root) return;
    if (s_last_activity_ms > 0 && (now_ms() - s_last_activity_ms) >= kIdleReturnMs) {
        ui_lcd_show_eyes();
    }
}

void apply_card(lv_obj_t* obj, uint32_t bg_hex) {
    lv_obj_set_style_bg_color(obj, lv_color_hex(bg_hex), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(obj, 1, 0);
    lv_obj_set_style_border_color(obj, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(obj, 14, 0);
    lv_obj_set_style_pad_all(obj, 12, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

lv_obj_t* make_action_btn(lv_obj_t* parent, int x, int y, int w, int h,
                          uint32_t bg_hex, uint32_t pressed_hex,
                          const char* text, lv_event_cb_t cb, lv_obj_t** out_lbl = nullptr) {
    lv_obj_t* btn = lv_btn_create(parent);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg_hex), 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(pressed_hex), LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, 16, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, nullptr);

    lv_obj_t* lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(lbl);
    if (out_lbl) *out_lbl = lbl;
    return btn;
}

}  // namespace

lv_obj_t* screen_dashboard_create(void) {
    s_root = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(0x0B1120), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_text_font(s_root, &vn_font_16, 0);
    lv_obj_set_style_text_color(s_root, lv_color_hex(0xF8FAFC), 0);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_root, on_any_touch, LV_EVENT_ALL, nullptr);

    // 1. Top status bar (480x50)
    lv_obj_t* bar = lv_obj_create(s_root);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_size(bar, 480, 50);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_pad_hor(bar, 12, 0);
    lv_obj_set_style_pad_ver(bar, 0, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_clock = lv_label_create(bar);
    lv_label_set_text(s_lbl_clock, "--:--:--");
    lv_obj_align(s_lbl_clock, LV_ALIGN_LEFT_MID, 0, 0);

    s_lbl_icons = lv_label_create(bar);
    lv_label_set_text(s_lbl_icons, "Wi-Fi • 100%");
    lv_obj_set_width(s_lbl_icons, 185);
    lv_label_set_long_mode(s_lbl_icons, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(s_lbl_icons, lv_color_hex(0x94A3B8), 0);
    lv_obj_align(s_lbl_icons, LV_ALIGN_LEFT_MID, 86, 0);

    s_btn_ic = lv_btn_create(bar);
    lv_obj_set_size(s_btn_ic, 82, 34);
    lv_obj_set_style_bg_color(s_btn_ic, lv_color_hex(0x0D9488), 0);
    lv_obj_set_style_radius(s_btn_ic, 10, 0);
    lv_obj_align(s_btn_ic, LV_ALIGN_RIGHT_MID, -88, 0);
    lv_obj_add_event_cb(s_btn_ic, on_intercom_click, LV_EVENT_CLICKED, nullptr);
    s_lbl_ic = lv_label_create(s_btn_ic);
    lv_label_set_text(s_lbl_ic, LV_SYMBOL_CALL " Cửa");
    lv_obj_center(s_lbl_ic);

    lv_obj_t* btn_eyes = lv_btn_create(bar);
    lv_obj_set_size(btn_eyes, 80, 34);
    lv_obj_set_style_bg_color(btn_eyes, lv_color_hex(0x0284C7), 0);
    lv_obj_set_style_radius(btn_eyes, 10, 0);
    lv_obj_align(btn_eyes, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(btn_eyes, on_back_eyes, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* l_eyes = lv_label_create(btn_eyes);
    lv_label_set_text(l_eyes, "Mắt AI");
    lv_obj_center(l_eyes);

    // 2. Door Status Card (456x112)
    lv_obj_t* card_door = lv_obj_create(s_root);
    lv_obj_set_pos(card_door, 12, 62);
    lv_obj_set_size(card_door, 456, 112);
    apply_card(card_door, 0x1E293B);

    s_badge_door = lv_obj_create(card_door);
    lv_obj_set_size(s_badge_door, 180, 34);
    lv_obj_set_style_bg_color(s_badge_door, lv_color_hex(0x16A34A), 0);
    lv_obj_set_style_radius(s_badge_door, 17, 0);
    lv_obj_set_style_border_width(s_badge_door, 0, 0);
    lv_obj_set_style_pad_all(s_badge_door, 0, 0);
    lv_obj_clear_flag(s_badge_door, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(s_badge_door, LV_ALIGN_TOP_LEFT, 0, 0);

    s_lbl_badge = lv_label_create(s_badge_door);
    lv_label_set_text(s_lbl_badge, "Đang mở cửa");
    lv_obj_center(s_lbl_badge);

    s_lbl_hours = lv_label_create(card_door);
    lv_label_set_text(s_lbl_hours, "Giờ mở lab: 08:00 - 21:30");
    lv_obj_set_style_text_color(s_lbl_hours, lv_color_hex(0xE2E8F0), 0);
    lv_obj_align(s_lbl_hours, LV_ALIGN_TOP_RIGHT, 0, 6);

    s_lbl_net = lv_label_create(card_door);
    lv_label_set_text(s_lbl_net, "NUC Hub: Đang kết nối • Atom: --");
    lv_obj_set_width(s_lbl_net, 430);
    lv_label_set_long_mode(s_lbl_net, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(s_lbl_net, lv_color_hex(0x94A3B8), 0);
    lv_obj_align(s_lbl_net, LV_ALIGN_BOTTOM_LEFT, 0, -2);

    // 3. Xiaozhi AI Card (456x92)
    lv_obj_t* card_xz = lv_obj_create(s_root);
    lv_obj_set_pos(card_xz, 12, 186);
    lv_obj_set_size(card_xz, 456, 92);
    apply_card(card_xz, 0x172554);
    lv_obj_add_flag(card_xz, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(card_xz, on_talk_click, LV_EVENT_CLICKED, nullptr);

    s_lbl_xz_state = lv_label_create(card_xz);
    lv_label_set_text(s_lbl_xz_state, LV_SYMBOL_AUDIO " Xiaozhi AI • Sẵn sàng (Wake Word)");
    lv_obj_set_style_text_color(s_lbl_xz_state, lv_color_hex(0x38BDF8), 0);
    lv_obj_align(s_lbl_xz_state, LV_ALIGN_TOP_LEFT, 0, 0);

    s_lbl_xz_sub = lv_label_create(card_xz);
    lv_label_set_text(s_lbl_xz_sub, "Gọi \"Hi ESP\" hoặc chạm để trò chuyện");
    lv_label_set_long_mode(s_lbl_xz_sub, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_lbl_xz_sub, 428);
    lv_obj_set_style_text_color(s_lbl_xz_sub, lv_color_hex(0xE2E8F0), 0);
    lv_obj_align(s_lbl_xz_sub, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    // 4. 2x2 Big Touch Action Grid (456x176)
    make_action_btn(s_root, 12, 290, 222, 84, 0x16A34A, 0x15803D,
                    LV_SYMBOL_OK "\nMỞ CỬA CHÍNH", on_unlock_click);
    make_action_btn(s_root, 246, 290, 222, 84, 0xDC2626, 0xB91C1C,
                    LV_SYMBOL_CLOSE "\nKHÓA CỬA NGAY", on_lock_click);
    s_btn_talk = make_action_btn(s_root, 12, 386, 222, 82, 0x0284C7, 0x0369A1,
                                 LV_SYMBOL_AUDIO "\nNÓI VỚI AI", on_talk_click, &s_lbl_talk);
    make_action_btn(s_root, 246, 386, 222, 82, 0x334155, 0x475569,
                    LV_SYMBOL_WIFI "\nQR WI-FI / ADMIN", on_qr_click);

    s_last_activity_ms = now_ms();
    s_idle_timer = lv_timer_create(idle_check_cb, 1000, nullptr);
    return s_root;
}

void screen_dashboard_touch_activity(void) {
    bump_activity();
}

void screen_dashboard_update_status(const DoorStatus* status, const BatteryStatus* batt) {
    if (status) {
        s_cached_status = *status;
        s_has_cached_status = true;
    }
    if (!s_root) return;

    if (status) {
        const char* t = std::strchr(status->rtc_iso, 'T');
        if (t && std::strlen(t + 1) >= 8) {
            char clk[16];
            std::snprintf(clk, sizeof(clk), "%.8s", t + 1);
            lv_label_set_text(s_lbl_clock, clk);
        }

        if (status->lockdown) {
            lv_obj_set_style_bg_color(s_badge_door, lv_color_hex(0xDC2626), 0);
            lv_label_set_text(s_lbl_badge, "Lockdown");
        } else if (status->latched_open) {
            lv_obj_set_style_bg_color(s_badge_door, lv_color_hex(0x0284C7), 0);
            lv_label_set_text(s_lbl_badge, "Đang giữ mở");
        } else if (status->allowed_now) {
            lv_obj_set_style_bg_color(s_badge_door, lv_color_hex(0x16A34A), 0);
            lv_label_set_text(s_lbl_badge, "Trong giờ mở");
        } else {
            lv_obj_set_style_bg_color(s_badge_door, lv_color_hex(0xD97706), 0);
            lv_label_set_text(s_lbl_badge, "Ngoài giờ");
        }

        char hbuf[64];
        if (status->today.enabled) {
            std::snprintf(hbuf, sizeof(hbuf), "Giờ mở: %02u:%02u - %02u:%02u",
                          static_cast<unsigned>(status->today.open_hhmm / 100),
                          static_cast<unsigned>(status->today.open_hhmm % 100),
                          static_cast<unsigned>(status->today.close_hhmm / 100),
                          static_cast<unsigned>(status->today.close_hhmm % 100));
        } else {
            std::snprintf(hbuf, sizeof(hbuf), "Hôm nay: Đóng cửa");
        }
        lv_label_set_text(s_lbl_hours, hbuf);

        char nbuf[96];
        if (status->hub_enabled) {
            std::snprintf(nbuf, sizeof(nbuf), "NUC: %s • Atom: %s (%u mặt) • IP: %s",
                          status->hub_online ? "Online" : "Offline",
                          status->cam_online ? "Online" : "Offline",
                          static_cast<unsigned>(status->enrolled_faces),
                          status->sta_connected ? status->sta_ip : status->ap_ip);
        } else {
            std::snprintf(nbuf, sizeof(nbuf), "Chưa bật NUC Hub • IP: %s",
                          status->sta_connected ? status->sta_ip : status->ap_ip);
        }
        lv_label_set_text(s_lbl_net, nbuf);

        char ibuf[64];
        std::snprintf(ibuf, sizeof(ibuf), "%s %s %u%%",
                      status->sta_connected ? LV_SYMBOL_WIFI " STA" : LV_SYMBOL_WIFI " AP",
                      status->xiaozhi_connected ? "• AI" : "• --",
                      batt ? static_cast<unsigned>(batt->percent) : 100U);
        lv_label_set_text(s_lbl_icons, ibuf);
    }
}

void screen_dashboard_set_xiaozhi_state(XiaozhiState state, const char* subtitle) {
    if (!s_lbl_xz_state || !s_lbl_xz_sub) return;
    switch (state) {
        case XiaozhiState::Listening:
            lv_label_set_text(s_lbl_xz_state, LV_SYMBOL_AUDIO " Xiaozhi • Đang nghe...");
            lv_obj_set_style_text_color(s_lbl_xz_state, lv_color_hex(0x22D3EE), 0);
            if (s_lbl_talk) lv_label_set_text(s_lbl_talk, LV_SYMBOL_STOP "\nDỪNG NGHE");
            break;
        case XiaozhiState::Thinking:
            lv_label_set_text(s_lbl_xz_state, LV_SYMBOL_REFRESH " Xiaozhi • Đang suy nghĩ...");
            lv_obj_set_style_text_color(s_lbl_xz_state, lv_color_hex(0xA78BFA), 0);
            break;
        case XiaozhiState::Speaking:
            lv_label_set_text(s_lbl_xz_state, LV_SYMBOL_VOLUME_MAX " Xiaozhi • Đang trả lời...");
            lv_obj_set_style_text_color(s_lbl_xz_state, lv_color_hex(0x4ADE80), 0);
            if (s_lbl_talk) lv_label_set_text(s_lbl_talk, LV_SYMBOL_CLOSE "\nNGẮT LỜI AI");
            break;
        case XiaozhiState::Error:
            lv_label_set_text(s_lbl_xz_state, LV_SYMBOL_WARNING " Xiaozhi • Lỗi kết nối");
            lv_obj_set_style_text_color(s_lbl_xz_state, lv_color_hex(0xF87171), 0);
            if (s_lbl_talk) lv_label_set_text(s_lbl_talk, LV_SYMBOL_AUDIO "\nNÓI VỚI AI");
            break;
        default:
            lv_label_set_text(s_lbl_xz_state, LV_SYMBOL_AUDIO " Xiaozhi • Sẵn sàng");
            lv_obj_set_style_text_color(s_lbl_xz_state, lv_color_hex(0x38BDF8), 0);
            if (s_lbl_talk) lv_label_set_text(s_lbl_talk, LV_SYMBOL_AUDIO "\nNÓI VỚI AI");
            break;
    }
    if (subtitle && subtitle[0] != '\0') {
        lv_label_set_text(s_lbl_xz_sub, subtitle);
    }
}
