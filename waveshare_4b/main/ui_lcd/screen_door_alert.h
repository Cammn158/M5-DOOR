#pragma once

#include <stdint.h>

#include "door_service.h"
#include "lvgl.h"

void screen_door_alert_show(lv_obj_t* parent, DoorUiEvent evt, const char* actor, const char* detail, uint32_t duration_ms);
void screen_door_alert_hide(void);
bool screen_door_alert_is_open(void);
