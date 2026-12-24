#pragma once

#include <stdbool.h>

#include "esp_err.h"

esp_err_t dns_captive_start(void);
void dns_captive_stop(void);
bool dns_captive_is_running(void);
