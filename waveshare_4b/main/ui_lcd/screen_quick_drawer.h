#pragma once

#include <stdbool.h>

#include "lvgl.h"

void screen_quick_drawer_show(lv_obj_t* parent);
void screen_quick_drawer_hide(void);
bool screen_quick_drawer_is_open(void);
bool screen_quick_drawer_is_dragging(void);
void screen_quick_drawer_refresh_state(void);
