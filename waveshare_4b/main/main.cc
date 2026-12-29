#include <stdio.h>

#include "application.h"
#include "board_hal.h"
#include "contracts/assist_bridge.h"
#include "door_service.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "net_portal/dns_captive_server.h"
#include "net_portal/web_server.h"
#include "net_portal/wifi_dual_manager.h"
#include "nvs_flash.h"
#include "iot/now_hub.h"
#include "ui_lcd_bridge.h"
#include "xiaozhi_bridge.h"

namespace {

constexpr const char* TAG = "main_4b";

esp_err_t init_nvs_storage(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS truncated/outdated (%s); erasing...", esp_err_to_name(err));
        err = nvs_flash_erase();
        if (err == ESP_OK) err = nvs_flash_init();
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
        ESP_LOGE(TAG, "Mount LittleFS '%s' at '%s' failed: %s",
                 partition_label, base_path, esp_err_to_name(err));
        return err;
    }
    size_t total = 0, used = 0;
    if (esp_littlefs_info(partition_label, &total, &used) == ESP_OK) {
        ESP_LOGI(TAG, "Mounted '%s' at '%s' (%zu / %zu B)", partition_label, base_path, used, total);
    }
    return ESP_OK;
}

}  // namespace

extern "C" void app_main(void) {
    ESP_LOGI(TAG, "=== ACLAB Desk Panel 4B (Waveshare ESP32-S3-Touch-LCD-4B) Boot ===");

    // 1) NVS Flash init
    ESP_ERROR_CHECK(init_nvs_storage());

    // 2) Peek optional local relay GPIO (default -1 on Waveshare 4B)
    int relay_gpio = -1;
    uint8_t relay_active = 1;
    door_config_peek_relay(&relay_gpio, &relay_active);

    // 3) Waveshare 4B HAL boot order:
    //    I2C0 -> TCA9554 -> AXP2101 -> PCF85063 -> ST7701 480x480 RGB -> GT911 -> ES8311+ES7210
    ESP_ERROR_CHECK(board_hal_init(relay_gpio, relay_active));

    // 4) Check 8s BOOT button recovery hold
    bool recovery_hold = board_is_recovery_hold_8s();

    // 5) Mount LittleFS partitions (www_fs at /www, data_fs at /data)
    mount_littlefs_partition("/www", "www_fs");
    mount_littlefs_partition("/data", "data_fs");

    // 6) Door service init (low-latency NUC Hub client + async logger)
    ESP_ERROR_CHECK(door_service_init());
    if (recovery_hold) {
        ESP_LOGW(TAG, "Applying 8s recovery reset (Admin & Wi-Fi -> defaults)");
        door_reset_admin_and_wifi();
    }

    // 7) Wi-Fi Dual-Mode (SoftAP + STA, WIFI_PS_NONE always active!)
    WifiConfig wifi_cfg = {};
    door_get_wifi_config(&wifi_cfg);
    if (wifi_dual_init(&wifi_cfg) == ESP_OK && wifi_dual_is_sta_connected()) {
        wifi_dual_sync_sntp_now();
    }

    // ESP-NOW hub for the lab's IoT devices; the panel works without it
    if (esp_err_t now_err = now_hub_init(); now_err != ESP_OK) {
        ESP_LOGE(TAG, "ESP-NOW hub failed: %s", esp_err_to_name(now_err));
    }

    // 8) Start Captive DNS & Web Portal/Admin Server
    if (wifi_dual_is_ap_active()) {
        dns_captive_start();
    }
    web_server_start();

    // 9) Register LVGL 480x480 RGB + GT911 & create Eyes + Dashboard UI
    ESP_ERROR_CHECK(board_lvgl_register());
    ESP_ERROR_CHECK(ui_lcd_init());
    EyesConfig eyes_cfg = {};
    if (door_get_eyes_config(&eyes_cfg) == ESP_OK) {
        ui_lcd_set_eyes_config(&eyes_cfg);
    }

    // Music, reminders and local voice commands; the panel works without them
    if (esp_err_t assist_err = assist_init(); assist_err != ESP_OK) {
        ESP_LOGE(TAG, "assist_init failed: %s", esp_err_to_name(assist_err));
    }

    // 10) Initialize Xiaozhi Full-Duplex + ESP-SR WakeNet9/AEC & apply saved config
    ESP_ERROR_CHECK(Application::GetInstance().Init());
    XiaozhiConfig xz_cfg = {};
    if (door_get_xiaozhi_config(&xz_cfg) == ESP_OK) {
        board_audio_set_volume(xz_cfg.volume);
        board_lcd_set_brightness(xz_cfg.brightness);
        xiaozhi_apply_wake_config(xz_cfg.wake_word_enabled, xz_cfg.aec_enabled,
                                  xz_cfg.wake_mode, xz_cfg.wake_model,
                                  xz_cfg.wake_phrase, xz_cfg.wake_sensitivity);
        if (wifi_dual_is_sta_connected()) {
            xiaozhi_apply_runtime_config(xz_cfg.ota_url, xz_cfg.ws_url, xz_cfg.volume, xz_cfg.brightness,
                                         xz_cfg.wake_word_enabled, xz_cfg.aec_enabled, xz_cfg.follow_up_sec);
        }
    }

    // 11) Start LVGL + Status tasks
    ESP_ERROR_CHECK(Application::Run());
    ESP_LOGI(TAG, "Waveshare 4B boot complete! Free internal=%u B, PSRAM=%u B",
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
}
