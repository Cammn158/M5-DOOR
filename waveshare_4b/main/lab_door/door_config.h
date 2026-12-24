#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if __has_include("contracts/door_service.h")
#include "contracts/door_service.h"
#else
#include "door_service.h"
#endif

// Internal config helpers shared within main/lab_door/
esp_err_t door_config_snapshot(DoorConfig* out_cfg);
void door_config_emit_event(DoorUiEvent evt, const char* actor, const char* detail);
void door_config_sync_schedule_from_hub(const DaySchedule days[7], bool lockdown);
