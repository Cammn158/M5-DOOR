#include "screen_clock.h"

#include <cstdio>
#include <cstring>
#include <ctime>

#include "esp_timer.h"
#include "lab_door/nuc_hub_client.h"
#include "ui_lcd_bridge.h"
#include "ui_lcd_internal.h"
#include "vn_font_16.h"

namespace {

constexpr const char* kVnWeekdays[7] = {"CN", "T2", "T3", "T4", "T5", "T6", "T7"};

lv_obj_t* s_root = nullptr;
lv_obj_t* s_mini_eye_l = nullptr;
lv_obj_t* s_mini_eye_r = nullptr;
lv_obj_t* s_lbl_time = nullptr;
lv_obj_t* s_lbl_date = nullptr;
lv_obj_t* s_badge_door = nullptr;
lv_obj_t* s_lbl_door = nullptr;
lv_obj_t* s_badge_mode = nullptr;
lv_obj_t* s_lbl_mode = nullptr;
lv_obj_t* s_pill_wifi = nullptr;
lv_obj_t* s_lbl_wifi = nullptr;
lv_obj_t* s_pill_nuc = nullptr;
lv_obj_t* s_lbl_nuc = nullptr;
lv_obj_t* s_pill_ai = nullptr;
lv_obj_t* s_lbl_ai = nullptr;
lv_obj_t* s_pill_batt = nullptr;
lv_obj_t* s_lbl_batt = nullptr;
lv_timer_t* s_tick_timer = nullptr;

AmbientEdge s_edge;
XiaozhiState s_xz_state = XiaozhiState::Idle;
char s_last_hhmm[8] = {};
char s_last_date[32] = {};
uint32_t s_tick_cnt = 0;
bool s_blinking = false;

uint32_t pick_mini_eye_hex(XiaozhiState st) {
    if (ui_lcd_is_night_mode() && st == XiaozhiState::Idle) return 0x1E6091;
    switch (st) {
        case XiaozhiState::Listening: return 0x22D3EE;
        case XiaozhiState::Thinking:  return 0xA78BFA;
        case XiaozhiState::Speaking:  return 0x22C55E;
        case XiaozhiState::Error:     return 0xEF4444;
        default:                      return 0x38BDF8;
    }
}

void update_mini_eyes_visual(bool blink_closed) {
    if (!s_mini_eye_l || !s_mini_eye_r) return;
    lv_color_t col = lv_color_hex(pick_mini_eye_hex(s_xz_state));
    lv_coord_t h = blink_closed ? 4 : (ui_lcd_is_night_mode() && s_xz_state == XiaozhiState::Idle ? 22 : 32);
    lv_coord_t y = 44 + (32 - h) / 2;
    lv_obj_set_style_bg_color(s_mini_eye_l, col, 0);
    lv_obj_set_style_bg_color(s_mini_eye_r, col, 0);
    lv_obj_set_size(s_mini_eye_l, 28, h);
    lv_obj_set_size(s_mini_eye_r, 28, h);
    lv_obj_set_pos(s_mini_eye_l, 240 - 7 - 28, y);
    lv_obj_set_pos(s_mini_eye_r, 240 + 7, y);
}

void refresh_clock_from_rtc() {
    if (!s_lbl_time || !s_lbl_date) return;
    struct tm t = {};
    if (board_rtc_get(&t) == ESP_OK && (t.tm_year + 1900) >= 2020) {
        char hhmm[8];
        std::snprintf(hhmm, sizeof(hhmm), "%02d:%02d", t.tm_hour, t.tm_min);
        if (std::strcmp(hhmm, s_last_hhmm) != 0) {
            std::snprintf(s_last_hhmm, sizeof(s_last_hhmm), "%s", hhmm);
            lv_label_set_text(s_lbl_time, s_last_hhmm);
        }
        int wday = (t.tm_wday >= 0 && t.tm_wday <= 6) ? t.tm_wday : 0;
        char dbuf[32];
        std::snprintf(dbuf, sizeof(dbuf), "%s, %02d/%02d/%04d",
                      kVnWeekdays[wday], t.tm_mday, t.tm_mon + 1, t.tm_year + 1900);
        if (std::strcmp(dbuf, s_last_date) != 0) {
            std::snprintf(s_last_date, sizeof(s_last_date), "%s", dbuf);
            lv_label_set_text(s_lbl_date, s_last_date);
        }
    }
}

void update_mode_badge() {
    if (!s_badge_mode || !s_lbl_mode) return;
    uint32_t rem_sec = 0;
    bool focus = ui_lcd_get_focus_state(&rem_sec);
    bool night = ui_lcd_is_night_mode();
    if (focus) {
        uint32_t rem_min = (rem_sec + 59U) / 60U;
        if (rem_min < 1) rem_min = 1;
        char buf[64];
        std::snprintf(buf, sizeof(buf), LV_SYMBOL_MUTE " Chế độ Họp • còn %up", static_cast<unsigned>(rem_min));
        lv_label_set_text(s_lbl_mode, buf);
        lv_obj_set_style_bg_color(s_badge_mode, lv_color_hex(0x78350F), 0);
        lv_obj_set_style_text_color(s_lbl_mode, lv_color_hex(0xFDE68A), 0);
        lv_obj_clear_flag(s_badge_mode, LV_OBJ_FLAG_HIDDEN);
    } else if (night) {
        lv_label_set_text(s_lbl_mode, "Chế độ Đêm • Tự dịu ánh sáng");
        lv_obj_set_style_bg_color(s_badge_mode, lv_color_hex(0x1E293B), 0);
        lv_obj_set_style_text_color(s_lbl_mode, lv_color_hex(0x94A3B8), 0);
        lv_obj_clear_flag(s_badge_mode, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_badge_mode, LV_OBJ_FLAG_HIDDEN);
    }
}

void on_root_event(lv_event_t* e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        ui_lcd_note_user_touch();
    } else if (code == LV_EVENT_GESTURE) {
        ui_lcd_note_user_touch();
        lv_indev_t* indev = lv_indev_get_act();
        lv_dir_t dir = indev ? lv_indev_get_gesture_dir(indev) : static_cast<lv_dir_t>(LV_DIR_NONE);
        if (indev) lv_indev_wait_release(indev);
        if (dir == LV_DIR_LEFT) {
            ui_lcd_nav_next();
        } else if (dir == LV_DIR_RIGHT) {
            ui_lcd_nav_prev();
        } else if (dir == LV_DIR_TOP) {
            ui_lcd_open_drawer();
        }
    }
}

