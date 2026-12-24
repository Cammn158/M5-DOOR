#pragma once

#include "lvgl.h"
#include "ui_lcd_bridge.h"

lv_obj_t* screen_main_create(void);
void screen_main_update_status(const DoorStatus* status, const BatteryStatus* batt);
void screen_main_set_xiaozhi_state(XiaozhiState state, const char* subtitle);
