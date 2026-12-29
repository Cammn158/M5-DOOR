#pragma once

#include "contracts/assist_bridge.h"
#include "lvgl.h"

// The face that shows the song being played, like the round screen of the Raspberry Pi assistant.
lv_obj_t* screen_music_create(void);
void screen_music_update(const AssistView* view);
