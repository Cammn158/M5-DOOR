#pragma once

#include <stddef.h>

#if __has_include("contracts/door_service.h")
#include "contracts/door_service.h"
#else
#include "door_service.h"
#endif

esp_err_t face_access_init(bool start_uart_task = true);
void face_access_deinit(void);
esp_err_t face_access_clear_all(void);
uint16_t face_access_get_enrolled_count(void);
bool face_access_is_cam_online(void);