void on_wifi_pill_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ui_lcd_note_user_touch();
    ui_lcd_trigger_context_qr();
}

void on_nuc_pill_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ui_lcd_note_user_touch();
    nuc_hub_request_sync_now();
}

void on_ai_pill_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ui_lcd_note_user_touch();
    xiaozhi_toggle_chat();
}

void on_batt_pill_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ui_lcd_note_user_touch();
    ui_lcd_open_drawer();
}

void clock_tick_cb(lv_timer_t* /*t*/) {
    if (!s_root || lv_scr_act() != s_root) return;
    ++s_tick_cnt;

    // Gentle mini-eye blink every ~5s
    if ((s_tick_cnt % 25U) == 0U && !s_blinking) {
        s_blinking = true;
        update_mini_eyes_visual(true);
    } else if (s_blinking) {
        s_blinking = false;
        update_mini_eyes_visual(false);
    }

    // Update ambient edge frame (O(1) 4-strip update)
    bool show_edge = false;
    uint32_t edge_col = 0x38BDF8;
    lv_opa_t edge_opa = LV_OPA_COVER;
    ui_lcd_compute_ambient_edge(s_xz_state, 0x22D3EE, 0xA78BFA, &show_edge, &edge_col, &edge_opa);
    s_edge.apply(show_edge, edge_col, edge_opa);

    if ((s_tick_cnt % 5U) == 0U) {
        refresh_clock_from_rtc();
        update_mode_badge();
    }
}

