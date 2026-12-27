#pragma once

#include "esp_err.h"

// Round-screen UI for the desk assistant: a greeting screen, and a talk screen with a live waveform.
esp_err_t ui_assistant_init(void (*on_tap)(void));

// idle | connecting | listening | thinking | speaking | activate | error
void ui_assistant_set_state(const char* name);
void ui_assistant_set_text(const char* utf8);
void ui_assistant_set_level(int percent);
void ui_assistant_set_host_online(bool online);
