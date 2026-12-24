#include <stdio.h>

#include "application.h"
#include "board_hal.h"
#include "door_service.h"
#include "esp_err.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "net_portal/dns_captive_server.h"
#include "net_portal/web_server.h"
#include "net_portal/wifi_dual_manager.h"
#include "nvs_flash.h"
#include "ui_lcd_bridge.h"
#include "xiaozhi_bridge.h"

namespace {

constexpr const char* TAG = "main";

esp_err_t init_nvs_storage(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition truncated/outdated (%s); erasing...", esp_err_to_name(err));
        err = nvs_flash_erase();
        if (err == ESP_OK) {
            err = nvs_flash_init();
        }
    }
    return err;
}

esp_err_t mount_littlefs_partition(const char* base_path, const char* partition_label) {
    esp_vfs_littlefs_conf_t conf = {};
    conf.base_path = base_path;
    conf.partition_label = partition_label;
    conf.format_if_mount_failed = true;
    conf.dont_mount = false;

    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount LittleFS '%s' at '%s': %s",
                 partition_label, base_path, esp_err_to_name(err));
        return err;
    }

    size_t total = 0;
    size_t used = 0;
    if (esp_littlefs_info(partition_label, &total, &used) == ESP_OK) {
        ESP_LOGI(TAG, "Mounted '%s' at '%s' (%zu / %zu bytes used)",
                 partition_label, base_path, used, total);
    }
    return ESP_OK;
}

}  // namespace

extern "C" void app_main(void) {
    ESP_LOGI(TAG, "=== Door_M5 Smart Lab Door & Xiaozhi Boot ===");

    // 1) NVS Flash init
    ESP_ERROR_CHECK(init_nvs_storage());

    // 2) Peek Relay GPIO & active level from NVS (or defaults) BEFORE HAL init
    int relay_gpio = 32;
    uint8_t relay_active = 1;
    ESP_ERROR_CHECK(door_config_peek_relay(&relay_gpio, &relay_active));

    // 3) Strict Core2 HAL boot order:
    //    AXP192 -> BM8563 -> Relay Safe-OFF -> LCD/Touch -> Audio(Idle) -> UART2
    ESP_ERROR_CHECK(board_hal_init(relay_gpio, relay_active));

    // 4) Check 8s recovery hold at boot (power button or top-left / bottom-left touch)
    bool recovery_hold = board_is_recovery_hold_8s();

    // 5) Mount LittleFS partitions: www_fs at /www and assets at /data
    mount_littlefs_partition("/www", "www_fs");
    mount_littlefs_partition("/data", "assets");

    // 6) Door service init; apply recovery reset if held 8s
    ESP_ERROR_CHECK(door_service_init());
    if (recovery_hold) {
        ESP_LOGW(TAG, "Applying 8s recovery reset (Admin & Wi-Fi -> defaults)");
        esp_err_t rst_err = door_reset_admin_and_wifi();
        if (rst_err != ESP_OK) {
            ESP_LOGE(TAG, "door_reset_admin_and_wifi failed: %s", esp_err_to_name(rst_err));
        }
    }

    // 7) Wi-Fi Dual-Mode init (AP + STA + SNTP -> BM8563 RTC)
    WifiConfig wifi_cfg = {};
    if (door_get_wifi_config(&wifi_cfg) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to read WifiConfig; using defaults");
    }
    esp_err_t wifi_err = wifi_dual_init(&wifi_cfg);
    if (wifi_err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_dual_init failed: %s", esp_err_to_name(wifi_err));
    } else if (wifi_dual_is_sta_connected()) {
        wifi_dual_sync_sntp_now();
    }

    // 8) Start Captive DNS (when SoftAP is active) & Embedded HTTP Web Server
    if (wifi_dual_is_ap_active()) {
        esp_err_t dns_err = dns_captive_start();
        if (dns_err != ESP_OK) {
            ESP_LOGW(TAG, "dns_captive_start failed: %s", esp_err_to_name(dns_err));
        }
    }
    esp_err_t web_err = web_server_start();
    if (web_err != ESP_OK) {
        ESP_LOGE(TAG, "web_server_start failed: %s", esp_err_to_name(web_err));
    }

    // 9) Register LVGL display/touch drivers & create UI screens
    ESP_ERROR_CHECK(board_lvgl_register());
    ESP_ERROR_CHECK(ui_lcd_init());

    // 10) Initialize Application callbacks (xiaozhi_bridge_init + door event cb)
    //     and apply persisted XiaozhiConfig (volume, brightness, ota_url, ws_url)
    ESP_ERROR_CHECK(Application::GetInstance().Init());

    XiaozhiConfig xz_cfg = {};
    if (door_get_xiaozhi_config(&xz_cfg) == ESP_OK) {
        esp_err_t xz_err = xiaozhi_apply_runtime_config(
            xz_cfg.ota_url, xz_cfg.ws_url, xz_cfg.volume, xz_cfg.brightness);
        if (xz_err != ESP_OK) {
            ESP_LOGW(TAG, "xiaozhi_apply_runtime_config warning: %s", esp_err_to_name(xz_err));
        }
    }

    // 11) Start Application::Run() tasks (LVGL pump + 1s status/lifecycle loop)
    ESP_ERROR_CHECK(Application::Run());

    ESP_LOGI(TAG, "Boot sequence complete");
}
