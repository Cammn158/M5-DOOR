// Desk assistant mode: this board is the wake word sensor and the screen of a Raspberry Pi, which
// owns the speakerphone and the Xiaozhi connection. It is also the Pi's ESP-NOW radio.
#include "board_config.h"

#if TAIJI_HOST_LINK

#include <cstdio>

#include "esp_log.h"
#include "host_link.h"
#include "now_hub.h"
#include "taiji_board.h"
#include "ui_assistant.h"
#include "wake_word_engine.h"

namespace {

void on_wake(const char* word) { host_link_send("wake", word); }
void on_tap() { host_link_send("tap", ""); }

void on_mic_query() {
    int peak = 0, rms = 0;
    bool speech = false;
    wake_word_engine_mic_stats(&peak, &rms, &speech);
    char msg[64];
    std::snprintf(msg, sizeof(msg), "peak=%d rms=%d speech=%d", peak, rms, speech ? 1 : 0);
    host_link_send("mic", msg);
}

}  // namespace

extern "C" void app_main(void) {
    ESP_ERROR_CHECK(taiji_board_init());
    ESP_ERROR_CHECK(ui_assistant_init(on_tap));

    WakeWordCallbacks wake_cbs = {};
    wake_cbs.on_wake_word = on_wake;
    char label[48] = "none";
    if (wake_word_engine_init(&wake_cbs, true, false) == ESP_OK) {
        wake_word_engine_get_active_label(label, sizeof(label));
    }

    HostLinkCallbacks link_cbs = {};
    link_cbs.on_state = ui_assistant_set_state;
    link_cbs.on_text = ui_assistant_set_text;
    link_cbs.on_level = ui_assistant_set_level;
    link_cbs.on_send = now_hub_send_line;
    link_cbs.on_mic_query = on_mic_query;
    link_cbs.on_online = ui_assistant_set_host_online;
    ESP_ERROR_CHECK(host_link_init(&link_cbs, label));
    esp_err_t radio = now_hub_init();  // the assistant still works without it
    if (radio != ESP_OK) ESP_LOGE("assistant", "ESP-NOW failed: %s", esp_err_to_name(radio));
    ESP_LOGI("assistant", "Ready (wake=%s, touch=%s)", label, taiji_board_touch_ok() ? "OK" : "N/A");
}

#endif  // TAIJI_HOST_LINK
