#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

inline constexpr size_t PIN_MIN_LEN = 4;
inline constexpr size_t PIN_MAX_LEN = 16;

inline constexpr uint8_t RATE_LIMIT_DEFAULT_ATTEMPTS = 5;
inline constexpr uint16_t RATE_LIMIT_DEFAULT_LOCKOUT_SEC = 300;
inline constexpr uint32_t SESSION_TTL_SEC = 900;

inline constexpr uint32_t RELAY_PULSE_MIN_MS = 1000;
inline constexpr uint32_t RELAY_PULSE_MAX_MS = 10000;
inline constexpr uint32_t RELAY_PULSE_DEFAULT_MS = 3000;

inline constexpr uint32_t BELL_COOLDOWN_MS = 15000;

inline constexpr size_t DOOR_MAX_FACES = 20;
inline constexpr uint32_t FACE_UNLOCK_COOLDOWN_MS = 5000;
inline constexpr float FACE_MIN_CONFIDENCE = 0.58f;

inline constexpr size_t LOG_MAX_ENTRIES = 100;

inline constexpr const char* DEFAULT_AP_SETUP_SSID = "ACLAB-Panel4B-Setup";
inline constexpr const char* DEFAULT_AP_SETUP_PASS = "12345678";
inline constexpr const char* WIFI_PASS_CLEAR_TOKEN = "\x01";
inline constexpr const char* DEFAULT_ADMIN_USER = "admin";
inline constexpr const char* DEFAULT_ADMIN_PASS = "aclab2026";

inline constexpr esp_err_t ERR_PIN_NOT_SET = -0x1001;

struct DaySchedule {
    bool enabled;
    uint16_t open_hhmm;
    uint16_t close_hhmm;
};

struct WifiConfig {
    char sta_ssid[33];
    char sta_pass[65];
    bool sta_enabled;
    char ap_ssid[33];
    char ap_pass[65];
    uint8_t ap_mode;  // 0=Always, 1=SetupOnly, 2=OfflineFallback
};

struct XiaozhiConfig {
    char ota_url[160];
    char ws_url[160];
    char manager_url[160];
    char manager_token[128];
    char agent_id[64];
    char voice_id[64];
    char system_prompt[512];
    uint8_t volume;
    uint8_t brightness;
    bool wake_word_enabled;
    bool aec_enabled;
    uint8_t follow_up_sec;
    uint8_t wake_mode;        // 0=WakeNet9 preset, 1=MultiNet7 custom phrase
    char wake_model[40];      // e.g. "wn9_hiesp", "wn9_nihaoxiaozhi_tts", "wn9_jarvis_tts"
    char wake_phrase[48];     // Custom English phrase for MultiNet7 (e.g. "hey lab")
    uint8_t wake_sensitivity; // 1..100 (default 60)
};

struct EyesConfig {
    uint8_t style;            // 0=Vector, 1=Kawaii, 2=CyberNeon, 3=Minimal, 4=Mecha
    uint32_t bg_color;        // 0xRRGGBB
    uint32_t idle_color;      // 0xRRGGBB
    uint32_t listen_color;    // 0xRRGGBB
    uint32_t speak_color;     // 0xRRGGBB
    uint32_t think_color;     // 0xRRGGBB
    uint16_t eye_w;           // 70..170
    uint16_t eye_h;           // 70..190
    uint8_t eye_radius;       // 4..85
    uint8_t eye_gap;          // 20..120 (gap between inner edges)
    uint8_t glow_level;       // 0..100
    bool blink_enabled;
    bool gaze_enabled;
    bool show_top_bar;
    bool show_subtitle;
    bool show_voice_fx;
    uint16_t idle_return_sec; // 0=never, 5..120
};

struct EyesAmbientConfig {
    bool mood_cycle_enabled;
    bool ambient_audio_enabled;
    uint8_t ambient_sensitivity;  // 1..100, default 55
};

struct RelayConfig {
    int gpio_num;
    uint8_t active_level;
    uint32_t pulse_ms;
};

struct HubConfig {
    bool enabled;
    char url[160];
    char token[64];
};

struct DoorConfig {
    WifiConfig wifi;
    DaySchedule schedule[7];
    bool lockdown;
    RelayConfig relay;
    uint8_t rate_limit_attempts;
    uint16_t rate_limit_lockout_sec;
    bool face_auto_unlock;
    uint16_t face_cooldown_ms;
    float face_min_conf;
    XiaozhiConfig xiaozhi;
    EyesConfig eyes;
    bool pin_configured;
    char pin_hash[65];
    char pin_salt[33];
    char admin_user[32];
    char admin_hash[65];
    char admin_salt[33];
    bool must_change_admin_pass;
};

struct DoorStatus {
    char rtc_iso[32];
    bool allowed_now;
    bool lockdown;
    DaySchedule today;
    bool sta_connected;
    char sta_ip[16];
    char ap_ip[16];
    bool xiaozhi_connected;
    uint8_t xiaozhi_state;
    bool wake_word_active;
    bool cam_online;
    bool face_auto_unlock;
    uint16_t enrolled_faces;
    uint32_t rate_lock_remaining_sec;
    bool must_change_admin_pass;
    bool pin_configured;
    bool latched_open;
    bool latch_mode;
    bool hub_enabled;
    bool hub_online;
    uint8_t iot_online;  // ESP-NOW devices heard recently
};

