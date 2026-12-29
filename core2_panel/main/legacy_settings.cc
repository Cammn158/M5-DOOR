#include "legacy_settings.h"

#include <cstdio>
#include <cstring>

#include "door_service.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

namespace {

constexpr const char* TAG = "old_settings";
constexpr const char* PARTITION = "nvs_old";

bool read_old(const char* space, const char* key, char* out, size_t size) {
    nvs_handle_t h = 0;
    if (nvs_open_from_partition(PARTITION, space, NVS_READONLY, &h) != ESP_OK) return false;
    const bool ok = nvs_get_str(h, key, out, &size) == ESP_OK && out[0];
    nvs_close(h);
    return ok;
}

void import_all() {
    char ssid[33] = "", pass[65] = "", id[24] = "";
    WifiConfig wifi = {};
    if (read_old("wifi", "ssid", ssid, sizeof(ssid)) && door_get_wifi_config(&wifi) == ESP_OK && !wifi.sta_ssid[0]) {
        read_old("wifi", "password", pass, sizeof(pass));
        std::snprintf(wifi.sta_ssid, sizeof(wifi.sta_ssid), "%s", ssid);
        std::snprintf(wifi.sta_pass, sizeof(wifi.sta_pass), "%s", pass);
        wifi.sta_enabled = true;
        ESP_LOGI(TAG, "Wi-Fi network %s: %s", ssid, esp_err_to_name(door_set_wifi_config(&wifi)));
    }
    nvs_handle_t h = 0;
    if (read_old("xiaozhi", "mac", id, sizeof(id)) && std::strlen(id) == 17 && nvs_open("xz_ota", NVS_READWRITE, &h) == ESP_OK) {
        size_t size = 0;
        if (nvs_get_str(h, "device_id", nullptr, &size) == ESP_ERR_NVS_NOT_FOUND && nvs_set_str(h, "device_id", id) == ESP_OK) nvs_commit(h);
        nvs_close(h);
        ESP_LOGI(TAG, "Name at the AI server: %s", id);
    }
}

}  // namespace

void legacy_settings_import(void) {
    nvs_handle_t h = 0;
    uint8_t done = 0;
    if (nvs_open("core2", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_get_u8(h, "imported", &done);
    if (!done) {
        const esp_err_t err = nvs_flash_init_partition(PARTITION);
        if (err == ESP_OK) import_all();
        else ESP_LOGW(TAG, "Nothing to take over (%s)", esp_err_to_name(err));
        nvs_flash_deinit_partition(PARTITION);
        if (nvs_set_u8(h, "imported", 1) == ESP_OK) nvs_commit(h);
    }
    nvs_close(h);
}
