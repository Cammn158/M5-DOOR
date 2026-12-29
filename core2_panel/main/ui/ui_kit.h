#pragma once

#include "board_hal.h"
#include "lvgl.h"
#include "ui_lcd_internal.h"
#include "vn_font_16.h"

// Shared by the screens of the Core2 (320x240). The screens themselves have the same names and interfaces as those of
// the panel, so that ui_lcd.cc serves both.

LV_FONT_DECLARE(vn_22);
LV_FONT_DECLARE(clock_font_70);

extern lv_font_t kit_font_22;  // vn_22 with symbols of its size, and the small font for the rest; ready after the first kit_screen()

namespace kit {

constexpr uint32_t BACK = 0x020617;
constexpr uint32_t CARD = 0x1E293B;
constexpr uint32_t LINE = 0x334155;
constexpr uint32_t WHITE = 0xF8FAFC;
constexpr uint32_t GREY = 0x94A3B8;
constexpr uint32_t GREEN = 0x16A34A;
constexpr uint32_t RED = 0xDC2626;
constexpr uint32_t AMBER = 0xF59E0B;
constexpr uint32_t BLUE = 0x0284C7;

int64_t now_ms();

lv_obj_t* screen(uint32_t color);
lv_obj_t* box(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, uint32_t color, lv_coord_t radius = 0);
lv_obj_t* label(lv_obj_t* parent, const lv_font_t* font, uint32_t color, const char* text = "");
// Of a fixed size; what does not fit ends in "..."
lv_obj_t* label_in(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, const lv_font_t* font, uint32_t color,
                   lv_text_align_t align = LV_TEXT_ALIGN_CENTER);
// A box with a text in the middle; the text is its first child
lv_obj_t* button(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, uint32_t color, const lv_font_t* font,
                 const char* text, lv_event_cb_t action, void* data = nullptr, lv_coord_t radius = 10);
inline lv_obj_t* text_of(lv_obj_t* button) { return lv_obj_get_child(button, 0); }
lv_obj_t* bar(lv_obj_t* parent, lv_coord_t w, lv_coord_t h, uint32_t color);
void show(lv_obj_t* obj, bool on);

// Swipes left, right and up lead to the other faces and the drawer, on every face alike.
void navigate_by_swipes(lv_obj_t* root);

// "Unlock" is a tap in the opening hours, else it must be held for 0.8 s. `opened` is called after the command was sent.
void make_unlock_button(lv_obj_t* button, void (*opened)());
void refresh_unlock_button(lv_obj_t* button);
bool is_unlock_held();
constexpr int64_t HOLD_MS = 800;

void battery_text(char* out, size_t len, const BatteryStatus* battery);
uint32_t battery_color(const BatteryStatus* battery);
const char* ai_text(const AiPillLook& look);  // of an activation code only the digits: there is no room for more

}  // namespace kit

// ---- The three circles under the screen ----
// A screen that has something better for them than "previous, talk, next" handles them here; false = it has not.
bool screen_eyes_take_button(int which);
bool screen_phone_take_button(int which);
bool screen_music_take_button(int which);
void ui_buttons_start(void);  // from the first screen that is made
