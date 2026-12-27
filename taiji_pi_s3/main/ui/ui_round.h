#pragma once

#include <stdbool.h>
#include "esp_err.h"

enum class UiState {
    Idle,
    WakeDetected,
    Connecting,
    Connected,
    Error,
};

typedef void (*ui_connect_cb_t)(void);

esp_err_t ui_round_init(ui_connect_cb_t on_tap_connect);
void ui_round_set_state(UiState st, const char* status_text);
void ui_round_set_wifi(bool up, const char* text);
void ui_round_set_wake_label(const char* wake_label);
void ui_round_set_vad(bool speaking);
