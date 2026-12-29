#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <string>

#include "door_service.h"
#include "esp_err.h"

esp_err_t nuc_hub_init(bool start_sync_task);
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
void nuc_hub_request_sync_now(void);
void nuc_hub_release_sync_socket(void);

// Any other request (music, news). It shares the connection of the status sync, because internal RAM has no room for one
// more encrypted connection: keep requests short. GET without a body. Returns the HTTP status, 0 = no answer.
int nuc_hub_request(const char* path, const char* json_body, int timeout_ms, std::string* resp, size_t resp_limit);

// Instant async queue handled by dedicated high-priority nuc_cmd task (never blocked by polling)
esp_err_t nuc_hub_enqueue_desk_unlock(const char* actor);
esp_err_t nuc_hub_enqueue_desk_lock(const char* actor);

// 2-Way Intercom with AtomS3R-Cam outside door via NUC Hub (/ws/intercom)
esp_err_t nuc_hub_intercom_start(void);
void nuc_hub_intercom_stop(void);
bool nuc_hub_intercom_is_active(void);
void nuc_hub_intercom_toggle(void);
