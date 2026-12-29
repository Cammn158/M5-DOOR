#include "screen_dashboard.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "lab_door/nuc_hub_client.h"
#include "ui_kit.h"
#include "ui_lcd_bridge.h"

namespace {

using namespace kit;

constexpr int64_t OPENED_SHOWN_MS = 3000;

lv_obj_t* s_root = nullptr;
lv_obj_t* s_pills[4] = {};
lv_obj_t* s_card = nullptr;
lv_obj_t* s_lbl_state = nullptr;
lv_obj_t* s_lbl_hours = nullptr;
lv_obj_t* s_lbl_net = nullptr;
lv_obj_t* s_rows[2] = {};
lv_obj_t* s_unlock = nullptr;
lv_obj_t* s_lock = nullptr;
lv_obj_t* s_talk = nullptr;
lv_obj_t* s_call = nullptr;
AmbientEdge s_edge;

XiaozhiState s_state = XiaozhiState::Idle;
int64_t s_active_at = 0;
int64_t s_return_ms = 15000;
int64_t s_opened_until = 0;

const char* method_text(const char* method) {
    static constexpr const char* TEXTS[][2] = {{"DESK_NUC", "Bàn trực"}, {"DESK", "Bàn trực"}, {"FACE", "Khuôn mặt"}, {"PIN", "Mã PIN"}, {"BELL", "Chuông cửa"},
                                               {"ADMIN", "Admin"}, {"ADMIN_LOGIN", "Quản trị"}, {"SECURITY", "Bảo mật"}, {"LOCK", "Khóa cửa"}};
    if (!method[0]) return "Hệ thống";
    for (const auto& t : TEXTS) {
        if (std::strcmp(method, t[0]) == 0) return t[1];
    }
    return method;
}

const char* result_text(const char* result, uint32_t* color) {
    const auto has = [result](const char* what) { return std::strstr(result, what) != nullptr; };
    const bool failed = has("FAIL") || has("DEN");
    *color = failed ? 0xFCA5A5 : 0xCBD5E1;
    if (!result[0]) return "--";
    if (has("LOGIN")) return failed ? "Sai mật khẩu" : (*color = 0x7DD3FC, "Đăng nhập");
    if (has("SET_")) return *color = 0xC4B5FD, "Cập nhật";
    if (has("OK") || has("LATCH") || has("OVERRIDE") || has("UNLOCK")) return failed ? "Thất bại" : (*color = 0x86EFAC, "Đã mở");
    if (has("BELL")) return *color = 0xFDE68A, "Bấm chuông";
    if (has("LOCK")) return *color = 0x93C5FD, "Đã khóa";
    return failed ? "Từ chối" : result;
}

void refresh_logs() {
    static AccessLogEntry s_entries[2];
    const size_t count = door_logs_get_recent(s_entries, 2);
    for (size_t i = 0; i < 2; ++i) {
        char line[128] = "";
        uint32_t color = 0x64748B;
        if (i < count) {
            const AccessLogEntry& e = s_entries[i];
            const char* result = result_text(e.result, &color);
            std::snprintf(line, sizeof(line), "%.5s • %s • %s", std::strlen(e.ts) >= 16 ? e.ts + 11 : "--:--", e.actor[0] ? e.actor : method_text(e.method), result);
        } else if (i == 0) {
            std::snprintf(line, sizeof(line), "Chưa có sự kiện ra vào nào");
        }
        static char s_shown[2][128];
        if (std::strcmp(s_shown[i], line) != 0) {
            std::memcpy(s_shown[i], line, sizeof(line));
            lv_label_set_text(s_rows[i], line);
        }
        ui_set_text_color(s_rows[i], color);
    }
}

void refresh_unlock() {
    const int64_t left = s_opened_until - now_ms();
    if (left <= 0) return refresh_unlock_button(s_unlock);
    char text[40];
    std::snprintf(text, sizeof(text), LV_SYMBOL_OK " Đang mở %d", static_cast<int>(left / 1000 + 1));
    ui_set_text(text_of(s_unlock), text);
    ui_set_bg(s_unlock, 0x15803D);
    show(lv_obj_get_child(s_unlock, 1), false);
}

void on_opened() {
    s_opened_until = now_ms() + OPENED_SHOWN_MS;
    refresh_unlock();
}

void on_lock(lv_event_t*) {
    ui_lcd_note_user_touch();
    s_opened_until = 0;
    door_desk_lock_async(DEVICE_ACTOR);
    refresh_unlock();
}

void on_talk(lv_event_t*) {
    ui_lcd_note_user_touch();
    xiaozhi_toggle_chat();
}

void refresh_call() {
    const bool on = nuc_hub_intercom_is_active();
    ui_set_text(text_of(s_call), on ? LV_SYMBOL_CLOSE " Ngắt" : LV_SYMBOL_CALL " Gọi cửa");
    ui_set_bg(s_call, on ? RED : 0x0D9488);
}

void on_call(lv_event_t*) {
    ui_lcd_note_user_touch();
    nuc_hub_intercom_toggle();
    refresh_call();
}

void on_eyes(lv_event_t*) {
    ui_lcd_note_user_touch();
    ui_lcd_show_eyes();
}

void on_pill(lv_event_t* e) {
    ui_lcd_note_user_touch();
    switch (reinterpret_cast<intptr_t>(lv_event_get_user_data(e))) {
        case 0: ui_lcd_trigger_context_qr(); break;
        case 1:
            nuc_hub_request_sync_now();
            ui_set_text(text_of(s_pills[1]), LV_SYMBOL_REFRESH " NUC");
            break;
        case 2: xiaozhi_toggle_chat(); break;
        default: ui_lcd_open_drawer(); break;
    }
}

void set_pill(int i, const char* text, bool good) {
    ui_set_text(text_of(s_pills[i]), text);
    ui_set_border(s_pills[i], good ? 0x22C55E : 0xEF4444);
    ui_set_text_color(text_of(s_pills[i]), good ? 0x86EFAC : 0xFCA5A5);
}

void on_timer(lv_timer_t*) {
    if (lv_scr_act() != s_root) return;
    if (s_opened_until) {
        refresh_unlock();
        if (now_ms() >= s_opened_until) s_opened_until = 0;
    }
    bool edge = false;
    uint32_t color = 0;
    lv_opa_t opa = LV_OPA_COVER;
    ui_lcd_compute_ambient_edge(s_state, 0x22D3EE, 0xA78BFA, &edge, &color, &opa);
    s_edge.apply(edge, color, opa);
    if (ui_lcd_is_idle_frozen() || is_unlock_held()) return screen_dashboard_touch_activity();
    if (s_return_ms > 0 && now_ms() - s_active_at >= s_return_ms) ui_lcd_show_eyes();
}

}  // namespace

