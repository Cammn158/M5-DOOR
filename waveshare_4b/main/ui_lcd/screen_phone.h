#pragma once

#include "board_hal.h"
#include "contracts/assist_bridge.h"
#include "lvgl.h"
#include "ui_lcd_internal.h"

// The panel as a Nokia X: a home page of colored tiles, and small apps.
lv_obj_t* screen_phone_create(void);
void screen_phone_home(void);
void screen_phone_sync(const AssistView* view);  // every quarter of a second
void screen_phone_update_status(const DoorStatus* status, const BatteryStatus* battery);
void screen_phone_set_xiaozhi_state(XiaozhiState state, const char* subtitle);
bool screen_phone_is_busy(void);  // an app that music may not push off the screen
