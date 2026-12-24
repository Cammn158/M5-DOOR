#pragma once

#include <time.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

esp_err_t pcf85063_init(i2c_master_bus_handle_t i2c_bus);
esp_err_t pcf85063_get_time(struct tm* out_tm);
esp_err_t pcf85063_set_time(const struct tm* in_tm);
