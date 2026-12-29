#pragma once
using esp_err_t = int;
#define ESP_OK 0
#define ESP_FAIL (-1)
#define ESP_ERR_NO_MEM 0x101
inline const char* esp_err_to_name(esp_err_t) { return "error"; }
