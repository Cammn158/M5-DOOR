// The desk panel (waveshare_4b) on an M5Stack Core2. Same order as in waveshare_4b/main/main.cc.
#include "application.h"
#include "board/flash_proxy.h"
#include "board_hal.h"
#include "contracts/assist_bridge.h"
#include "door_service.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "iot/now_hub.h"
#include "legacy_settings.h"
#include "net_portal/dns_captive_server.h"
#include "net_portal/web_server.h"
#include "net_portal/wifi_dual_manager.h"
#include "nvs_flash.h"
#include "ui_lcd_bridge.h"
#include "xiaozhi_bridge.h"

namespace {

constexpr const char* TAG = "core2_panel";

void show_memory(const char* after) {
    ESP_LOGI(TAG, "RAM after %s: internal %u (largest %u), PSRAM %u", after,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
}

void mount(const char* path, const char* partition) {
    esp_vfs_littlefs_conf_t conf = {};
    conf.base_path = path;
    conf.partition_label = partition;
    conf.format_if_mount_failed = true;
    if (const esp_err_t err = esp_vfs_littlefs_register(&conf); err != ESP_OK) {
        ESP_LOGE(TAG, "Partition %s: %s", partition, esp_err_to_name(err));
    }
}

}  // namespace

extern "C" void app_main(void) {
    ESP_LOGI(TAG, "=== ACLAB Core2 Panel ===");
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(flash_proxy_start());
    show_memory("start");

    ESP_ERROR_CHECK(board_hal_init(-1, 1));
    const bool recovery = board_is_recovery_hold_8s();
    mount("/www", "www_fs");
    mount("/data", "data_fs");

    ESP_ERROR_CHECK(door_service_init());
    legacy_settings_import();
    if (recovery) {
        ESP_LOGW(TAG, "Resetting the admin password and Wi-Fi");
        door_reset_admin_and_wifi();
    }
    show_memory("the board and the settings");

    WifiConfig wifi = {};
    door_get_wifi_config(&wifi);
    if (wifi_dual_init(&wifi) == ESP_OK && wifi_dual_is_sta_connected()) wifi_dual_sync_sntp_now();
    if (err = now_hub_init(); err != ESP_OK) ESP_LOGE(TAG, "ESP-NOW hub failed: %s", esp_err_to_name(err));
    if (wifi_dual_is_ap_active()) dns_captive_start();
    web_server_start();
    show_memory("the network");

    ESP_ERROR_CHECK(board_lvgl_register());
    ESP_ERROR_CHECK(ui_lcd_init());
    show_memory("the screens");
    if (err = assist_init(); err != ESP_OK) ESP_LOGE(TAG, "assist_init failed: %s", esp_err_to_name(err));

    ESP_ERROR_CHECK(Application::GetInstance().Init());
    static XiaozhiConfig s_ai;
    if (door_get_xiaozhi_config(&s_ai) == ESP_OK) {
        board_audio_set_volume(s_ai.volume);
        board_lcd_set_brightness(s_ai.brightness);
        xiaozhi_apply_wake_config(s_ai.wake_word_enabled, s_ai.aec_enabled, s_ai.wake_mode, s_ai.wake_model, s_ai.wake_phrase,
                                  s_ai.wake_sensitivity);
        if (wifi_dual_is_sta_connected()) {
            xiaozhi_apply_runtime_config(s_ai.ota_url, s_ai.ws_url, s_ai.volume, s_ai.brightness, s_ai.wake_word_enabled,
                                         s_ai.aec_enabled, s_ai.follow_up_sec);
        }
    }
    ESP_ERROR_CHECK(Application::Run());
    show_memory("everything");
}
