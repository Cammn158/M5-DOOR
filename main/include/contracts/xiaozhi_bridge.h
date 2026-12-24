#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "door_service.h"
#include "esp_err.h"

// Hard Security Invariant:
// Files in main/xiaozhi/ MUST NEVER include any header from main/lab_door/,
// relay_controller.h, face_access.h, or driver/gpio.h for door/relay pins,
// and MUST NEVER reference GPIO_NUM_32, board_relay, board_cam_uart,
// face_access, atoms3r, open_door, unlock, or relay.

enum class XiaozhiState {
    Idle = 0,
    Listening = 1,
    Speaking = 2,
    Error = 3,
};

struct XiaozhiReadOnlyCallbacks {
    DoorStatus (*get_status)(void);
    void (*get_week_schedule)(DaySchedule out_days[7], bool* out_lockdown);
    esp_err_t (*ring_doorbell)(const char* message);
    void (*on_state_change)(XiaozhiState state, const char* subtitle);
};

esp_err_t xiaozhi_bridge_init(const XiaozhiReadOnlyCallbacks* cbs);
XiaozhiState xiaozhi_get_state(void);
bool xiaozhi_is_connected(void);

// Touch-and-Hold behavior:
// - If Speaking, barge-in stops playback.
// - Hold >= 150ms plays ChimeType::TouchHold locally and starts Listening if WS connected
//   (or shows offline notice if disconnected).
// - Brief tap < 150ms does not stick mic open.
void xiaozhi_on_touch_press(void);
void xiaozhi_on_touch_release(void);

esp_err_t xiaozhi_sync_agent_settings(const char* manager_url,
                                      const char* token,
                                      const char* agent_id,
                                      const char* voice_id,
                                      const char* system_prompt);

esp_err_t xiaozhi_apply_runtime_config(const char* ota_url,
                                       const char* ws_url,
                                       uint8_t volume,
                                       uint8_t brightness);
