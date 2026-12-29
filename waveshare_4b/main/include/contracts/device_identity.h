#pragma once

// What this device calls itself. core2_panel/ compiles these sources too, with names and sizes of its own.
#if __has_include("device_identity_local.h")
#include "device_identity_local.h"
#endif

#ifndef DEVICE_ACTOR
#define DEVICE_ACTOR "panel_4b"                       // in the access log of the NUC Hub
#define DEVICE_LABEL "Panel 4B"                       // on its own screen
#define DEVICE_AP_SSID "ACLAB-Panel4B-Setup"
#define DEVICE_MCP_NAME "aclab-panel-4b"
#define DEVICE_USER_AGENT "waveshare-4b-panel/2.0.0"  // the rest is for the AI server
#define DEVICE_CHIP "esp32s3"
#define DEVICE_APP "door_waveshare_4b"
#define DEVICE_BOARD "waveshare-s3-touch-lcd-4b"
#endif

#ifndef UI_LCD_W
#define UI_LCD_W 480
#define UI_LCD_H 480
#endif

// Free internal RAM that a new secure connection to the AI server needs
#ifndef RELINK_MIN_FREE_INTERNAL
#define RELINK_MIN_FREE_INTERNAL 50000U
#endif
