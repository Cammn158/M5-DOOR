#pragma once

#include <stdint.h>

#include "board_hal.h"
#include "door_service.h"
#include "lvgl.h"
#include "xiaozhi_bridge.h"

lv_obj_t* screen_dashboard_create(void);
void screen_dashboard_update_status(const DoorStatus* status, const BatteryStatus* batt);
void screen_dashboard_set_xiaozhi_state(XiaozhiState state, const char* subtitle);
void screen_dashboard_touch_activity(void);
void screen_dashboard_set_idle_return_sec(uint16_t sec);
