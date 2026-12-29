#include "screen_alarm.h"

#include <cstdio>
#include <ctime>

#include "board_hal.h"
#include "clock_font_112.h"
#include "esp_timer.h"
#include "ui_lcd_internal.h"
#include "vn_font_16.h"

LV_FONT_DECLARE(vn_30);

namespace {

constexpr int64_t IGNORE_TOUCH_MS = 500;  // it may appear under a finger that was aiming at something else

lv_obj_t* s_cover = nullptr;
lv_obj_t* s_text = nullptr;
lv_obj_t* s_time = nullptr;
int64_t s_since_ms = 0;

int64_t now_ms() { return esp_timer_get_time() / 1000LL; }

void on_tap(lv_event_t*) {
    ui_lcd_note_user_touch();
    if (now_ms() - s_since_ms < IGNORE_TOUCH_MS) return;
    assist_silence_alarm();
}

void open() {
    s_since_ms = now_ms();
    s_cover = lv_obj_create(lv_layer_top());
    lv_obj_move_background(s_cover);  // the doorbell stays on top
    lv_obj_set_size(s_cover, 480, 480);
    lv_obj_set_pos(s_cover, 0, 0);
    lv_obj_set_style_bg_color(s_cover, lv_color_hex(0x1C0A02), 0);
    lv_obj_set_style_bg_opa(s_cover, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_cover, 0, 0);
    lv_obj_set_style_pad_all(s_cover, 0, 0);
    lv_obj_set_style_border_width(s_cover, 6, 0);
    lv_obj_set_style_border_color(s_cover, lv_color_hex(0xF59E0B), 0);
    lv_obj_set_style_text_font(s_cover, &vn_font_16, 0);
    lv_obj_set_style_text_color(s_cover, lv_color_hex(0xF8FAFC), 0);
    lv_obj_clear_flag(s_cover, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_cover, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_cover, on_tap, LV_EVENT_CLICKED, nullptr);

    lv_obj_t* bell = lv_label_create(s_cover);
    lv_obj_set_style_text_font(bell, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(bell, lv_color_hex(0xF59E0B), 0);
    lv_label_set_text(bell, LV_SYMBOL_BELL);
    lv_obj_align(bell, LV_ALIGN_TOP_MID, 0, 26);

    s_time = lv_label_create(s_cover);
    lv_obj_set_style_text_font(s_time, &clock_font_112, 0);
    lv_label_set_text(s_time, "");
    lv_obj_align(s_time, LV_ALIGN_TOP_MID, 0, 88);

    static lv_font_t font;
    font = vn_30;
    font.fallback = &vn_font_16;
    s_text = lv_label_create(s_cover);
    lv_obj_set_style_text_font(s_text, &font, 0);
    lv_obj_set_style_text_align(s_text, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_size(s_text, 430, 134);  // three lines
    lv_label_set_long_mode(s_text, LV_LABEL_LONG_DOT);
    lv_label_set_text(s_text, "");
    lv_obj_align(s_text, LV_ALIGN_TOP_MID, 0, 208);

    lv_obj_t* button = lv_btn_create(s_cover);
    lv_obj_set_size(button, 300, 76);
    lv_obj_align(button, LV_ALIGN_BOTTOM_MID, 0, -28);
    lv_obj_set_style_bg_color(button, lv_color_hex(0xD97706), 0);
    lv_obj_set_style_radius(button, 20, 0);
    lv_obj_set_style_shadow_width(button, 0, 0);
    lv_obj_add_event_cb(button, on_tap, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* label = lv_label_create(button);
    lv_obj_set_style_text_font(label, &font, 0);
    lv_label_set_text(label, "Tắt chuông");
    lv_obj_center(label);
}

}  // namespace

void screen_alarm_update(const AssistView* view) {
    if (view->ringing && !s_cover) open();
    if (!s_cover) return;
    if (!view->ringing) {
        lv_obj_del(s_cover);
        s_cover = nullptr;
        return;
    }
    ui_set_text(s_text, view->alarm);
    ui_set_border(s_cover, (now_ms() / 600) % 2 ? 0xF59E0B : 0x78350F);
    struct tm t = {};
    char text[8] = "";
    if (board_rtc_get(&t) == ESP_OK && t.tm_year + 1900 >= 2020) std::snprintf(text, sizeof(text), "%02d:%02d", t.tm_hour, t.tm_min);
    ui_set_text(s_time, text);
}

bool screen_alarm_is_open(void) { return s_cover != nullptr; }
