#pragma once

#include "board_hal.h"
#include "door_service.h"
#include "lvgl.h"
#include "xiaozhi_bridge.h"

lv_obj_t* screen_clock_create(void);
void screen_clock_update_status(const DoorStatus* status, const BatteryStatus* batt);
void screen_clock_set_xiaozhi_state(XiaozhiState state);
void screen_clock_refresh_indicators(void);
void screen_clock_set_reminder(const char* text);  // the next alarm, "" = none
