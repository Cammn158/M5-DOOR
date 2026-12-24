#pragma once

#include "lvgl.h"
#include "ui_lcd_bridge.h"

void screen_door_alert_show(lv_obj_t* parent,
                            DoorUiEvent evt,
                            const char* actor,
                            const char* detail,
                            uint32_t duration_ms);
void screen_door_alert_hide(void);
