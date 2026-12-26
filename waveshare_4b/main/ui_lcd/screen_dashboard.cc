#include "screen_dashboard.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "esp_timer.h"
#include "lab_door/nuc_hub_client.h"
#include "ui_lcd_bridge.h"
#include "ui_lcd_internal.h"
#include "vn_font_16.h"

namespace {

constexpr int64_t kLockdownHoldMs = 800;
constexpr int64_t kUnlockCountdownMs = 3000;

lv_obj_t* s_root = nullptr;
AmbientEdge s_edge;

// 4 Top clickable status pills
lv_obj_t* s_pill_wifi = nullptr;
lv_obj_t* s_lbl_wifi = nullptr;
lv_obj_t* s_pill_nuc = nullptr;
lv_obj_t* s_lbl_nuc = nullptr;
lv_obj_t* s_pill_ai = nullptr;
lv_obj_t* s_lbl_ai = nullptr;
lv_obj_t* s_pill_batt = nullptr;
lv_obj_t* s_lbl_batt = nullptr;

// Conditional latch banner
lv_obj_t* s_banner_latch = nullptr;

// Door status card
lv_obj_t* s_card_door = nullptr;
lv_obj_t* s_badge_door = nullptr;
lv_obj_t* s_lbl_badge = nullptr;
lv_obj_t* s_lbl_hours = nullptr;
lv_obj_t* s_lbl_ip = nullptr;

// Recent 3 events card
lv_obj_t* s_card_logs = nullptr;
lv_obj_t* s_lbl_log_rows[3] = {};

// Action buttons
lv_obj_t* s_btn_unlock = nullptr;
lv_obj_t* s_lbl_unlock = nullptr;
lv_obj_t* s_bar_unlock = nullptr;
lv_obj_t* s_btn_talk = nullptr;
lv_obj_t* s_lbl_talk = nullptr;
lv_obj_t* s_btn_ic = nullptr;
lv_obj_t* s_lbl_ic = nullptr;

lv_timer_t* s_ui_timer = nullptr;
lv_timer_t* s_hold_timer = nullptr;

DoorStatus s_cached_status = {};
bool s_has_cached_status = false;
bool s_last_latched_layout = false;
int64_t s_last_activity_ms = 0;
int64_t s_idle_return_ms = 15000;
XiaozhiState s_xz_state = XiaozhiState::Idle;

bool s_unlock_holding = false;
bool s_unlock_fired = false;
int64_t s_unlock_press_ms = 0;
int64_t s_unlock_countdown_until_ms = 0;

int64_t now_ms() { return esp_timer_get_time() / 1000LL; }

void bump_activity() { s_last_activity_ms = now_ms(); }

bool requires_hold_to_unlock() {
    if (!s_has_cached_status) return false;
    return s_cached_status.lockdown || !s_cached_status.allowed_now;
}

void sync_intercom_button() {
    if (!s_lbl_ic || !s_btn_ic) return;
    bool on = nuc_hub_intercom_is_active();
    lv_label_set_text(s_lbl_ic, on ? LV_SYMBOL_CALL "\nTẮT ĐÀM THOẠI" : LV_SYMBOL_CALL "\nĐÀM THOẠI");
    lv_obj_set_style_bg_color(s_btn_ic, lv_color_hex(on ? 0xDC2626 : 0x0D9488), 0);
}

void sync_unlock_button_visual() {
    if (!s_btn_unlock || !s_lbl_unlock || !s_bar_unlock) return;
    const int64_t t = now_ms();
    if (t < s_unlock_countdown_until_ms) {
        int rem_s = static_cast<int>((s_unlock_countdown_until_ms - t + 999LL) / 1000LL);
        if (rem_s < 1) rem_s = 1;
        char buf[40];
        std::snprintf(buf, sizeof(buf), LV_SYMBOL_OK "\nĐang mở • %ds...", rem_s);
        lv_label_set_text(s_lbl_unlock, buf);
        lv_obj_set_style_bg_color(s_btn_unlock, lv_color_hex(0x15803D), 0);
        lv_obj_add_flag(s_bar_unlock, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    if (requires_hold_to_unlock()) {
        const bool is_lockdown = s_has_cached_status && s_cached_status.lockdown;
        lv_label_set_text(s_lbl_unlock, is_lockdown ? LV_SYMBOL_WARNING "\nGIỮ 0.8s (KHÓA)"
                                                    : LV_SYMBOL_WARNING "\nGIỮ 0.8s ĐỂ MỞ");
        lv_obj_set_style_bg_color(s_btn_unlock, lv_color_hex(is_lockdown ? 0x9A3412 : 0xB45309), 0);
        lv_obj_clear_flag(s_bar_unlock, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_label_set_text(s_lbl_unlock, LV_SYMBOL_OK "\nMỞ CỬA CHÍNH");
        lv_obj_set_style_bg_color(s_btn_unlock, lv_color_hex(0x16A34A), 0);
        lv_obj_add_flag(s_bar_unlock, LV_OBJ_FLAG_HIDDEN);
    }
}

void trigger_unlock_now() {
    esp_err_t err = door_desk_unlock_async("panel_4b");
    if (err == ESP_ERR_TIMEOUT) {
        ui_lcd_show_door_alert(DoorUiEvent::UnlockDenied, "Panel 4B", "Đang xử lý lệnh mở cửa...", 1500);
        return;
    }
    s_unlock_countdown_until_ms = now_ms() + kUnlockCountdownMs;
    sync_unlock_button_visual();
}

void stop_hold_timer() {
    s_unlock_holding = false;
    s_unlock_fired = false;
    if (s_hold_timer) {
        lv_timer_del(s_hold_timer);
        s_hold_timer = nullptr;
    }
    if (s_bar_unlock) {
        lv_bar_set_value(s_bar_unlock, 0, LV_ANIM_OFF);
    }
}

void unlock_hold_tick_cb(lv_timer_t* /*t*/) {
    if (!s_unlock_holding || s_unlock_fired || !s_bar_unlock) {
        stop_hold_timer();
        return;
    }
    bump_activity();
    int64_t elapsed = now_ms() - s_unlock_press_ms;
    int pct = static_cast<int>(std::clamp<int64_t>((elapsed * 100LL) / kLockdownHoldMs, 0LL, 100LL));
    lv_bar_set_value(s_bar_unlock, pct, LV_ANIM_OFF);
    if (elapsed >= kLockdownHoldMs) {
        s_unlock_fired = true;
        stop_hold_timer();
        trigger_unlock_now();
    }
}

void apply_latch_layout(bool latched) {
    if (!s_banner_latch || !s_card_door || !s_card_logs) return;
    s_last_latched_layout = latched;
    if (latched) {
        lv_obj_clear_flag(s_banner_latch, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(s_card_door, 12, 92);
        lv_obj_set_size(s_card_door, 456, 72);
        lv_obj_set_pos(s_lbl_ip, 0, 36);
        lv_obj_set_pos(s_card_logs, 12, 170);
        lv_obj_set_size(s_card_logs, 456, 112);
        for (int i = 0; i < 3; ++i) {
            if (s_lbl_log_rows[i]) {
                lv_obj_set_pos(s_lbl_log_rows[i], 0, 24 + i * 23);
                lv_obj_set_size(s_lbl_log_rows[i], 434, 21);
            }
        }
    } else {
        lv_obj_add_flag(s_banner_latch, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(s_card_door, 12, 54);
        lv_obj_set_size(s_card_door, 456, 76);
        lv_obj_set_pos(s_lbl_ip, 0, 38);
        lv_obj_set_pos(s_card_logs, 12, 138);
        lv_obj_set_size(s_card_logs, 456, 144);
        for (int i = 0; i < 3; ++i) {
            if (s_lbl_log_rows[i]) {
                lv_obj_set_pos(s_lbl_log_rows[i], 0, 30 + i * 32);
                lv_obj_set_size(s_lbl_log_rows[i], 434, 24);
            }
        }
    }
}

const char* format_method_vi(const char* method) {
    if (!method || !method[0]) return "Hệ thống";
    if (std::strcmp(method, "DESK_NUC") == 0 || std::strcmp(method, "DESK") == 0) return "Bàn trực";
    if (std::strcmp(method, "FACE") == 0) return "Khuôn mặt";
    if (std::strcmp(method, "PIN") == 0) return "Mã PIN";
    if (std::strcmp(method, "BELL") == 0) return "Chuông cửa";
    if (std::strcmp(method, "ADMIN") == 0) return "Admin";
    if (std::strcmp(method, "ADMIN_LOGIN") == 0) return "Quản trị";
    if (std::strcmp(method, "SECURITY") == 0) return "Bảo mật";
    if (std::strcmp(method, "LOCK") == 0) return "Khóa cửa";
    return method;
}

const char* format_result_vi(const char* res, uint32_t* out_color) {
    if (!res || !res[0]) {
        if (out_color) *out_color = 0xCBD5E1;
        return "--";
    }
    if (std::strstr(res, "LOGIN") != nullptr) {
        if (std::strstr(res, "FAIL") != nullptr || std::strstr(res, "DENY") != nullptr) {
            if (out_color) *out_color = 0xFCA5A5;
            return "Sai mật khẩu";
        }
        if (out_color) *out_color = 0x7DD3FC;
        return "Đăng nhập";
    }
    if (std::strstr(res, "SET_") != nullptr) {
        if (out_color) *out_color = 0xC4B5FD;
        return "Cập nhật";
    }
    if (std::strstr(res, "OK") != nullptr || std::strstr(res, "LATCH") != nullptr ||
        std::strstr(res, "OVERRIDE") != nullptr || std::strstr(res, "UNLOCK") != nullptr) {
        if (std::strstr(res, "FAIL") != nullptr || std::strstr(res, "DENY") != nullptr) {
            if (out_color) *out_color = 0xFCA5A5;
            return "Thất bại";
        }
        if (out_color) *out_color = 0x86EFAC;
        return "Đã mở";
    }
    if (std::strstr(res, "BELL") != nullptr) {
        if (out_color) *out_color = 0xFDE68A;
        return "Bấm chuông";
    }
    if (std::strstr(res, "LOCK") != nullptr) {
        if (out_color) *out_color = 0x93C5FD;
        return "Đã khóa";
    }
    if (std::strstr(res, "DENI") != nullptr || std::strstr(res, "FAIL") != nullptr) {
        if (out_color) *out_color = 0xFCA5A5;
        return "Từ chối";
    }
    if (out_color) *out_color = 0xCBD5E1;
    return res;
}

void refresh_recent_logs() {
    AccessLogEntry entries[3] = {};
    size_t count = door_logs_get_recent(entries, 3);
    for (int i = 0; i < 3; ++i) {
        if (!s_lbl_log_rows[i]) continue;
        if (static_cast<size_t>(i) < count) {
            const AccessLogEntry& e = entries[i];
            // Extract HH:MM from "YYYY-MM-DD HH:MM:SS" or ISO
            const char* hm = "--:--";
            char hm_buf[8] = "--:--";
            if (std::strlen(e.ts) >= 16) {
                std::snprintf(hm_buf, sizeof(hm_buf), "%.5s", e.ts + 11);
                hm = hm_buf;
            }
            uint32_t col = 0xCBD5E1;
            const char* res_vi = format_result_vi(e.result, &col);
            const char* meth_vi = format_method_vi(e.method);
            char line[128];
            if (e.actor[0] != '\0') {
                std::snprintf(line, sizeof(line), "%s • %s (%s) • %s", hm, meth_vi, e.actor, res_vi);
            } else {
                std::snprintf(line, sizeof(line), "%s • %s • %s", hm, meth_vi, res_vi);
            }
            lv_label_set_text(s_lbl_log_rows[i], line);
            lv_obj_set_style_text_color(s_lbl_log_rows[i], lv_color_hex(col), 0);
        } else if (i == 0 && count == 0) {
            lv_label_set_text(s_lbl_log_rows[i], "Chưa có sự kiện ra/vào nào");
            lv_obj_set_style_text_color(s_lbl_log_rows[i], lv_color_hex(0x64748B), 0);
        } else {
            lv_label_set_text(s_lbl_log_rows[i], "");
        }
    }
}

void on_root_event(lv_event_t* e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        bump_activity();
        ui_lcd_note_user_touch();
    } else if (code == LV_EVENT_GESTURE) {
        bump_activity();
        ui_lcd_note_user_touch();
        if (s_unlock_holding) stop_hold_timer();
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
    bump_activity();
    ui_lcd_note_user_touch();
    ui_lcd_trigger_context_qr();
}

void on_nuc_pill_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    bump_activity();
    ui_lcd_note_user_touch();
    nuc_hub_request_sync_now();
    if (s_lbl_nuc) lv_label_set_text(s_lbl_nuc, LV_SYMBOL_REFRESH " Sync");
}

void on_ai_pill_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    bump_activity();
    ui_lcd_note_user_touch();
    xiaozhi_toggle_chat();
}

void on_batt_pill_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    bump_activity();
    ui_lcd_note_user_touch();
    ui_lcd_open_drawer();
}

void on_latch_banner_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    bump_activity();
    ui_lcd_note_user_touch();
    door_desk_lock_async("panel_4b");
}

void on_back_eyes(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    ui_lcd_note_user_touch();
    ui_lcd_show_eyes();
}

void on_unlock_event(lv_event_t* e) {
    lv_event_code_t code = lv_event_get_code(e);
    bump_activity();
    if (code == LV_EVENT_PRESSED) {
        ui_lcd_note_user_touch();
        if (requires_hold_to_unlock()) {
            s_unlock_holding = true;
            s_unlock_fired = false;
            s_unlock_press_ms = now_ms();
            if (!s_hold_timer) {
                s_hold_timer = lv_timer_create(unlock_hold_tick_cb, 30, nullptr);
            }
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (s_unlock_holding) {
            stop_hold_timer();
        }
    } else if (code == LV_EVENT_CLICKED) {
        if (!requires_hold_to_unlock()) {
            trigger_unlock_now();
        }
    }
}

void on_lock_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    bump_activity();
    ui_lcd_note_user_touch();
    s_unlock_countdown_until_ms = 0;
    door_desk_lock_async("panel_4b");
    sync_unlock_button_visual();
}

void on_talk_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    bump_activity();
    ui_lcd_note_user_touch();
    xiaozhi_toggle_chat();
}

void on_intercom_click(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    bump_activity();
    ui_lcd_note_user_touch();
    nuc_hub_intercom_toggle();
    sync_intercom_button();
}

void dash_tick_cb(lv_timer_t* /*t*/) {
    if (!s_root || lv_scr_act() != s_root) return;

    // Update unlock countdown if active
    if (s_unlock_countdown_until_ms > 0) {
        sync_unlock_button_visual();
        if (now_ms() >= s_unlock_countdown_until_ms) {
            s_unlock_countdown_until_ms = 0;
            sync_unlock_button_visual();
        }
    }

    // Update ambient 3px edge strips
    bool show_edge = false;
    uint32_t edge_col = 0x38BDF8;
    lv_opa_t edge_opa = LV_OPA_COVER;
    ui_lcd_compute_ambient_edge(s_xz_state, 0x22D3EE, 0xA78BFA, &show_edge, &edge_col, &edge_opa);
    s_edge.apply(show_edge, edge_col, edge_opa);

    // Freeze idle auto-return while interacting, drawer/QR open, or intercom active
    if (ui_lcd_is_idle_frozen() || s_unlock_holding) {
        bump_activity();
        return;
    }
    if (s_idle_return_ms > 0 && s_last_activity_ms > 0 &&
        (now_ms() - s_last_activity_ms) >= s_idle_return_ms) {
        ui_lcd_show_eyes();
    }
}

void apply_card(lv_obj_t* obj, uint32_t bg_hex) {
    lv_obj_set_style_bg_color(obj, lv_color_hex(bg_hex), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(obj, 1, 0);
    lv_obj_set_style_border_color(obj, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(obj, 14, 0);
    lv_obj_set_style_pad_all(obj, 10, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

lv_obj_t* make_top_pill(lv_obj_t* parent, int x, int w, const char* txt,
                        lv_event_cb_t cb, lv_obj_t** out_lbl) {
    lv_obj_t* pill = lv_btn_create(parent);
    lv_obj_set_pos(pill, x, 7);
    lv_obj_set_size(pill, w, 34);
    lv_obj_set_style_bg_color(pill, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_border_width(pill, 1, 0);
    lv_obj_set_style_border_color(pill, lv_color_hex(0x475569), 0);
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
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xE2E8F0), 0);
    lv_obj_center(lbl);
    if (out_lbl) *out_lbl = lbl;
    return pill;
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
    lv_obj_set_style_pad_all(btn, 6, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    if (cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, nullptr);

    lv_obj_t* lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_width(lbl, w - 12);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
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
    lv_obj_add_event_cb(s_root, on_root_event, LV_EVENT_ALL, nullptr);

    // 1. Top Bar with 4 Interactive Status Pills (480x48, inner 464px: 108+8+108+8+124+8+100=464)
    lv_obj_t* bar = lv_obj_create(s_root);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_size(bar, 480, 48);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_set_style_shadow_width(bar, 0, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    s_pill_wifi = make_top_pill(bar, 8,   108, LV_SYMBOL_WIFI " Wi-Fi", on_wifi_pill_click, &s_lbl_wifi);
    s_pill_nuc  = make_top_pill(bar, 124, 108, "NUC --", on_nuc_pill_click, &s_lbl_nuc);
    s_pill_ai   = make_top_pill(bar, 240, 124, LV_SYMBOL_AUDIO " AI", on_ai_pill_click, &s_lbl_ai);
    s_pill_batt = make_top_pill(bar, 372, 100, "100%", on_batt_pill_click, &s_lbl_batt);

    // 2. Conditional Latch Banner (y=52, h=34)
    s_banner_latch = lv_btn_create(s_root);
    lv_obj_set_pos(s_banner_latch, 12, 52);
    lv_obj_set_size(s_banner_latch, 456, 34);
    lv_obj_set_style_bg_color(s_banner_latch, lv_color_hex(0x15803D), 0);
    lv_obj_set_style_border_width(s_banner_latch, 1, 0);
    lv_obj_set_style_border_color(s_banner_latch, lv_color_hex(0x4ADE80), 0);
    lv_obj_set_style_radius(s_banner_latch, 10, 0);
    lv_obj_set_style_pad_all(s_banner_latch, 0, 0);
    lv_obj_set_style_shadow_width(s_banner_latch, 0, 0);
    lv_obj_clear_flag(s_banner_latch, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_banner_latch, on_latch_banner_click, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* lbl_latch = lv_label_create(s_banner_latch);
    lv_label_set_text(lbl_latch, LV_SYMBOL_OK " Cửa đang giữ mở • Chạm để khóa ngay");
    lv_obj_set_style_text_color(lbl_latch, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(lbl_latch);
    lv_obj_add_flag(s_banner_latch, LV_OBJ_FLAG_HIDDEN);

    // 3. Door Status Summary Card
    s_card_door = lv_obj_create(s_root);
    lv_obj_set_pos(s_card_door, 12, 54);
    lv_obj_set_size(s_card_door, 456, 76);
    apply_card(s_card_door, 0x1E293B);

    s_badge_door = lv_obj_create(s_card_door);
    lv_obj_set_size(s_badge_door, 142, 28);
    lv_obj_set_style_bg_color(s_badge_door, lv_color_hex(0x16A34A), 0);
    lv_obj_set_style_bg_opa(s_badge_door, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_badge_door, 14, 0);
    lv_obj_set_style_border_width(s_badge_door, 0, 0);
    lv_obj_set_style_pad_all(s_badge_door, 0, 0);
    lv_obj_set_style_shadow_width(s_badge_door, 0, 0);
    lv_obj_clear_flag(s_badge_door, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(s_badge_door, LV_ALIGN_TOP_LEFT, 0, 0);

    s_lbl_badge = lv_label_create(s_badge_door);
    lv_label_set_text(s_lbl_badge, "Trong giờ mở");
    lv_obj_set_width(s_lbl_badge, 134);
    lv_label_set_long_mode(s_lbl_badge, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(s_lbl_badge, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(s_lbl_badge);

    s_lbl_hours = lv_label_create(s_card_door);
    lv_label_set_text(s_lbl_hours, "Giờ mở: 08:00 - 21:30");
    lv_obj_set_size(s_lbl_hours, 280, 22);
    lv_label_set_long_mode(s_lbl_hours, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_lbl_hours, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(s_lbl_hours, lv_color_hex(0xE2E8F0), 0);
    lv_obj_align(s_lbl_hours, LV_ALIGN_TOP_RIGHT, 0, 3);

    s_lbl_ip = lv_label_create(s_card_door);
    lv_label_set_text(s_lbl_ip, "IP: -- • Atom: -- • Chạm để mở QR");
    lv_obj_set_size(s_lbl_ip, 434, 22);
    lv_label_set_long_mode(s_lbl_ip, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(s_lbl_ip, lv_color_hex(0x94A3B8), 0);
    lv_obj_set_pos(s_lbl_ip, 0, 38);
    lv_obj_add_flag(s_lbl_ip, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_lbl_ip, on_wifi_pill_click, LV_EVENT_CLICKED, nullptr);

    // 4. Card: 3 Recent Access Logs
    s_card_logs = lv_obj_create(s_root);
    lv_obj_set_pos(s_card_logs, 12, 138);
    lv_obj_set_size(s_card_logs, 456, 144);
    apply_card(s_card_logs, 0x0F172A);

    lv_obj_t* lbl_log_hdr = lv_label_create(s_card_logs);
    lv_label_set_text(lbl_log_hdr, LV_SYMBOL_LIST " 3 sự kiện gần nhất");
    lv_obj_set_style_text_color(lbl_log_hdr, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_pos(lbl_log_hdr, 0, 0);

    for (int i = 0; i < 3; ++i) {
        s_lbl_log_rows[i] = lv_label_create(s_card_logs);
        lv_label_set_text(s_lbl_log_rows[i], (i == 0) ? "Chưa có sự kiện ra/vào nào" : "");
        lv_obj_set_size(s_lbl_log_rows[i], 434, 24);
        lv_label_set_long_mode(s_lbl_log_rows[i], LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_color(s_lbl_log_rows[i], lv_color_hex(0x94A3B8), 0);
        lv_obj_set_pos(s_lbl_log_rows[i], 0, 30 + i * 32);
    }

    // 5. Bottom Action Grid (y=290..468)
    s_btn_unlock = make_action_btn(s_root, 12, 290, 222, 84, 0x16A34A, 0x15803D,
                                   LV_SYMBOL_OK "\nMỞ CỬA CHÍNH", nullptr, &s_lbl_unlock);
    lv_obj_add_event_cb(s_btn_unlock, on_unlock_event, LV_EVENT_ALL, nullptr);

    s_bar_unlock = lv_bar_create(s_btn_unlock);
    lv_obj_set_size(s_bar_unlock, 198, 8);
    lv_obj_align(s_bar_unlock, LV_ALIGN_BOTTOM_MID, 0, -2);
    lv_bar_set_range(s_bar_unlock, 0, 100);
    lv_bar_set_value(s_bar_unlock, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bar_unlock, lv_color_hex(0x1E293B), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar_unlock, lv_color_hex(0x4ADE80), LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_bar_unlock, 4, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bar_unlock, 4, LV_PART_INDICATOR);
    lv_obj_set_style_shadow_width(s_bar_unlock, 0, LV_PART_MAIN);
    lv_obj_add_flag(s_bar_unlock, LV_OBJ_FLAG_HIDDEN);

    make_action_btn(s_root, 246, 290, 222, 84, 0xDC2626, 0xB91C1C,
                    LV_SYMBOL_CLOSE "\nKHÓA CỬA NGAY", on_lock_click);

    s_btn_talk = make_action_btn(s_root, 12, 384, 144, 82, 0x0284C7, 0x0369A1,
                                 LV_SYMBOL_AUDIO "\nNÓI VỚI AI", on_talk_click, &s_lbl_talk);
    s_btn_ic = make_action_btn(s_root, 166, 384, 148, 82, 0x0D9488, 0x0F766E,
                               LV_SYMBOL_CALL "\nĐÀM THOẠI", on_intercom_click, &s_lbl_ic);
    make_action_btn(s_root, 324, 384, 144, 82, 0x334155, 0x475569,
                    LV_SYMBOL_EYE_OPEN "\nMẮT AI", on_back_eyes);

    // Ambient 3px edge strips on top
    s_edge.create(s_root);

    apply_latch_layout(false);
    refresh_recent_logs();
    s_last_activity_ms = now_ms();
    s_ui_timer = lv_timer_create(dash_tick_cb, 250, nullptr);
    return s_root;
}

void screen_dashboard_touch_activity(void) {
    bump_activity();
}

void screen_dashboard_set_idle_return_sec(uint16_t sec) {
    if (sec == 0) {
        s_idle_return_ms = 0;
    } else {
        uint16_t clamped = std::clamp<uint16_t>(sec, 5, 120);
        s_idle_return_ms = static_cast<int64_t>(clamped) * 1000LL;
    }
    bump_activity();
}

void screen_dashboard_update_status(const DoorStatus* status, const BatteryStatus* batt) {
    if (status) {
        s_cached_status = *status;
        s_has_cached_status = true;
    }
    if (!s_root) return;

    sync_intercom_button();
    refresh_recent_logs();

    if (status) {
        if (status->latched_open != s_last_latched_layout) {
            apply_latch_layout(status->latched_open);
        }

        // Top 4 Status Pills
        lv_label_set_text(s_lbl_wifi, status->sta_connected ? LV_SYMBOL_WIFI " STA" : LV_SYMBOL_WIFI " AP");
        lv_obj_set_style_border_color(s_pill_wifi,
                                      lv_color_hex(status->sta_connected ? 0x22C55E : 0xEF4444), 0);
        lv_obj_set_style_text_color(s_lbl_wifi,
                                    lv_color_hex(status->sta_connected ? 0x86EFAC : 0xFCA5A5), 0);

        lv_label_set_text(s_lbl_nuc, status->hub_online ? "NUC OK" : "NUC OFF");
        lv_obj_set_style_border_color(s_pill_nuc,
                                      lv_color_hex(status->hub_online ? 0x22C55E : 0xEF4444), 0);
        lv_obj_set_style_text_color(s_lbl_nuc,
                                    lv_color_hex(status->hub_online ? 0x86EFAC : 0xFCA5A5), 0);

        XiaozhiDeviceInfo info = {};
        xiaozhi_get_device_info(&info);
        const bool act_pending = !info.connected && info.activation_code[0] != '\0';
        if (status->xiaozhi_connected) {
            lv_label_set_text(s_lbl_ai, LV_SYMBOL_AUDIO " AI OK");
            lv_obj_set_style_border_color(s_pill_ai, lv_color_hex(0x38BDF8), 0);
            lv_obj_set_style_text_color(s_lbl_ai, lv_color_hex(0x7DD3FC), 0);
        } else if (act_pending) {
            char abuf[24];
            std::snprintf(abuf, sizeof(abuf), "Mã %.6s", info.activation_code);
            lv_label_set_text(s_lbl_ai, abuf);
            lv_obj_set_style_border_color(s_pill_ai, lv_color_hex(0xF59E0B), 0);
            lv_obj_set_style_text_color(s_lbl_ai, lv_color_hex(0xFDE68A), 0);
        } else {
            lv_label_set_text(s_lbl_ai, "AI OFF");
            lv_obj_set_style_border_color(s_pill_ai, lv_color_hex(0x64748B), 0);
            lv_obj_set_style_text_color(s_lbl_ai, lv_color_hex(0x94A3B8), 0);
        }

        // Door status badge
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

        // Hours + clock
        const char* t_iso = std::strchr(status->rtc_iso, 'T');
        char hm[8] = "--:--";
        if (t_iso && std::strlen(t_iso + 1) >= 5) {
            std::snprintf(hm, sizeof(hm), "%.5s", t_iso + 1);
        }
        char hbuf[64];
        if (status->today.enabled) {
            std::snprintf(hbuf, sizeof(hbuf), "%s • %02u:%02u - %02u:%02u",
                          hm,
                          static_cast<unsigned>(status->today.open_hhmm / 100),
                          static_cast<unsigned>(status->today.open_hhmm % 100),
                          static_cast<unsigned>(status->today.close_hhmm / 100),
                          static_cast<unsigned>(status->today.close_hhmm % 100));
        } else {
            std::snprintf(hbuf, sizeof(hbuf), "%s • Hôm nay đóng", hm);
        }
        lv_label_set_text(s_lbl_hours, hbuf);

        const char* ip_str = (status->sta_connected && status->sta_ip[0] != '\0')
                                 ? status->sta_ip
                                 : (status->ap_ip[0] != '\0' ? status->ap_ip : "192.168.4.1");
        char ipbuf[112];
        std::snprintf(ipbuf, sizeof(ipbuf), "IP: %s • Atom: %s (%u mặt)",
                      ip_str,
                      status->cam_online ? "Online" : "Offline",
                      static_cast<unsigned>(status->enrolled_faces));
        lv_label_set_text(s_lbl_ip, ipbuf);

        sync_unlock_button_visual();
    }

    if (batt && s_lbl_batt && s_pill_batt) {
        char bbuf[24];
        std::snprintf(bbuf, sizeof(bbuf), "%s %u%%",
                      batt->charging ? LV_SYMBOL_CHARGE : LV_SYMBOL_BATTERY_FULL,
                      static_cast<unsigned>(batt->percent));
        lv_label_set_text(s_lbl_batt, bbuf);
        uint32_t bcol = (batt->percent <= 20) ? 0xEF4444 : (batt->percent <= 45 ? 0xF59E0B : 0x22C55E);
        lv_obj_set_style_border_color(s_pill_batt, lv_color_hex(bcol), 0);
    }
}

void screen_dashboard_set_xiaozhi_state(XiaozhiState state, const char* /*subtitle*/) {
    s_xz_state = state;
    if (!s_lbl_talk) return;
    switch (state) {
        case XiaozhiState::Connecting:
            lv_label_set_text(s_lbl_talk, LV_SYMBOL_REFRESH "\nĐANG NỐI AI");
            break;
        case XiaozhiState::Listening:
            lv_label_set_text(s_lbl_talk, LV_SYMBOL_OK "\nGỬI NGAY");
            break;
        case XiaozhiState::Thinking:
            lv_label_set_text(s_lbl_talk, LV_SYMBOL_REFRESH "\nĐANG NGHĨ");
            break;
        case XiaozhiState::Speaking:
            lv_label_set_text(s_lbl_talk, LV_SYMBOL_CLOSE "\nNGẮT LỜI");
            break;
        case XiaozhiState::FollowUp:
            lv_label_set_text(s_lbl_talk, LV_SYMBOL_AUDIO "\nNÓI TIẾP");
            break;
        default:
            lv_label_set_text(s_lbl_talk, LV_SYMBOL_AUDIO "\nNÓI VỚI AI");
            break;
    }
}
