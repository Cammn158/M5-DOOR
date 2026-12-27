#include "ui_round.h"

#include "lvgl.h"
#include "taiji_board.h"

namespace {

constexpr uint32_t CLR_BG = 0x090D16;
constexpr uint32_t CLR_IDLE = 0x22D3EE;
constexpr uint32_t CLR_WAKE = 0x34D399;
constexpr uint32_t CLR_CONN = 0xFBBF24;
constexpr uint32_t CLR_ERR = 0xF87171;
constexpr uint32_t CLR_MUTED = 0x94A3B8;

lv_obj_t* s_ring = nullptr;
lv_obj_t* s_eye_l = nullptr;
lv_obj_t* s_eye_r = nullptr;
lv_obj_t* s_status = nullptr;
lv_obj_t* s_wifi = nullptr;
lv_obj_t* s_btn = nullptr;
lv_obj_t* s_btn_lbl = nullptr;
lv_obj_t* s_wake_lbl = nullptr;
ui_connect_cb_t s_on_tap = nullptr;
bool s_blink_closed = false;

uint32_t state_color(UiState st) {
    switch (st) {
        case UiState::WakeDetected:
        case UiState::Connected: return CLR_WAKE;
        case UiState::Connecting: return CLR_CONN;
        case UiState::Error: return CLR_ERR;
        default: return CLR_IDLE;
    }
}

void btn_event_cb(lv_event_t* e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED && s_on_tap) {
        s_on_tap();
    }
}

void blink_timer_cb(lv_timer_t*) {
    if (!s_eye_l || !s_eye_r) return;
    s_blink_closed = !s_blink_closed;
    lv_coord_t h = s_blink_closed ? 8 : 54;
    lv_obj_set_height(s_eye_l, h);
    lv_obj_set_height(s_eye_r, h);
    lv_obj_align(s_eye_l, LV_ALIGN_CENTER, -48, -28);
    lv_obj_align(s_eye_r, LV_ALIGN_CENTER, 48, -28);
}

void style_eye(lv_obj_t* eye, uint32_t color) {
    lv_obj_set_size(eye, 44, 54);
    lv_obj_set_style_radius(eye, 22, 0);
    lv_obj_set_style_bg_color(eye, lv_color_hex(color), 0);
    lv_obj_set_style_border_width(eye, 0, 0);
    lv_obj_set_style_shadow_color(eye, lv_color_hex(color), 0);
    lv_obj_set_style_shadow_width(eye, 18, 0);
    lv_obj_set_style_shadow_opa(eye, LV_OPA_50, 0);
}

}  // namespace

