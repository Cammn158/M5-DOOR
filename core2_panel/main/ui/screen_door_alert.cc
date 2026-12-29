#include "screen_door_alert.h"

#include <algorithm>
#include <cstdio>

#include "lab_door/nuc_hub_client.h"
#include "ui_kit.h"

namespace {

using namespace kit;

constexpr int64_t IGNORE_TOUCH_MS = 500;  // it may appear under a finger that was aiming at something else

lv_obj_t* s_alert = nullptr;
lv_obj_t* s_bar = nullptr;
lv_timer_t* s_timer = nullptr;
int64_t s_since_ms = 0;
int64_t s_total_ms = 3000;
int64_t s_pressed_ms = 0;  // 0 = the unlock button is not being held

void on_timer(lv_timer_t*) {
    const int64_t gone = now_ms() - s_since_ms;
    if (gone >= s_total_ms) return screen_door_alert_hide();
    lv_bar_set_value(s_bar, static_cast<int>(100 - gone * 100 / s_total_ms), LV_ANIM_OFF);
}

bool is_ready() { return now_ms() - s_since_ms >= IGNORE_TOUCH_MS; }

void on_dismiss(lv_event_t*) {
    ui_lcd_note_user_touch();
    if (is_ready()) screen_door_alert_hide();
}

// Same rule as on the dashboard: a tap in the opening hours, else held for 0.8 s.
void on_unlock(lv_event_t* e) {
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        ui_lcd_note_user_touch();
        s_pressed_ms = is_ready() ? now_ms() : 0;
    } else if (code == LV_EVENT_PRESS_LOST) {
        s_pressed_ms = 0;
    } else if ((code == LV_EVENT_PRESSING || code == LV_EVENT_CLICKED) && s_pressed_ms) {
        if (ui_lcd_unlock_needs_hold() ? now_ms() - s_pressed_ms < HOLD_MS : code != LV_EVENT_CLICKED) return;
        s_pressed_ms = 0;
        if (lv_indev_t* touch = lv_indev_get_act()) lv_indev_wait_release(touch);
        ui_lcd_unlock_from_panel();
        screen_door_alert_hide();
    }
}

void on_call(lv_event_t*) {
    ui_lcd_note_user_touch();
    if (!is_ready()) return;
    if (!nuc_hub_intercom_is_active()) nuc_hub_intercom_start();
    screen_door_alert_hide();
}

}  // namespace

void screen_door_alert_show(lv_obj_t* parent, DoorUiEvent evt, const char* actor, const char* detail, uint32_t duration_ms) {
    screen_door_alert_hide();
    if (!parent) return;
    uint32_t color = 0xEF4444;
    const char* title = LV_SYMBOL_CLOSE " TỪ CHỐI MỞ CỬA";
    if (evt == DoorUiEvent::UnlockOk) {
        color = 0x22C55E;
        title = LV_SYMBOL_OK " ĐÃ MỞ CỬA";
    } else if (evt == DoorUiEvent::FaceMatched) {
        color = 0x10B981;
        title = LV_SYMBOL_OK " NHẬN RA KHUÔN MẶT";
    } else if (evt == DoorUiEvent::DoorbellRung) {
        color = AMBER;
        title = LV_SYMBOL_BELL " CÓ KHÁCH BẤM CHUÔNG";
    } else if (evt == DoorUiEvent::FaceDenied) {
        title = LV_SYMBOL_CLOSE " KHUÔN MẶT LẠ";
    }
    const bool bell = evt == DoorUiEvent::DoorbellRung;
    const int height = bell ? 158 : 112;

    s_alert = box(parent, 8, (UI_LCD_H - height) / 2, 304, height, 0x0F172A, 14);
    lv_obj_add_flag(s_alert, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_border_width(s_alert, 3, 0);
    lv_obj_set_style_border_color(s_alert, lv_color_hex(color), 0);
    lv_obj_add_event_cb(s_alert, on_dismiss, LV_EVENT_CLICKED, nullptr);
    lv_obj_align(label(s_alert, &vn_font_16, color, title), LV_ALIGN_TOP_MID, 0, 9);
    char text[160];
    const bool both = actor && actor[0] && detail && detail[0];
    std::snprintf(text, sizeof(text), "%s%s%s", actor ? actor : "", both ? "\n" : "", detail ? detail : "");
    lv_label_set_text(label_in(s_alert, 10, 34, 278, 63, &vn_font_16, WHITE), text);  // three lines
    if (bell) {
        const bool hold = ui_lcd_unlock_needs_hold();
        lv_obj_t* unlock = button(s_alert, 9, 100, 136, 42, hold ? 0xB45309 : GREEN, &vn_font_16,
                                  hold ? LV_SYMBOL_WARNING " Giữ để mở" : LV_SYMBOL_OK " Mở cửa", nullptr);
        lv_obj_add_event_cb(unlock, on_unlock, LV_EVENT_ALL, nullptr);
        button(s_alert, 153, 100, 136, 42, BLUE, &vn_font_16, LV_SYMBOL_CALL " Nói chuyện", on_call);
    }
    s_bar = bar(s_alert, 270, 4, color);
    lv_obj_align(s_bar, LV_ALIGN_BOTTOM_MID, 0, -4);
    lv_bar_set_value(s_bar, 100, LV_ANIM_OFF);

    s_total_ms = duration_ms > 500 ? duration_ms : 3000;
    s_since_ms = now_ms();
    s_pressed_ms = 0;
    s_timer = lv_timer_create(on_timer, 60, nullptr);
}

void screen_door_alert_hide(void) {
    if (s_timer) lv_timer_del(s_timer);
    if (s_alert) lv_obj_del(s_alert);
    s_timer = nullptr;
    s_alert = nullptr;
}

bool screen_door_alert_is_open(void) { return s_alert != nullptr; }
