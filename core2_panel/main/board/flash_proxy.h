#pragma once

#include "esp_err.h"

esp_err_t flash_proxy_start(void);  // before the first task with a stack in PSRAM