esp_err_t ui_round_init(ui_connect_cb_t on_tap_connect) {
    s_on_tap = on_tap_connect;
    if (!taiji_ui_lock(200)) return ESP_ERR_TIMEOUT;

    lv_obj_t* scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_hex(CLR_BG), 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    // Outer status ring hugging the 360x360 round bezel
    s_ring = lv_obj_create(scr);
    lv_obj_set_size(s_ring, 344, 344);
    lv_obj_center(s_ring);
    lv_obj_set_style_radius(s_ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ring, 4, 0);
    lv_obj_set_style_border_color(s_ring, lv_color_hex(CLR_IDLE), 0);
    lv_obj_clear_flag(s_ring, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    // Top Wi-Fi badge (safe area for circular screen)
    s_wifi = lv_label_create(scr);
    lv_label_set_text(s_wifi, "Wi-Fi: --");
    lv_obj_set_style_text_font(s_wifi, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_wifi, lv_color_hex(CLR_MUTED), 0);
    lv_obj_align(s_wifi, LV_ALIGN_TOP_MID, 0, 26);

    // WakeWord hint
    s_wake_lbl = lv_label_create(scr);
    lv_label_set_text(s_wake_lbl, "Wake: Hi ESP");
    lv_obj_set_style_text_font(s_wake_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_wake_lbl, lv_color_hex(CLR_IDLE), 0);
    lv_obj_align(s_wake_lbl, LV_ALIGN_TOP_MID, 0, 48);

    // Expressive minimal eyes
    s_eye_l = lv_obj_create(scr);
    s_eye_r = lv_obj_create(scr);
    style_eye(s_eye_l, CLR_IDLE);
    style_eye(s_eye_r, CLR_IDLE);
    lv_obj_clear_flag(s_eye_l, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_eye_r, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(s_eye_l, LV_ALIGN_CENTER, -48, -28);
    lv_obj_align(s_eye_r, LV_ALIGN_CENTER, 48, -28);

    // Status text (wrapped inside circular safe width)
    s_status = lv_label_create(scr);
    lv_label_set_text(s_status, "SAN SANG");
    lv_obj_set_width(s_status, 270);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_status, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_status, lv_color_white(), 0);
    lv_obj_align(s_status, LV_ALIGN_CENTER, 0, 38);

    // Big tap-to-connect button inside circular bottom safe zone
    s_btn = lv_btn_create(scr);
    lv_obj_set_size(s_btn, 186, 56);
    lv_obj_align(s_btn, LV_ALIGN_BOTTOM_MID, 0, -48);
    lv_obj_set_style_radius(s_btn, 28, 0);
    lv_obj_set_style_bg_color(s_btn, lv_color_hex(0x0284C7), 0);
    lv_obj_add_event_cb(s_btn, btn_event_cb, LV_EVENT_CLICKED, nullptr);

    s_btn_lbl = lv_label_create(s_btn);
    lv_label_set_text(s_btn_lbl, "KET NOI");
    lv_obj_set_style_text_font(s_btn_lbl, &lv_font_montserrat_20, 0);
    lv_obj_center(s_btn_lbl);

    // Periodic gentle blink
    lv_timer_create(blink_timer_cb, 3200, nullptr);

    taiji_ui_unlock();
    return ESP_OK;
}

void ui_round_set_state(UiState st, const char* status_text) {
    if (!taiji_ui_lock(100)) return;
    uint32_t c = state_color(st);
    if (s_ring) lv_obj_set_style_border_color(s_ring, lv_color_hex(c), 0);
    if (s_eye_l) {
        lv_obj_set_style_bg_color(s_eye_l, lv_color_hex(c), 0);
        lv_obj_set_style_shadow_color(s_eye_l, lv_color_hex(c), 0);
    }
    if (s_eye_r) {
        lv_obj_set_style_bg_color(s_eye_r, lv_color_hex(c), 0);
        lv_obj_set_style_shadow_color(s_eye_r, lv_color_hex(c), 0);
    }
    if (s_status && status_text) lv_label_set_text(s_status, status_text);
    if (s_btn_lbl) {
        lv_label_set_text(s_btn_lbl, (st == UiState::Connecting) ? "DANG NOI..." : "KET NOI");
    }
    taiji_ui_unlock();
}

void ui_round_set_wifi(bool up, const char* text) {
    if (!taiji_ui_lock(100)) return;
    if (s_wifi) {
        lv_label_set_text(s_wifi, text ? text : (up ? "Wi-Fi: OK" : "Wi-Fi: --"));
        lv_obj_set_style_text_color(s_wifi, lv_color_hex(up ? CLR_WAKE : CLR_MUTED), 0);
    }
    taiji_ui_unlock();
}

void ui_round_set_wake_label(const char* wake_label) {
    if (!taiji_ui_lock(100)) return;
    if (s_wake_lbl && wake_label) {
        lv_label_set_text_fmt(s_wake_lbl, "Wake: %s", wake_label);
    }
    taiji_ui_unlock();
}

void ui_round_set_vad(bool speaking) {
    if (!taiji_ui_lock(50)) return;
    if (s_ring) {
        lv_obj_set_style_border_width(s_ring, speaking ? 8 : 4, 0);
    }
    taiji_ui_unlock();
}
