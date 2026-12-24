#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lvgl.h"

void screen_cam_preview_show(lv_obj_t* parent, const char* title, const char* status);
void screen_cam_preview_update(lv_obj_t* parent,
                               const uint8_t* jpg_data,
                               size_t jpg_len,
                               uint16_t width,
                               uint16_t height,
                               bool has_box,
                               uint8_t bx0,
                               uint8_t by0,
                               uint8_t bx1,
                               uint8_t by1,
                               const char* status);
void screen_cam_preview_hide(void);
