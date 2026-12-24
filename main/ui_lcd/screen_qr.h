#pragma once

#include "lvgl.h"

void screen_qr_show(lv_obj_t* parent, const char* ssid, const char* pass, const char* url);
void screen_qr_hide(void);
