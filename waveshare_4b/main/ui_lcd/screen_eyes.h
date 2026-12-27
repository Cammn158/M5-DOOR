#pragma once

#include <stdint.h>

#include "board_hal.h"
#include "door_service.h"
#include "lvgl.h"
#include "xiaozhi_bridge.h"

lv_obj_t* screen_eyes_create(void);
// Studio picture shared by the other faces; null until it is painted (or without memory for it).
const lv_img_dsc_t* screen_eyes_stage_backdrop(void);
void screen_eyes_set_state(XiaozhiState state, const char* subtitle);
void screen_eyes_set_tool_activity(const char* tool_name, bool active);
void screen_eyes_set_emotion(XiaozhiEmotion emotion);
void screen_eyes_test_emotion(XiaozhiEmotion emotion, uint32_t duration_ms);
void screen_eyes_apply_config(const EyesConfig* cfg);
void screen_eyes_update_status(const DoorStatus* status, const BatteryStatus* batt);
void screen_eyes_on_door_event(DoorUiEvent evt, const char* actor, const char* detail);
