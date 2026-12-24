#pragma once

#include <stdint.h>

#include "board_hal.h"
#include "door_service.h"
#include "esp_err.h"
#include "xiaozhi_bridge.h"

esp_err_t ui_lcd_init(void);
void ui_lcd_update_status(const DoorStatus* status, const BatteryStatus* batt);
void ui_lcd_set_xiaozhi_state(XiaozhiState state, const char* subtitle);
void ui_lcd_set_emotion(XiaozhiEmotion emotion);
void ui_lcd_show_dashboard(void);
void ui_lcd_show_eyes(void);
void ui_lcd_show_qr(const char* ssid, const char* pass, const char* url);
void ui_lcd_hide_qr(void);
void ui_lcd_show_door_alert(DoorUiEvent evt, const char* actor, const char* detail, uint32_t duration_ms);
void ui_lcd_show_cam_preview(const char* title, const char* status);
void ui_lcd_update_cam_preview(const uint8_t* jpg_data,
                               size_t jpg_len,
                               uint16_t width,
                               uint16_t height,
                               bool has_box,
                               uint8_t bx0,
                               uint8_t by0,
                               uint8_t bx1,
                               uint8_t by1,
                               const char* status);
void ui_lcd_hide_cam_preview(void);
