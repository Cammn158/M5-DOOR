#pragma once

#include <stddef.h>

#if __has_include("contracts/door_service.h")
#include "contracts/door_service.h"
#else
#include "door_service.h"
#endif

esp_err_t access_logger_init(void);
void access_logger_set_storage_path(const char* path);
void access_logger_log(const char* actor,
                       const char* method,
                       const char* result,
                       const char* detail);
