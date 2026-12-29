#pragma once

#include "contracts/assist_bridge.h"
#include "ui_kit.h"

// Between screen_phone.cc, which is the phone, and phone_apps.cc, its apps. As on the panel, for a smaller page.
struct PhoneApp {
    const char* name;
    uint32_t color;
    const char* symbol;  // both nullptr = the day of the month
    void (*draw)(lv_draw_ctx_t* ctx, lv_coord_t x, lv_coord_t y);  // from the middle of the icon
    void (*go)();                       // another screen, or:
    void (*open)(lv_obj_t* page);       // fills the page; it is emptied when the app is left
    void (*close)();                    // may be nullptr, like tick
    void (*tick)(const AssistView* view);  // every quarter of a second
    bool busy;                          // must not be pushed off the screen by music
};
constexpr int PHONE_APPS_N = 12;
constexpr int PHONE_ALARMS = 4;  // this tile also shows how many there are
extern const PhoneApp PHONE_APPS[PHONE_APPS_N];  // in the order of the tiles

constexpr lv_coord_t PHONE_BAR_H = 24;
constexpr lv_coord_t PHONE_KEYS_H = 38;
constexpr lv_coord_t PHONE_PAGE_W = UI_LCD_W;
constexpr lv_coord_t PHONE_PAGE_H = UI_LCD_H - PHONE_BAR_H - PHONE_KEYS_H;

// The two keys at the bottom. `on_left` nullptr = no left key.
void phone_set_keys(const char* left, void (*on_left)(), const char* right = LV_SYMBOL_LEFT, void (*on_right)() = nullptr);
bool phone_is_visible(void);
void phone_open_app(const char* name);