lv_obj_t* make_status_pill(lv_obj_t* parent, int x, int w, const char* txt,
                           lv_event_cb_t cb, lv_obj_t** out_lbl) {
    lv_obj_t* pill = lv_btn_create(parent);
    lv_obj_set_pos(pill, x, 412);
    lv_obj_set_size(pill, w, 40);
    lv_obj_set_style_bg_color(pill, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_width(pill, 1, 0);
    lv_obj_set_style_border_color(pill, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(pill, 12, 0);
    lv_obj_set_style_pad_all(pill, 0, 0);
    lv_obj_set_style_shadow_width(pill, 0, 0);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_SCROLLABLE);
    if (cb) lv_obj_add_event_cb(pill, cb, LV_EVENT_CLICKED, nullptr);

    lv_obj_t* lbl = lv_label_create(pill);
    lv_label_set_text(lbl, txt);
    lv_obj_set_width(lbl, w - 8);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xCBD5E1), 0);
    lv_obj_center(lbl);
    if (out_lbl) *out_lbl = lbl;
    return pill;
}

}  // namespace

lv_obj_t* screen_clock_create(void) {
    s_root = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(0x020617), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_text_font(s_root, &vn_font_16, 0);
    lv_obj_set_style_text_color(s_root, lv_color_hex(0xF8FAFC), 0);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_root, on_root_event, LV_EVENT_ALL, nullptr);

    // Ambient 3px edge strips
    s_edge.create(s_root);

    // Mini Eyes (28x32 px each, gap 14px) reflecting AI status
    auto make_mini_eye = [](int x) {
        lv_obj_t* eye = lv_obj_create(s_root);
        lv_obj_set_pos(eye, x, 44);
        lv_obj_set_size(eye, 28, 32);
        lv_obj_set_style_bg_color(eye, lv_color_hex(0x38BDF8), 0);
        lv_obj_set_style_bg_opa(eye, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(eye, 11, 0);
        lv_obj_set_style_border_width(eye, 0, 0);
        lv_obj_set_style_shadow_width(eye, 0, 0);
        lv_obj_clear_flag(eye, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        return eye;
    };
    s_mini_eye_l = make_mini_eye(240 - 7 - 28);
    s_mini_eye_r = make_mini_eye(240 + 7);

    // Large HH:MM Clock
    s_lbl_time = lv_label_create(s_root);
    lv_label_set_text(s_lbl_time, "--:--");
#if defined(LV_FONT_MONTSERRAT_48) && LV_FONT_MONTSERRAT_48
    lv_obj_set_style_text_font(s_lbl_time, &lv_font_montserrat_48, 0);
#elif defined(LV_FONT_MONTSERRAT_28) && LV_FONT_MONTSERRAT_28
    lv_obj_set_style_text_font(s_lbl_time, &lv_font_montserrat_28, 0);
#endif
    lv_obj_set_style_text_letter_space(s_lbl_time, 4, 0);
    lv_obj_set_style_text_color(s_lbl_time, lv_color_hex(0xF8FAFC), 0);
    lv_obj_align(s_lbl_time, LV_ALIGN_TOP_MID, 0, 126);

    // Vietnamese Date / Weekday
    s_lbl_date = lv_label_create(s_root);
    lv_label_set_text(s_lbl_date, "Đang đồng bộ giờ RTC...");
    lv_obj_set_style_text_color(s_lbl_date, lv_color_hex(0x94A3B8), 0);
    lv_obj_align(s_lbl_date, LV_ALIGN_TOP_MID, 0, 198);

    // Door Status Pill
    s_badge_door = lv_obj_create(s_root);
    lv_obj_set_size(s_badge_door, 340, 40);
    lv_obj_align(s_badge_door, LV_ALIGN_TOP_MID, 0, 248);
    lv_obj_set_style_bg_color(s_badge_door, lv_color_hex(0x166534), 0);
    lv_obj_set_style_bg_opa(s_badge_door, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_badge_door, 20, 0);
    lv_obj_set_style_border_width(s_badge_door, 1, 0);
    lv_obj_set_style_border_color(s_badge_door, lv_color_hex(0x22C55E), 0);
    lv_obj_set_style_pad_all(s_badge_door, 0, 0);
    lv_obj_set_style_shadow_width(s_badge_door, 0, 0);
    lv_obj_clear_flag(s_badge_door, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    s_lbl_door = lv_label_create(s_badge_door);
    lv_label_set_text(s_lbl_door, "Lab đang mở");
    lv_obj_set_width(s_lbl_door, 324);
    lv_label_set_long_mode(s_lbl_door, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(s_lbl_door, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_lbl_door, lv_color_hex(0xDCFCE7), 0);
    lv_obj_center(s_lbl_door);

    // Focus / Night Mode Badge (hidden when normal daytime)
    s_badge_mode = lv_obj_create(s_root);
    lv_obj_set_size(s_badge_mode, 280, 30);
    lv_obj_align(s_badge_mode, LV_ALIGN_TOP_MID, 0, 304);
    lv_obj_set_style_bg_color(s_badge_mode, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_bg_opa(s_badge_mode, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_badge_mode, 15, 0);
    lv_obj_set_style_border_width(s_badge_mode, 0, 0);
    lv_obj_set_style_pad_all(s_badge_mode, 0, 0);
    lv_obj_set_style_shadow_width(s_badge_mode, 0, 0);
    lv_obj_clear_flag(s_badge_mode, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_badge_mode, LV_OBJ_FLAG_HIDDEN);

    s_lbl_mode = lv_label_create(s_badge_mode);
    lv_label_set_text(s_lbl_mode, "");
    lv_obj_center(s_lbl_mode);

    // Subtle gesture hint
    lv_obj_t* hint = lv_label_create(s_root);
    lv_label_set_text(hint, "Vuốt ngang: Mắt AI • Cửa Lab  |  Vuốt lên: Nhanh");
    lv_obj_set_style_text_color(hint, lv_color_hex(0x475569), 0);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 376);

    // Bottom 4 Compact Status Pills (x=12..468: 4 x 108 + 3 x 8 = 456)
    s_pill_wifi = make_status_pill(s_root, 12, 108, "Wi-Fi", on_wifi_pill_click, &s_lbl_wifi);
    s_pill_nuc  = make_status_pill(s_root, 128, 108, "NUC", on_nuc_pill_click, &s_lbl_nuc);
    s_pill_ai   = make_status_pill(s_root, 244, 108, "AI", on_ai_pill_click, &s_lbl_ai);
    s_pill_batt = make_status_pill(s_root, 360, 108, "Pin --%", on_batt_pill_click, &s_lbl_batt);

    refresh_clock_from_rtc();
    s_tick_timer = lv_timer_create(clock_tick_cb, 200, nullptr);
    return s_root;
}

void screen_clock_update_status(const DoorStatus* status, const BatteryStatus* batt) {
    if (!s_root) return;
    refresh_clock_from_rtc();
    update_mode_badge();

    if (status) {
        char dbuf[64];
        if (status->lockdown) {
            std::snprintf(dbuf, sizeof(dbuf), LV_SYMBOL_CLOSE " Lockdown • Đang khóa");
            lv_obj_set_style_bg_color(s_badge_door, lv_color_hex(0x7F1D1D), 0);
            lv_obj_set_style_border_color(s_badge_door, lv_color_hex(0xEF4444), 0);
            lv_obj_set_style_text_color(s_lbl_door, lv_color_hex(0xFEE2E2), 0);
        } else if (status->latched_open) {
            std::snprintf(dbuf, sizeof(dbuf), LV_SYMBOL_OK " Cửa đang giữ mở");
            lv_obj_set_style_bg_color(s_badge_door, lv_color_hex(0x14532D), 0);
            lv_obj_set_style_border_color(s_badge_door, lv_color_hex(0x22C55E), 0);
            lv_obj_set_style_text_color(s_lbl_door, lv_color_hex(0xDCFCE7), 0);
        } else if (status->allowed_now && status->today.enabled) {
            std::snprintf(dbuf, sizeof(dbuf), "Lab đang mở • đến %02u:%02u",
                          static_cast<unsigned>(status->today.close_hhmm / 100),
                          static_cast<unsigned>(status->today.close_hhmm % 100));
            lv_obj_set_style_bg_color(s_badge_door, lv_color_hex(0x14532D), 0);
            lv_obj_set_style_border_color(s_badge_door, lv_color_hex(0x22C55E), 0);
            lv_obj_set_style_text_color(s_lbl_door, lv_color_hex(0xDCFCE7), 0);
        } else {
            std::snprintf(dbuf, sizeof(dbuf), "Đang đóng cửa");
            lv_obj_set_style_bg_color(s_badge_door, lv_color_hex(0x1E293B), 0);
            lv_obj_set_style_border_color(s_badge_door, lv_color_hex(0x475569), 0);
            lv_obj_set_style_text_color(s_lbl_door, lv_color_hex(0xCBD5E1), 0);
        }
        lv_label_set_text(s_lbl_door, dbuf);

        // Wi-Fi pill
        lv_label_set_text(s_lbl_wifi, status->sta_connected ? LV_SYMBOL_WIFI " STA" : LV_SYMBOL_WIFI " AP");
        lv_obj_set_style_border_color(s_pill_wifi,
                                      lv_color_hex(status->sta_connected ? 0x22C55E : 0xF59E0B), 0);
        lv_obj_set_style_text_color(s_lbl_wifi,
                                    lv_color_hex(status->sta_connected ? 0x86EFAC : 0xFDE68A), 0);

        // NUC pill
        const bool nuc_ok = status->hub_online;
        lv_label_set_text(s_lbl_nuc, nuc_ok ? "NUC OK" : "NUC --");
        lv_obj_set_style_border_color(s_pill_nuc, lv_color_hex(nuc_ok ? 0x22C55E : 0x64748B), 0);
        lv_obj_set_style_text_color(s_lbl_nuc, lv_color_hex(nuc_ok ? 0x86EFAC : 0x94A3B8), 0);

        // AI pill
        XiaozhiDeviceInfo info = {};
        xiaozhi_get_device_info(&info);
        const bool act_pending = !info.connected && info.activation_code[0] != '\0';
        if (status->xiaozhi_connected) {
            lv_label_set_text(s_lbl_ai, LV_SYMBOL_AUDIO " AI");
            lv_obj_set_style_border_color(s_pill_ai, lv_color_hex(0x38BDF8), 0);
            lv_obj_set_style_text_color(s_lbl_ai, lv_color_hex(0x7DD3FC), 0);
        } else if (act_pending) {
            lv_label_set_text(s_lbl_ai, "AI Mã");
            lv_obj_set_style_border_color(s_pill_ai, lv_color_hex(0xF59E0B), 0);
            lv_obj_set_style_text_color(s_lbl_ai, lv_color_hex(0xFDE68A), 0);
        } else {
            lv_label_set_text(s_lbl_ai, "AI --");
            lv_obj_set_style_border_color(s_pill_ai, lv_color_hex(0x475569), 0);
            lv_obj_set_style_text_color(s_lbl_ai, lv_color_hex(0x94A3B8), 0);
        }
    }

    if (batt && s_lbl_batt && s_pill_batt) {
        char bbuf[24];
        std::snprintf(bbuf, sizeof(bbuf), "%s %u%%",
                      batt->charging ? LV_SYMBOL_CHARGE : LV_SYMBOL_BATTERY_FULL,
                      static_cast<unsigned>(batt->percent));
        lv_label_set_text(s_lbl_batt, bbuf);
        uint32_t col = (batt->percent <= 20) ? 0xEF4444 : (batt->percent <= 45 ? 0xF59E0B : 0x22C55E);
        lv_obj_set_style_border_color(s_pill_batt, lv_color_hex(col), 0);
    }
}

void screen_clock_set_xiaozhi_state(XiaozhiState state) {
    s_xz_state = state;
    update_mini_eyes_visual(false);
}

void screen_clock_refresh_indicators(void) {
    if (!s_root) return;
    update_mini_eyes_visual(false);
    update_mode_badge();
}
