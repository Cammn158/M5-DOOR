#include "screen_clock.h"

#include <cstdio>
#include <cstring>
#include <ctime>

#include "board_hal.h"
#include "lab_door/nuc_hub_client.h"
#include "ui_kit.h"

namespace {

using namespace kit;

lv_obj_t* s_root = nullptr;
lv_obj_t* s_lbl_time = nullptr;
lv_obj_t* s_lbl_date = nullptr;
lv_obj_t* s_door = nullptr;
lv_obj_t* s_lbl_mode = nullptr;  // meeting or night mode; under it the next reminder
lv_obj_t* s_lbl_reminder = nullptr;
lv_obj_t* s_pills[4] = {};       // Wi-Fi, NUC, AI, battery
AmbientEdge s_edge;
XiaozhiState s_state = XiaozhiState::Idle;

void refresh_time() {
    struct tm t = {};
    if (board_rtc_get(&t) != ESP_OK || t.tm_year + 1900 < 2020) return;
    static const char* const DAYS[] = {"Chủ nhật", "Thứ hai", "Thứ ba", "Thứ tư", "Thứ năm", "Thứ sáu", "Thứ bảy"};
    char text[48];
    std::snprintf(text, sizeof(text), "%02d:%02d", t.tm_hour, t.tm_min);
    ui_set_text(s_lbl_time, text);
    std::snprintf(text, sizeof(text), "%s, %02d/%02d/%04d", DAYS[(t.tm_wday % 7 + 7) % 7], t.tm_mday, t.tm_mon + 1, t.tm_year + 1900);
    ui_set_text(s_lbl_date, text);
}

void refresh_mode() {
    uint32_t left_s = 0;
    char text[64] = "";
    if (ui_lcd_get_focus_state(&left_s)) {
        std::snprintf(text, sizeof(text), LV_SYMBOL_MUTE " Chế độ Họp • còn %u phút", static_cast<unsigned>((left_s + 59) / 60));
        ui_set_text_color(s_lbl_mode, 0xFDE68A);
    } else if (ui_lcd_is_night_mode()) {
        std::snprintf(text, sizeof(text), "Chế độ Đêm • Tự dịu ánh sáng");
        ui_set_text_color(s_lbl_mode, GREY);
    }
    ui_set_text(s_lbl_mode, text);
}

void on_pill(lv_event_t* e) {
    ui_lcd_note_user_touch();
    switch (reinterpret_cast<intptr_t>(lv_event_get_user_data(e))) {
        case 0: ui_lcd_trigger_context_qr(); break;
        case 1: nuc_hub_request_sync_now(); break;
        case 2: xiaozhi_toggle_chat(); break;
        default: ui_lcd_open_drawer(); break;
    }
}

void on_timer(lv_timer_t*) {
    if (lv_scr_act() != s_root) return;
    bool edge = false;
    uint32_t color = 0;
    lv_opa_t opa = LV_OPA_COVER;
    ui_lcd_compute_ambient_edge(s_state, 0x22D3EE, 0xA78BFA, &edge, &color, &opa);
    s_edge.apply(edge, color, opa);
    refresh_time();
    refresh_mode();
}

void set_pill(int i, const char* text, uint32_t border, uint32_t color) {
    ui_set_text(text_of(s_pills[i]), text);
    ui_set_border(s_pills[i], border);
    ui_set_text_color(text_of(s_pills[i]), color);
}

}  // namespace

lv_obj_t* screen_clock_create(void) {
    s_root = screen(BACK);
    navigate_by_swipes(s_root);
    s_lbl_time = label(s_root, &clock_font_70, WHITE, "--:--");
    lv_obj_align(s_lbl_time, LV_ALIGN_TOP_MID, 0, 18);
    s_lbl_date = label(s_root, &kit_font_22, GREY, "Đang đồng bộ giờ...");
    lv_obj_align(s_lbl_date, LV_ALIGN_TOP_MID, 0, 76);
    s_door = button(s_root, 30, 112, 260, 28, CARD, &vn_font_16, "", nullptr, nullptr, 14);
    lv_obj_clear_flag(s_door, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_border_width(s_door, 1, 0);
    s_lbl_mode = label_in(s_root, 8, 145, 304, 21, &vn_font_16, GREY);
    s_lbl_reminder = label_in(s_root, 8, 167, 304, 21, &vn_font_16, 0xFBBF24);
    for (int i = 0; i < 4; ++i) {
        s_pills[i] = button(s_root, 6 + i * 78, 194, 74, 28, CARD, &vn_font_16, "--", on_pill, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        lv_obj_set_style_border_width(s_pills[i], 1, 0);
        lv_obj_set_style_border_color(s_pills[i], lv_color_hex(LINE), 0);
        lv_obj_set_ext_click_area(s_pills[i], 4);
    }
    ui_make_page_dots(s_root, 1, 0x34D399, 0x475569);
    s_edge.create(s_root);
    refresh_time();
    lv_timer_create(on_timer, 250, nullptr);
    return s_root;
}

void screen_clock_set_reminder(const char* text) {
    static char s_shown[256] = "";  // the label itself keeps the shortened text
    if (!s_root || std::strcmp(s_shown, text) == 0) return;
    std::snprintf(s_shown, sizeof(s_shown), "%s", text);
    lv_label_set_text(s_lbl_reminder, s_shown);
}

void screen_clock_update_status(const DoorStatus* status, const BatteryStatus* battery) {
    if (!s_root) return;
    refresh_time();
    refresh_mode();
    if (status) {
        char text[64];
        uint32_t back = CARD, border = 0x475569;
        if (status->lockdown) {
            std::snprintf(text, sizeof(text), LV_SYMBOL_CLOSE " Đang khóa toàn bộ");
            back = 0x7F1D1D;
            border = 0xEF4444;
        } else if (status->latched_open) {
            std::snprintf(text, sizeof(text), LV_SYMBOL_OK " Cửa đang giữ mở");
            back = 0x14532D;
            border = 0x22C55E;
        } else if (status->allowed_now && status->today.enabled) {
            std::snprintf(text, sizeof(text), "Lab đang mở • đến %02u:%02u", status->today.close_hhmm / 100U, status->today.close_hhmm % 100U);
            back = 0x14532D;
            border = 0x22C55E;
        } else {
            std::snprintf(text, sizeof(text), "Đang đóng cửa");
        }
        ui_set_text(text_of(s_door), text);
        ui_set_bg(s_door, back);
        ui_set_border(s_door, border);
        if (status->sta_connected) set_pill(0, LV_SYMBOL_WIFI, 0x22C55E, 0x86EFAC);
        else set_pill(0, LV_SYMBOL_WIFI " AP", AMBER, 0xFDE68A);
        if (status->hub_online) set_pill(1, LV_SYMBOL_OK " NUC", 0x22C55E, 0x86EFAC);
        else set_pill(1, LV_SYMBOL_CLOSE " NUC", 0x64748B, GREY);
        const AiPillLook ai = ui_lcd_ai_pill_look();
        set_pill(2, ai_text(ai), ai.border, ai.color);
    }
    if (battery) {
        char text[24];
        battery_text(text, sizeof(text), battery);
        set_pill(3, text, battery_color(battery), 0xCBD5E1);
    }
}

void screen_clock_set_xiaozhi_state(XiaozhiState state) { s_state = state; }

void screen_clock_refresh_indicators(void) {
    if (s_root) refresh_mode();
}
