#pragma once

#include "board_hal.h"
#include "driver/i2c_master.h"
#include "esp_err.h"

esp_err_t axp2101_init(i2c_master_bus_handle_t i2c_bus);
esp_err_t axp2101_get_battery(BatteryStatus* out);
void axp2101_power_off(void);