lv_obj_t* screen_dashboard_create(void) {
    s_root = screen(0x0B1120);
    navigate_by_swipes(s_root);
    for (int i = 0; i < 4; ++i) {
        s_pills[i] = button(s_root, 6 + i * 78, 4, 74, 26, 0x0F172A, &vn_font_16, "--", on_pill, reinterpret_cast<void*>(static_cast<intptr_t>(i)), 8);
        lv_obj_set_style_border_width(s_pills[i], 1, 0);
        lv_obj_set_style_border_color(s_pills[i], lv_color_hex(0x475569), 0);
        lv_obj_set_ext_click_area(s_pills[i], 4);
    }
    s_card = box(s_root, 6, 35, 308, 50, GREEN, 10);
    s_lbl_state = label_in(s_card, 10, 4, 130, 21, &vn_font_16, 0xFFFFFF, LV_TEXT_ALIGN_LEFT);
    s_lbl_hours = label_in(s_card, 140, 4, 158, 21, &vn_font_16, 0xFFFFFF, LV_TEXT_ALIGN_RIGHT);
    s_lbl_net = label_in(s_card, 10, 26, 288, 21, &vn_font_16, 0xE2E8F0, LV_TEXT_ALIGN_LEFT);
    for (int i = 0; i < 2; ++i) s_rows[i] = label_in(s_root, 14, 90 + i * 21, 292, 21, &vn_font_16, 0x64748B, LV_TEXT_ALIGN_LEFT);

    s_unlock = button(s_root, 6, 136, 151, 44, GREEN, &vn_font_16, "", nullptr);
    make_unlock_button(s_unlock, on_opened);
    s_lock = button(s_root, 163, 136, 151, 44, RED, &vn_font_16, LV_SYMBOL_CLOSE " Khóa cửa", on_lock);
    s_talk = button(s_root, 6, 184, 104, 40, BLUE, &vn_font_16, "", on_talk);
    s_call = button(s_root, 114, 184, 104, 40, 0x0D9488, &vn_font_16, "", on_call);
    button(s_root, 222, 184, 92, 40, LINE, &vn_font_16, LV_SYMBOL_EYE_OPEN " Mắt", on_eyes);
    ui_make_page_dots(s_root, 2, 0x34D399, 0x475569);
    s_edge.create(s_root);

    refresh_call();
    refresh_logs();
    screen_dashboard_set_xiaozhi_state(XiaozhiState::Idle, nullptr);
    screen_dashboard_touch_activity();
    lv_timer_create(on_timer, 250, nullptr);
    return s_root;
}

