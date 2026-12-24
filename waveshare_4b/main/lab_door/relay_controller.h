#pragma once

#include <stdint.h>

#if __has_include("contracts/door_service.h")
#include "contracts/door_service.h"
#else
#include "door_service.h"
#endif

uint32_t relay_clamp_pulse_ms(uint32_t pulse_ms);
esp_err_t relay_controller_init(const RelayConfig* cfg);
esp_err_t relay_controller_apply_config(const RelayConfig* cfg);
esp_err_t relay_controller_pulse(uint32_t pulse_ms);
esp_err_t relay_controller_latch_open(void);
esp_err_t relay_controller_lock(void);
bool relay_controller_is_latched_open(void);
esp_err_t relay_controller_force_off(void);
void relay_controller_deinit(void);
