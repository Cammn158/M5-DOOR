#pragma once

#include "board_hal.h"
#include "door_service.h"
#include "lvgl.h"
#include "xiaozhi_bridge.h"

lv_obj_t* screen_eyes_create(void);
void screen_eyes_set_state(XiaozhiState state, const char* subtitle);
void screen_eyes_set_emotion(XiaozhiEmotion emotion);
void screen_eyes_update_status(const DoorStatus* status, const BatteryStatus* batt);
void screen_eyes_on_door_event(DoorUiEvent evt, const char* actor, const char* detail);
