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
    Connecting = 5,
    FollowUp = 6,
};

// Real state of the always-on socket to the AI server (not just "configured").
enum class XiaozhiLink {
    Offline = 0,
    Connecting = 1,
    Online = 2,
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

struct XiaozhiPanelState {
    uint8_t volume;
    uint8_t brightness;
    bool focus_active;
    uint32_t focus_remaining_sec;
    bool night_mode_active;
    uint8_t battery_percent;
    bool usb_powered;
    uint8_t eyes_style;
    bool latch_mode;
    bool latched_open;
};

struct XiaozhiReadOnlyCallbacks {
    DoorStatus (*get_status)(void);
    void (*get_week_schedule)(DaySchedule out_days[7], bool* out_lockdown);
    esp_err_t (*ring_doorbell)(const char* message);
    esp_err_t (*unlock_door)(const char* actor);
    esp_err_t (*lock_door)(const char* actor);
    esp_err_t (*set_door_latch)(bool enabled);
    void (*get_panel_state)(XiaozhiPanelState* out);
    esp_err_t (*set_audio_display)(int volume, int brightness);
    esp_err_t (*adjust_audio_display)(int volume_delta, int brightness_delta, uint8_t* out_vol, uint8_t* out_bright);
    esp_err_t (*switch_screen)(const char* screen_name);
    esp_err_t (*set_focus_mode)(bool enabled, uint32_t duration_sec);
    esp_err_t (*set_eyes_expression)(XiaozhiEmotion emotion, int style, uint32_t duration_ms);
    bool (*list_devices)(char* out_json, size_t out_len);
    bool (*control_device)(const char* args_json, char* out_json, size_t out_len);
    size_t (*get_recent_logs)(AccessLogEntry* out_entries, size_t max_entries);
    void (*on_state_change)(XiaozhiState state, const char* subtitle);
    void (*on_emotion_change)(XiaozhiEmotion emotion);
    void (*on_tool_activity)(const char* tool_name, bool active);
    bool (*is_sta_connected)(void);
    void (*on_prepare_network)(void);
};

struct XiaozhiDeviceInfo {
    char device_mac[24];
    char client_id[40];
    char activation_code[16];
    char activation_message[128];
    bool connected;
};

esp_err_t xiaozhi_bridge_init(const XiaozhiReadOnlyCallbacks* cbs);
XiaozhiState xiaozhi_get_state(void);
bool xiaozhi_is_connected(void);  // configured and activated; see xiaozhi_get_link for the socket
XiaozhiLink xiaozhi_get_link(void);
bool xiaozhi_is_session_busy(void);
bool xiaozhi_is_closing_turn(void);
bool xiaozhi_is_wake_word_active(void);
void xiaozhi_get_device_info(XiaozhiDeviceInfo* out);
void xiaozhi_trigger_reconnect(void);

// Touch / button controls:
// - If Speaking: barge-in stops playback immediately.
// - If Idle: tap or hold starts Listening (mode="auto" or "manual").
// - If Listening: tap stops listening.
void xiaozhi_on_touch_press(void);
void xiaozhi_on_touch_release(void);
void xiaozhi_toggle_chat(void);
void xiaozhi_cancel_turn(void);
uint32_t xiaozhi_get_followup_remaining_ms(uint32_t* out_total_ms);

esp_err_t xiaozhi_apply_runtime_config(const char* ota_url,
                                       const char* ws_url,
                                       uint8_t volume,
                                       uint8_t brightness,
                                       bool wake_word_enabled,
                                       bool aec_enabled,
                                       uint8_t follow_up_sec);

esp_err_t xiaozhi_apply_wake_config(bool wake_word_enabled,
                                    bool aec_enabled,
                                    uint8_t wake_mode,
                                    const char* wake_model,
                                    const char* wake_phrase,
                                    uint8_t wake_sensitivity);

void xiaozhi_get_active_wake_label(char* out, size_t len);
void xiaozhi_set_mic_paused(bool paused);
void xiaozhi_set_focus_mode(bool enabled);
// Hands-free: while idle, someone talking near the panel starts a turn without wake word or touch.
void xiaozhi_set_hands_free(bool enabled);
bool xiaozhi_get_hands_free(void);
// Then such a turn only counts when it calls the panel by name or is a plain command (see assist_bridge.h).
void xiaozhi_set_name_required(bool required);
bool xiaozhi_get_name_required(void);
bool xiaozhi_is_hands_free_live(void);  // enabled, and nothing (meeting mode, intercom, lost link) blocks it

XiaozhiEmotion xiaozhi_parse_emotion(const char* name);
