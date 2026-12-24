#pragma once

#include <stdbool.h>
#include <stdint.h>

#if __has_include("contracts/door_service.h")
#include "contracts/door_service.h"
#else
#include "door_service.h"
#endif

esp_err_t nuc_hub_init(bool start_sync_task = true);
void nuc_hub_deinit(void);

bool nuc_hub_is_enabled(void);
bool nuc_hub_is_online(void);
bool nuc_hub_is_atom_online(void);
uint16_t nuc_hub_get_enrolled_faces(void);

esp_err_t nuc_hub_get_config(HubConfig* out);
esp_err_t nuc_hub_set_config(const HubConfig* in);

esp_err_t nuc_hub_unlock(const char* actor, uint32_t pulse_ms);
esp_err_t nuc_hub_lock(void);
esp_err_t nuc_hub_push_schedule(const DaySchedule days[7], bool lockdown);
esp_err_t nuc_hub_push_relay(const RelayConfig* cfg);
esp_err_t nuc_hub_sync_once(void);
esp_err_t nuc_hub_enqueue_desk_unlock(const char* actor);
