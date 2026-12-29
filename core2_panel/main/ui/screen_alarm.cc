#include "screen_alarm.h"

#include <cstdio>
#include <cstring>
#include <ctime>

#include "board_hal.h"
#include "ui_kit.h"

namespace {

using namespace kit;

constexpr int64_t IGNORE_TOUCH_MS = 500;  // it may appear under a finger that was aiming at something else

lv_obj_t* s_cover = nullptr;
lv_obj_t* s_text = nullptr;
lv_obj_t* s_time = nullptr;
int64_t s_since_ms = 0;
char s_shown[224] = "";

void on_tap(lv_event_t*) {
    ui_lcd_note_user_touch();
    if (now_ms() - s_since_ms >= IGNORE_TOUCH_MS) assist_silence_alarm();
}

void open() {
    s_since_ms = now_ms();
    s_shown[0] = 0;
    s_cover = box(lv_layer_top(), 0, 0, UI_LCD_W, UI_LCD_H, 0x1C0A02);
    lv_obj_move_background(s_cover);  // the doorbell stays on top
    lv_obj_add_flag(s_cover, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_border_width(s_cover, 4, 0);
    lv_obj_set_style_border_color(s_cover, lv_color_hex(AMBER), 0);
    lv_obj_add_event_cb(s_cover, on_tap, LV_EVENT_CLICKED, nullptr);
    s_time = label(s_cover, &clock_font_70, WHITE);
    lv_obj_align(s_time, LV_ALIGN_TOP_MID, 0, 16);
    lv_obj_align(label(s_cover, &lv_font_montserrat_28, AMBER, LV_SYMBOL_BELL), LV_ALIGN_TOP_RIGHT, -12, 12);
    s_text = label_in(s_cover, 10, 80, 292, 96, &kit_font_22, WHITE);  // three lines
    button(s_cover, 60, 184, 192, 42, 0xD97706, &kit_font_22, "Tắt chuông", on_tap, nullptr, 14);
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
    if (std::strcmp(s_shown, view->alarm) != 0) {
        std::snprintf(s_shown, sizeof(s_shown), "%s", view->alarm);
        lv_label_set_text(s_text, s_shown);
    }
    ui_set_border(s_cover, (now_ms() / 600) % 2 ? 0xF59E0B : 0x78350F);
    struct tm t = {};
    char text[8] = "";
    if (board_rtc_get(&t) == ESP_OK && t.tm_year + 1900 >= 2020) std::snprintf(text, sizeof(text), "%02d:%02d", t.tm_hour, t.tm_min);
    ui_set_text(s_time, text);
}

bool screen_alarm_is_open(void) { return s_cover != nullptr; }
