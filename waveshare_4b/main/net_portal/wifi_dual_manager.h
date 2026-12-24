#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "door_service.h"
#include "esp_err.h"

struct WifiScanEntry {
    char ssid[33];
    int8_t rssi;
    uint8_t authmode;
};

esp_err_t wifi_dual_init(const WifiConfig* cfg);
esp_err_t wifi_dual_apply_config(const WifiConfig* cfg);
bool wifi_dual_is_sta_connected(void);
bool wifi_dual_is_ap_active(void);
void wifi_dual_get_ips(char* sta_ip, size_t sta_len, char* ap_ip, size_t ap_len);
esp_err_t wifi_dual_scan(WifiScanEntry* out_list, size_t max_items, size_t* out_count);
esp_err_t wifi_dual_sync_sntp_now(void);