void screen_dashboard_touch_activity(void) { s_active_at = now_ms(); }

void screen_dashboard_set_idle_return_sec(uint16_t sec) {
    s_return_ms = sec ? std::clamp<int>(sec, 5, 120) * 1000 : 0;
    screen_dashboard_touch_activity();
}

void screen_dashboard_update_status(const DoorStatus* status, const BatteryStatus* battery) {
    if (!s_root) return;
    refresh_call();
    refresh_logs();
    refresh_unlock();
    if (status) {
        set_pill(0, status->sta_connected ? LV_SYMBOL_WIFI : LV_SYMBOL_WIFI " AP", status->sta_connected);
        set_pill(1, status->hub_online ? LV_SYMBOL_OK " NUC" : LV_SYMBOL_CLOSE " NUC", status->hub_online);
        const AiPillLook ai = ui_lcd_ai_pill_look();
        ui_set_text(text_of(s_pills[2]), ai_text(ai));
        ui_set_border(s_pills[2], ai.border);
        ui_set_text_color(text_of(s_pills[2]), ai.color);

        const char* state = status->lockdown ? "Khóa toàn bộ" : status->latched_open ? "Đang giữ mở" : status->allowed_now ? "Trong giờ mở" : "Ngoài giờ";
        ui_set_text(s_lbl_state, state);
        ui_set_bg(s_card, status->lockdown ? 0x991B1B : status->latched_open ? 0x075985 : status->allowed_now ? 0x166534 : 0x92400E);
        char text[96];
        if (status->today.enabled) {
            std::snprintf(text, sizeof(text), "%02u:%02u - %02u:%02u", status->today.open_hhmm / 100U, status->today.open_hhmm % 100U,
                          status->today.close_hhmm / 100U, status->today.close_hhmm % 100U);
        } else {
            std::snprintf(text, sizeof(text), "Hôm nay đóng");
        }
        ui_set_text(s_lbl_hours, text);
        std::snprintf(text, sizeof(text), "%s • Camera %s", status->sta_connected && status->sta_ip[0] ? status->sta_ip : status->ap_ip[0] ? status->ap_ip : "192.168.4.1",
                      status->cam_online ? "bật" : "tắt");
        if (status->iot_online) std::snprintf(text + std::strlen(text), sizeof(text) - std::strlen(text), " • %u máy", status->iot_online);
        static char s_shown[96] = "";
        if (std::strcmp(s_shown, text) != 0) {
            std::memcpy(s_shown, text, sizeof(s_shown));
            lv_label_set_text(s_lbl_net, text);
        }
    }
    if (battery) {
        char text[24];
        battery_text(text, sizeof(text), battery);
        ui_set_text(text_of(s_pills[3]), text);
        ui_set_border(s_pills[3], battery_color(battery));
    }
}

void screen_dashboard_set_xiaozhi_state(XiaozhiState state, const char*) {
    s_state = state;
    if (!s_talk) return;
    const char* text = LV_SYMBOL_AUDIO " Nói AI";
    uint32_t color = BLUE;
    switch (state) {
        case XiaozhiState::Connecting: text = LV_SYMBOL_REFRESH " Đang nối"; color = 0xB45309; break;
        case XiaozhiState::Listening:  text = LV_SYMBOL_OK " Gửi"; color = 0x15803D; break;
        case XiaozhiState::Thinking:   text = LV_SYMBOL_REFRESH " Đang nghĩ"; color = 0x6D28D9; break;
        case XiaozhiState::Speaking:   text = LV_SYMBOL_STOP " Ngắt lời"; color = RED; break;
        case XiaozhiState::FollowUp:   text = LV_SYMBOL_AUDIO " Nói tiếp"; break;
        default: break;
    }
    ui_set_text(text_of(s_talk), text);
    ui_set_bg(s_talk, color);
}
