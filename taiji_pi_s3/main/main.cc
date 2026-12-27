#include "board_config.h"

#if !TAIJI_HOST_LINK

#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "taiji_board.h"
#include "ui_round.h"
#include "wake_word_engine.h"
#include "wifi_connect.h"
#include "xiaozhi_lite.h"

namespace {

constexpr const char* TAG = "taiji_main";

void on_xz_state(XzLiteState st, const char* text) {
    UiState ui = UiState::Idle;
    switch (st) {
        case XzLiteState::Listening: ui = UiState::WakeDetected; break;
        case XzLiteState::Speaking: ui = UiState::Connected; break;
        case XzLiteState::Activating:
        case XzLiteState::Connecting: ui = UiState::Connecting; break;
        case XzLiteState::Error:
        case XzLiteState::Offline: ui = UiState::Error; break;
        default: ui = UiState::Idle; break;
    }
    ui_round_set_state(ui, text);
}

void on_wake_word(const char* wake_word) {
    ESP_LOGI(TAG, "WakeWord -> Xiaozhi listen (%s)", wake_word ? wake_word : "?");
    xiaozhi_lite_start_listening();
}

void on_vad_change(bool speaking) {
    ui_round_set_vad(speaking);
}

void on_audio_pcm(const int16_t* pcm, size_t samples) {
    xiaozhi_lite_feed_pcm(pcm, samples);
}

void on_tap_connect() {
    ESP_LOGI(TAG, "Tap -> Xiaozhi toggle");
    xiaozhi_lite_toggle();
}

void on_wifi_status(bool up, const char* text) {
    ui_round_set_wifi(up, text);
}

void handle_cli_line(char* line) {
    while (*line == ' ' || *line == '\t') ++line;
    size_t n = std::strlen(line);
    while (n > 0 && (line[n - 1] == '\r' || line[n - 1] == '\n' || line[n - 1] == ' ')) {
        line[--n] = '\0';
    }
    if (n == 0) return;

    if (std::strcmp(line, "show") == 0) {
        ESP_LOGI(TAG, "CLI: ssid='%s' wifi=%d xz=%d ota='%s'",
                 wifi_connect_get_ssid(),
                 wifi_connect_is_up() ? 1 : 0,
                 xiaozhi_lite_is_connected() ? 1 : 0,
                 xiaozhi_lite_get_ota_url());
    } else if (std::strcmp(line, "reboot") == 0) {
        esp_restart();
    } else if (std::strncmp(line, "wifi ", 5) == 0) {
        char* ssid = line + 5;
        char* sp = std::strchr(ssid, ' ');
        const char* pass = "";
        if (sp) {
            *sp = '\0';
            pass = sp + 1;
        }
        esp_err_t err = wifi_connect_save_wifi(ssid, pass);
        ESP_LOGI(TAG, "CLI: saved wifi '%s' (%s)", ssid, esp_err_to_name(err));
    } else if (std::strncmp(line, "ota ", 4) == 0) {
        esp_err_t err = xiaozhi_lite_set_ota_url(line + 4);
        ESP_LOGI(TAG, "CLI: saved ota '%s' (%s)", line + 4, esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "CLI cmds: show | wifi <SSID> [PASS] | ota <http(s)://...> | reboot");
    }
}

void serial_cli_task(void*) {
    char buf[224];
    size_t idx = 0;
    while (true) {
        int c = std::fgetc(stdin);
        if (c == EOF) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (c == '\r' || c == '\n') {
            if (idx > 0) {
                buf[idx] = '\0';
                handle_cli_line(buf);
                idx = 0;
            }
        } else if (idx + 1 < sizeof(buf)) {
            buf[idx++] = static_cast<char>(c);
        }
    }
}

}  // namespace

extern "C" void app_main(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_LOGI(TAG, "Starting lean Taiji Pi S3 (UI + WakeWord + Xiaozhi Lite, speaker muted)");
    ESP_ERROR_CHECK(taiji_board_init());
    ESP_ERROR_CHECK(ui_round_init(on_tap_connect));

    WakeWordCallbacks ww_cbs = {};
    ww_cbs.on_wake_word = on_wake_word;
    ww_cbs.on_vad_change = on_vad_change;
    ww_cbs.on_audio_pcm = on_audio_pcm;
    esp_err_t ww_err = wake_word_engine_init(&ww_cbs, true, false);
    if (ww_err == ESP_OK) {
        char label[48] = {};
        wake_word_engine_get_active_label(label, sizeof(label));
        ui_round_set_wake_label(label);
    } else {
        ui_round_set_wake_label("Chua co model");
    }

    wifi_connect_init(on_wifi_status);
    xiaozhi_lite_init(on_xz_state);
    xTaskCreate(serial_cli_task, "cli", 4096, nullptr, 3, nullptr);
    ESP_LOGI(TAG, "Ready (touch=%s, wake=%s, cli=show|wifi|ota|reboot)",
             taiji_board_touch_ok() ? "OK" : "N/A",
             (ww_err == ESP_OK) ? "OK" : "NO_MODEL");
}

#endif  // !TAIJI_HOST_LINK
