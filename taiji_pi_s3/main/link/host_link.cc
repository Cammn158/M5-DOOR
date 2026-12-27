#include "host_link.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace {

constexpr const char* TAG = "host_link";
constexpr int64_t OFFLINE_AFTER_US = 10LL * 1000 * 1000;
constexpr size_t LINE_MAX_BYTES = 512;

HostLinkCallbacks s_cbs = {};
char s_wake_label[48] = {};

void handle_line(char* line) {
    if (line[0] != '@') return;
    char* arg = std::strchr(line, ' ');
    if (arg) {
        *arg++ = '\0';
    } else {
        arg = line + std::strlen(line);
    }
    const char* cmd = line + 1;
    if (std::strcmp(cmd, "level") == 0) {
        s_cbs.on_level(std::atoi(arg));
    } else if (std::strcmp(cmd, "text") == 0) {
        s_cbs.on_text(arg);
    } else if (std::strcmp(cmd, "state") == 0) {
        s_cbs.on_state(arg);
    } else if (std::strcmp(cmd, "hello") == 0) {
        host_link_send("ready", s_wake_label);
    } else if (std::strcmp(cmd, "send") == 0) {
        s_cbs.on_send(arg);
    } else if (std::strcmp(cmd, "mic") == 0) {
        s_cbs.on_mic_query();
    }
}

void rx_task(void*) {
    static char line[LINE_MAX_BYTES];
    static uint8_t chunk[128];
    size_t len = 0;
    bool overflow = false;
    bool online = false;
    int64_t last_rx = 0;
    while (true) {
        int n = usb_serial_jtag_read_bytes(chunk, sizeof(chunk), pdMS_TO_TICKS(200));
        for (int i = 0; i < n; ++i) {
            char c = static_cast<char>(chunk[i]);
            if (c == '\n' || c == '\r') {
                if (len > 0 && !overflow) {
                    line[len] = '\0';
                    if (line[0] == '@') {
                        last_rx = esp_timer_get_time();
                        if (!online) {
                            online = true;
                            s_cbs.on_online(true);
                        }
                    }
                    handle_line(line);
                }
                len = 0;
                overflow = false;
            } else if (len + 1 < sizeof(line)) {
                line[len++] = c;
            } else {
                overflow = true;
            }
        }
        if (online && esp_timer_get_time() - last_rx > OFFLINE_AFTER_US) {
            online = false;
            s_cbs.on_online(false);
        }
    }
}

}  // namespace

esp_err_t host_link_init(const HostLinkCallbacks* cbs, const char* wake_label) {
    s_cbs = *cbs;
    std::snprintf(s_wake_label, sizeof(s_wake_label), "%s", wake_label);

    // The driver gives us a real RX buffer; the default console only has the 64-byte USB FIFO.
    usb_serial_jtag_driver_config_t cfg = {};
    cfg.tx_buffer_size = 2048;
    cfg.rx_buffer_size = 2048;
    esp_err_t err = usb_serial_jtag_driver_install(&cfg);
    if (err != ESP_OK) return err;
    usb_serial_jtag_vfs_use_driver();

    if (xTaskCreate(rx_task, "host_rx", 4096, nullptr, 5, nullptr) != pdPASS) return ESP_ERR_NO_MEM;
    host_link_send("ready", s_wake_label);
    ESP_LOGI(TAG, "USB link up");
    return ESP_OK;
}

void host_link_send(const char* event, const char* arg) {
    char msg[320];
    // Leading newline: never get glued to the tail of a partially written log line.
    int n = std::snprintf(msg, sizeof(msg), "\n@%s %s\n", event, arg ? arg : "");
    if (n >= static_cast<int>(sizeof(msg))) return;  // cannot happen with ESP-NOW sized payloads
    if (n > 0) usb_serial_jtag_write_bytes(msg, n, pdMS_TO_TICKS(50));
}
