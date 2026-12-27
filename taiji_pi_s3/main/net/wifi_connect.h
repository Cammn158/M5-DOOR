#pragma once

#include <stdbool.h>
#include "esp_err.h"

typedef void (*wifi_status_cb_t)(bool connected, const char* ip_or_state);

esp_err_t wifi_connect_init(wifi_status_cb_t cb);
esp_err_t wifi_connect_save_wifi(const char* ssid, const char* pass);
esp_err_t wifi_connect_save_target(const char* url);
bool wifi_connect_is_up(void);
const char* wifi_connect_get_ssid(void);
const char* wifi_connect_get_target_url(void);

// Triggers an HTTP GET to the configured target URL (e.g. panel/NUC/hub endpoint).
// Returns ESP_ERR_NOT_FOUND if no target URL is configured yet.
esp_err_t wifi_connect_trigger(const char* reason);
