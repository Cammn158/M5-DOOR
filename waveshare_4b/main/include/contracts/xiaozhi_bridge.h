#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "door_service.h"
#include "esp_err.h"

// Hard Security Invariant:
// Files in main/xiaozhi/ MUST NEVER include any header from main/lab_door/,
// relay_controller.h, face_access.h, or driver/gpio.h for door/relay pins.

enum class XiaozhiState {
    Idle = 0,
    Listening = 1,
    Thinking = 2,
    Speaking = 3,
    Error = 4,
};

enum class XiaozhiEmotion {
    Neutral = 0,
    Happy,
    Laughing,
    Loving,
    Winking,
    Surprised,
    Thinking,
    Sad,
    Angry,
    Sleepy,
    Confused,
    Cool,
};

struct XiaozhiReadOnlyCallbacks {
    DoorStatus (*get_status)(void);
    void (*get_week_schedule)(DaySchedule out_days[7], bool* out_lockdown);
    esp_err_t (*ring_doorbell)(const char* message);
    esp_err_t (*set_voice)(const char* voice_id);
    void (*on_state_change)(XiaozhiState state, const char* subtitle);
    void (*on_emotion_change)(XiaozhiEmotion emotion);
};

esp_err_t xiaozhi_bridge_init(const XiaozhiReadOnlyCallbacks* cbs);
XiaozhiState xiaozhi_get_state(void);
bool xiaozhi_is_connected(void);
bool xiaozhi_is_wake_word_active(void);

// Touch / button controls:
// - If Speaking: barge-in stops playback immediately.
// - If Idle: tap or hold starts Listening (mode="auto" or "manual").
// - If Listening: tap stops listening.
void xiaozhi_on_touch_press(void);
void xiaozhi_on_touch_release(void);
void xiaozhi_toggle_chat(void);

esp_err_t xiaozhi_sync_agent_settings(const char* manager_url,
                                      const char* token,
                                      const char* agent_id,
                                      const char* voice_id,
                                      const char* system_prompt);

esp_err_t xiaozhi_apply_runtime_config(const char* ota_url,
                                       const char* ws_url,
                                       uint8_t volume,
                                       uint8_t brightness,
                                       bool wake_word_enabled,
                                       bool aec_enabled,
                                       uint8_t follow_up_sec);

XiaozhiEmotion xiaozhi_parse_emotion(const char* name);
