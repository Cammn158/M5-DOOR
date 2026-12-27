#pragma once

#include <cstddef>

#include "esp_err.h"

// ESP-NOW hub: finds lab devices (lights, fans, sockets, sensors...) and controls them by name.
// The frames are described in shared/lab_now.h; m5_light/ is a complete example of a device.
// A device only has to announce itself: nothing needs to be configured here. The radio can report
// and receive device states, nothing else: no frame can operate the door.
esp_err_t now_hub_init(void);  // after Wi-Fi has started

size_t now_hub_online_count(void);

// Writes {"ok":true,"devices":[{"name","kind","online","state":{...}}]}.
bool now_hub_list(char* out, size_t out_len);

// args_json: {"device":"đèn lab", "on":true, "brightness":1..100, "color":"đỏ", "field":"speed", "value":2}
// Everything but "device" is optional; "field"/"value" set any entry of the state the device announces.
// Blocks up to about half a second until the device confirms. Writes a JSON result; returns success.
bool now_hub_control(const char* args_json, char* out, size_t out_len);
