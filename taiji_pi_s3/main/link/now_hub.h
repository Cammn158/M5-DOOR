#pragma once

#include "esp_err.h"

// ESP-NOW hub: forwards JSON between the Raspberry Pi and the lab devices without interpreting it.
//   Pi -> Taiji:  @send <mac> <seq> <json>
//   Taiji -> Pi:  @dev <mac> <rssi> <json> | @ack <seq> <json> | @fail <seq>
esp_err_t now_hub_init(void);
void now_hub_send_line(const char* args);  // everything after "@send "