struct FaceRecord {
    int id;
    char name[32];
    char enrolled_at[24];
};

struct AccessLogEntry {
    char ts[24];
    char actor[32];
    char method[16];
    char result[24];
    char detail[64];
};

enum class DoorUiEvent {
    UnlockOk,
    UnlockDenied,
    DoorbellRung,
    FaceMatched,
    FaceDenied,
};

typedef void (*DoorEventCallback)(DoorUiEvent evt, const char* actor, const char* detail);

// Lifecycle & status
esp_err_t door_service_init(void);
void door_register_event_callback(DoorEventCallback cb);
DoorStatus door_get_status(void);
esp_err_t door_config_peek_relay(int* out_gpio, uint8_t* out_active_level);

// Auth & access control
esp_err_t door_unlock_with_pin(const char* pin, const char* client_ip, uint32_t* out_lockout_sec);
esp_err_t door_lock_with_pin(const char* pin, const char* client_ip, uint32_t* out_lockout_sec);
esp_err_t door_desk_unlock(const char* actor);
esp_err_t door_desk_unlock_async(const char* actor);
esp_err_t door_desk_lock_async(const char* actor);
esp_err_t door_admin_override_unlock(const char* admin_user);
esp_err_t door_lock_now(const char* actor, const char* reason);
bool door_is_latched_open(void);
bool door_get_latch_mode(void);
esp_err_t door_set_latch_mode(bool enabled);
void door_tick_schedule_latch(void);
esp_err_t door_ring_bell(const char* source, const char* message);
void door_set_quiet_mode(bool quiet);
bool door_is_quiet_mode(void);

// Admin authentication
esp_err_t door_admin_login(const char* user,
                           const char* pass,
                           const char* client_ip,
                           char* out_sid,
                           size_t sid_len,
                           uint32_t* out_lockout_sec,
                           bool* out_must_change_pass);
bool door_admin_validate_session(const char* cookie_header);
void door_admin_logout(const char* cookie_header);

// Configuration getters/setters (NVS persisted)
esp_err_t door_get_wifi_config(WifiConfig* out);
esp_err_t door_set_wifi_config(const WifiConfig* in);
esp_err_t door_get_schedule(DaySchedule out_days[7], bool* out_lockdown);
esp_err_t door_set_schedule(const DaySchedule in_days[7], bool lockdown);
esp_err_t door_get_relay_config(RelayConfig* out);
esp_err_t door_set_relay_config(const RelayConfig* in);
esp_err_t door_get_hub_config(HubConfig* out);
esp_err_t door_set_hub_config(const HubConfig* in);
esp_err_t door_get_xiaozhi_config(XiaozhiConfig* out);
esp_err_t door_set_xiaozhi_config(const XiaozhiConfig* in);
void door_get_display_audio(uint8_t* out_brightness, uint8_t* out_volume);
esp_err_t door_set_display_audio(int brightness, int volume);
void door_get_default_eyes_config(EyesConfig* out);
esp_err_t door_get_eyes_config(EyesConfig* out);
esp_err_t door_set_eyes_config(const EyesConfig* in);
void door_get_default_eyes_ambient_config(EyesAmbientConfig* out);
esp_err_t door_get_eyes_ambient_config(EyesAmbientConfig* out);
esp_err_t door_set_eyes_ambient_config(const EyesAmbientConfig* in);
esp_err_t door_set_member_pin(const char* new_pin);
esp_err_t door_set_admin_password(const char* new_pass);
esp_err_t door_set_rate_limit(uint8_t max_attempts, uint16_t lockout_sec);
esp_err_t door_face_set_auto_unlock(bool enabled);
esp_err_t door_face_set_min_conf(float min_conf);
float door_face_get_min_conf(void);

// Face management stubs (Waveshare 4B syncs with Atom via NUC Hub)
esp_err_t door_face_enroll(const char* name, int* out_id);
esp_err_t door_face_delete(int id);
esp_err_t door_face_list(FaceRecord* out_list, size_t max_items, size_t* out_count, bool* out_cam_online, bool* out_auto_unlock);
esp_err_t door_face_process_uart_line(const char* json_line);
esp_err_t door_face_set_cam_rotation(int deg);
int door_face_get_cam_rotation(void);
esp_err_t door_face_set_any_face_unlock(bool enabled);
bool door_face_get_any_face_unlock(void);
esp_err_t door_face_set_preview(bool enabled, const char* label);
esp_err_t door_face_get_preview_jpeg(uint8_t* out_buf, size_t max_len, size_t* out_len);

// Logs & Backup/Restore/Reset
size_t door_logs_get(AccessLogEntry* out_entries, size_t max_entries);
size_t door_logs_get_recent(AccessLogEntry* out_entries, size_t max_entries);
esp_err_t door_logs_export_csv(char* out_buf, size_t buf_size, size_t* out_len);
esp_err_t door_logs_clear(void);
esp_err_t door_backup_export_json(char* out_buf, size_t buf_size, size_t* out_len);
esp_err_t door_backup_import_json(const char* json_str);
esp_err_t door_reset_admin_and_wifi(void);
esp_err_t door_factory_reset(void);
