#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "lvgl.h"

esp_err_t taiji_board_init(void);
esp_err_t taiji_board_set_backlight(uint8_t percent);
uint8_t taiji_board_get_backlight(void);

// Reads mono 16kHz PCM16 samples from the onboard mic (I2S STD or PDM).
esp_err_t taiji_board_mic_read(int16_t* out, size_t max_samples, size_t* out_samples, uint32_t timeout_ms);

// LVGL mutex lock (required when touching LVGL objects outside LVGL task).
bool taiji_ui_lock(uint32_t timeout_ms);
void taiji_ui_unlock(void);
lv_disp_t* taiji_board_get_disp(void);
bool taiji_board_touch_ok(void);
