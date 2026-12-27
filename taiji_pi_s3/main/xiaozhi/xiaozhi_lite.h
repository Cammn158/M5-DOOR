#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

enum class XzLiteState {
    Offline,
    Activating,
    Connecting,
    Idle,
    Listening,
    Speaking,
    Error,
};

typedef void (*xz_lite_state_cb_t)(XzLiteState st, const char* text);

esp_err_t xiaozhi_lite_init(xz_lite_state_cb_t cb);
esp_err_t xiaozhi_lite_set_ota_url(const char* url);
const char* xiaozhi_lite_get_ota_url(void);
bool xiaozhi_lite_is_connected(void);
bool xiaozhi_lite_is_listening(void);

// Tap button or wakeword calls this: connects WS if needed and toggles listening.
void xiaozhi_lite_toggle(void);
void xiaozhi_lite_start_listening(void);
void xiaozhi_lite_stop_listening(void);

// Feeds 16kHz mono PCM16 samples from wakeword AFE fetch callback.
void xiaozhi_lite_feed_pcm(const int16_t* pcm, size_t samples);
