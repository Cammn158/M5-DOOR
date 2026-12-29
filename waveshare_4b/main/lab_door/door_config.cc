#include "door_config.h"

#include <cctype>
#include <cstdio>
#include <cstring>

#include "access_logger.h"
#include "cJSON.h"
#include "door_auth.h"
#include "door_schedule.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "face_access.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nuc_hub_client.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "relay_controller.h"

#if __has_include("contracts/board_hal.h")
#include "contracts/board_hal.h"
#else
#include "board_hal.h"
#endif

#if __has_include("driver/gpio.h")
#include "driver/gpio.h"
#endif

namespace {

constexpr const char* TAG = "door_config";
constexpr const char* NVS_NS_CFG = "door_cfg";
constexpr const char* NVS_KEY_CFG = "cfg_v1";
constexpr const char* NVS_KEY_LATCH = "latch_v1";
constexpr const char* NVS_KEY_EYES_AMB = "eyes_amb";
constexpr uint32_t DOOR_CFG_MAGIC = 0x444F4F52U;  // "DOOR"
constexpr uint32_t DOOR_CFG_VERSION = 3;

constexpr int DEFAULT_RELAY_GPIO = -1;
constexpr uint8_t DEFAULT_RELAY_ACTIVE_LEVEL = 1;
constexpr size_t FIRST_PASS_LEN = 10;
constexpr const char* DEFAULT_XIAOZHI_BASE = "https://aclab-3.tail700392.ts.net";

struct PersistedDoorConfig {
    uint32_t magic;
    uint32_t version;
    DoorConfig cfg;
};

struct PersistedEyesAmbient {
    uint8_t version;
    uint8_t mood_cycle_enabled;
    uint8_t ambient_audio_enabled;
    uint8_t ambient_sensitivity;
};

SemaphoreHandle_t s_cfg_mutex = nullptr;
DoorConfig s_cfg{};
bool s_cfg_loaded = false;
bool s_latch_mode = false;
EyesAmbientConfig s_eyes_amb{true, true, 55};
DoorEventCallback s_event_cb = nullptr;

bool s_bell_rung_once = false;
int64_t s_last_bell_ms = 0;
volatile bool s_quiet_mode = false;

void ensure_mutex(void) {
    if (!s_cfg_mutex) {
        s_cfg_mutex = xSemaphoreCreateMutex();
    }
}

void copy_trunc(char* dst, size_t dst_size, const char* src) {
    if (!dst || dst_size == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    std::snprintf(dst, dst_size, "%s", src);
}

bool is_valid_output_gpio(int gpio_num) {
    if (gpio_num < 0 || gpio_num >= 49) {
        return false;
    }
#ifdef GPIO_IS_VALID_OUTPUT_GPIO
    return GPIO_IS_VALID_OUTPUT_GPIO(static_cast<gpio_num_t>(gpio_num));
#else
    return true;
#endif
}

bool is_masked_or_empty(const char* s) {
    return (s == nullptr) || (s[0] == '\0') || (std::strcmp(s, "***") == 0);
}

bool is_valid_hex(const char* s, size_t expected_len) {
    if (!s || std::strlen(s) != expected_len) {
        return false;
    }
    for (size_t i = 0; i < expected_len; ++i) {
        if (!std::isxdigit(static_cast<unsigned char>(s[i]))) {
            return false;
        }
    }
    return true;
}

esp_err_t ensure_nvs_ready(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        esp_err_t erase_err = nvs_flash_erase();
        if (erase_err != ESP_OK) {
            return erase_err;
        }
        err = nvs_flash_init();
    }
    return err;
}

void init_wifi_defaults(WifiConfig& wifi) {
    std::memset(&wifi, 0, sizeof(wifi));
    wifi.sta_enabled = false;
    copy_trunc(wifi.ap_ssid, sizeof(wifi.ap_ssid), DEFAULT_AP_SETUP_SSID);
    door_auth_random_password(wifi.ap_pass, FIRST_PASS_LEN + 1);
    wifi.ap_mode = 2;  // OfflineFallback
}

constexpr const char* DEFAULT_WAKE_MODEL = "wn9_hiesp";
constexpr const char* DEFAULT_WAKE_PHRASE = "hey lab";
constexpr uint8_t DEFAULT_WAKE_SENSITIVITY = 60;

uint16_t clamp_u16(int v, uint16_t lo, uint16_t hi) {
    if (v < static_cast<int>(lo)) return lo;
    if (v > static_cast<int>(hi)) return hi;
    return static_cast<uint16_t>(v);
}

uint8_t clamp_u8(int v, uint8_t lo, uint8_t hi) {
    if (v < static_cast<int>(lo)) return lo;
    if (v > static_cast<int>(hi)) return hi;
    return static_cast<uint8_t>(v);
}

void sanitize_wake_phrase(char* phrase, size_t size) {
    if (!phrase || size == 0) return;
    char tmp[48]{};
    size_t out = 0;
    bool prev_space = true;
    for (size_t i = 0; phrase[i] != '\0' && out + 1 < sizeof(tmp) && out + 1 < size; ++i) {
        unsigned char c = static_cast<unsigned char>(phrase[i]);
        if (std::isalpha(c)) {
            tmp[out++] = static_cast<char>(std::tolower(c));
            prev_space = false;
        } else if (c == ' ' && !prev_space) {
            tmp[out++] = ' ';
            prev_space = true;
        }
    }
    while (out > 0 && tmp[out - 1] == ' ') {
        --out;
    }
    tmp[out] = '\0';
    if (out == 0) {
        copy_trunc(phrase, size, DEFAULT_WAKE_PHRASE);
    } else {
        copy_trunc(phrase, size, tmp);
    }
}

void sanitize_eyes_config(EyesConfig& e) {
    if (e.style > 6) {
        e.style = 5;
    }
    e.bg_color &= 0xFFFFFFU;
    e.idle_color &= 0xFFFFFFU;
    e.listen_color &= 0xFFFFFFU;
    e.speak_color &= 0xFFFFFFU;
    e.think_color &= 0xFFFFFFU;
    e.eye_w = clamp_u16(e.eye_w, 70, 170);
    e.eye_h = clamp_u16(e.eye_h, 70, 190);
    e.eye_radius = clamp_u8(e.eye_radius, 4, 85);
    e.eye_gap = clamp_u8(e.eye_gap, 20, 120);
    e.glow_level = clamp_u8(e.glow_level, 0, 100);
    if (e.idle_return_sec != 0) {
        e.idle_return_sec = clamp_u16(e.idle_return_sec, 5, 120);
    }
}

bool parse_json_color(cJSON* obj, const char* key, uint32_t* out) {
    cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!item || !out) return false;
    if (cJSON_IsNumber(item)) {
        *out = static_cast<uint32_t>(item->valuedouble) & 0xFFFFFFU;
        return true;
    }
    if (cJSON_IsString(item) && item->valuestring) {
        const char* s = item->valuestring;
        if (s[0] == '#') {
            ++s;
        } else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
            s += 2;
        }
        if (is_valid_hex(s, 6)) {
            unsigned long val = 0;
            if (std::sscanf(s, "%lx", &val) == 1) {
                *out = static_cast<uint32_t>(val) & 0xFFFFFFU;
                return true;
            }
        }
    }
    return false;
}

void init_defaults(DoorConfig& cfg) {
    std::memset(&cfg, 0, sizeof(cfg));
    init_wifi_defaults(cfg.wifi);
    door_schedule_set_defaults(cfg.schedule);
    cfg.lockdown = false;

    cfg.relay.gpio_num = DEFAULT_RELAY_GPIO;
    cfg.relay.active_level = DEFAULT_RELAY_ACTIVE_LEVEL;
    cfg.relay.pulse_ms = RELAY_PULSE_DEFAULT_MS;

    cfg.rate_limit_attempts = RATE_LIMIT_DEFAULT_ATTEMPTS;
    cfg.rate_limit_lockout_sec = RATE_LIMIT_DEFAULT_LOCKOUT_SEC;

    cfg.face_auto_unlock = true;
    cfg.face_cooldown_ms = FACE_UNLOCK_COOLDOWN_MS;
    cfg.face_min_conf = FACE_MIN_CONFIDENCE;

    std::snprintf(cfg.xiaozhi.ota_url,
                  sizeof(cfg.xiaozhi.ota_url),
                  "%s/xiaozhi/ota/",
                  DEFAULT_XIAOZHI_BASE);
    std::snprintf(cfg.xiaozhi.ws_url,
                  sizeof(cfg.xiaozhi.ws_url),
                  "wss://aclab-3.tail700392.ts.net/xiaozhi/v1/");
    copy_trunc(cfg.xiaozhi.manager_url, sizeof(cfg.xiaozhi.manager_url), DEFAULT_XIAOZHI_BASE);
    cfg.xiaozhi.volume = 100;
    cfg.xiaozhi.brightness = 90;
    cfg.xiaozhi.wake_word_enabled = true;
    cfg.xiaozhi.aec_enabled = true;
    cfg.xiaozhi.follow_up_sec = 8;
    cfg.xiaozhi.wake_mode = 0;
    copy_trunc(cfg.xiaozhi.wake_model, sizeof(cfg.xiaozhi.wake_model), DEFAULT_WAKE_MODEL);
    copy_trunc(cfg.xiaozhi.wake_phrase, sizeof(cfg.xiaozhi.wake_phrase), DEFAULT_WAKE_PHRASE);
    cfg.xiaozhi.wake_sensitivity = DEFAULT_WAKE_SENSITIVITY;

    door_get_default_eyes_config(&cfg.eyes);

    cfg.pin_configured = false;
    cfg.pin_hash[0] = '\0';
    cfg.pin_salt[0] = '\0';

    copy_trunc(cfg.admin_user, sizeof(cfg.admin_user), DEFAULT_ADMIN_USER);
    // The first admin password is the hotspot password, which the QR screen shows.
    door_auth_hash_secret(cfg.wifi.ap_pass, cfg.admin_salt, cfg.admin_hash);
    cfg.must_change_admin_pass = true;
}

esp_err_t save_cfg_to_nvs_locked(const DoorConfig& cfg) {
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS_CFG, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    PersistedDoorConfig blob{};
    blob.magic = DOOR_CFG_MAGIC;
    blob.version = DOOR_CFG_VERSION;
    blob.cfg = cfg;
    err = nvs_set_blob(h, NVS_KEY_CFG, &blob, sizeof(blob));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

esp_err_t load_cfg_from_nvs(DoorConfig* out_cfg) {
    if (!out_cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS_CFG, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return err;
    }
    PersistedDoorConfig blob{};
    size_t len = sizeof(blob);
    err = nvs_get_blob(h, NVS_KEY_CFG, &blob, &len);
    nvs_close(h);
    if (err != ESP_OK || len != sizeof(blob) || blob.magic != DOOR_CFG_MAGIC ||
        blob.version != DOOR_CFG_VERSION) {
        return ESP_ERR_NOT_FOUND;
    }
    *out_cfg = blob.cfg;
    return ESP_OK;
}

void sanitize_loaded_cfg(DoorConfig& cfg) {
    cfg.relay.pulse_ms = relay_clamp_pulse_ms(cfg.relay.pulse_ms);
    if (cfg.relay.active_level > 1) {
        cfg.relay.active_level = DEFAULT_RELAY_ACTIVE_LEVEL;
    }
    if (!is_valid_output_gpio(cfg.relay.gpio_num)) {
        cfg.relay.gpio_num = DEFAULT_RELAY_GPIO;
    }
    if (cfg.wifi.ap_mode > 2) {
        cfg.wifi.ap_mode = 2;
    }
    if (cfg.rate_limit_attempts == 0) {
        cfg.rate_limit_attempts = RATE_LIMIT_DEFAULT_ATTEMPTS;
    }
    if (cfg.rate_limit_lockout_sec == 0) {
        cfg.rate_limit_lockout_sec = RATE_LIMIT_DEFAULT_LOCKOUT_SEC;
    }
    if (cfg.face_cooldown_ms == 0) {
        cfg.face_cooldown_ms = FACE_UNLOCK_COOLDOWN_MS;
    }
    if (cfg.face_min_conf < 0.1f || cfg.face_min_conf > 1.0f) {
        cfg.face_min_conf = FACE_MIN_CONFIDENCE;
    }
    if (cfg.xiaozhi.volume > 100) {
        cfg.xiaozhi.volume = 100;
    }
    if (cfg.xiaozhi.brightness > 100) {
        cfg.xiaozhi.brightness = 100;
    }
    if (cfg.xiaozhi.follow_up_sec > 30) {
        cfg.xiaozhi.follow_up_sec = 30;
    }
    if (cfg.xiaozhi.wake_mode > 1) {
        cfg.xiaozhi.wake_mode = 0;
    }
    if (cfg.xiaozhi.wake_model[0] == '\0') {
        copy_trunc(cfg.xiaozhi.wake_model, sizeof(cfg.xiaozhi.wake_model), DEFAULT_WAKE_MODEL);
    }
    sanitize_wake_phrase(cfg.xiaozhi.wake_phrase, sizeof(cfg.xiaozhi.wake_phrase));
    if (cfg.xiaozhi.wake_sensitivity == 0) {
        cfg.xiaozhi.wake_sensitivity = DEFAULT_WAKE_SENSITIVITY;
    } else if (cfg.xiaozhi.wake_sensitivity > 100) {
        cfg.xiaozhi.wake_sensitivity = 100;
    }
    if (cfg.eyes.eye_w == 0 || cfg.eyes.eye_h == 0) {
        door_get_default_eyes_config(&cfg.eyes);
    } else {
        sanitize_eyes_config(cfg.eyes);
    }
    if (cfg.admin_user[0] == '\0' || cfg.admin_hash[0] == '\0' || cfg.admin_salt[0] == '\0') {
        copy_trunc(cfg.admin_user, sizeof(cfg.admin_user), DEFAULT_ADMIN_USER);
        if (cfg.wifi.ap_pass[0] == '\0') door_auth_random_password(cfg.wifi.ap_pass, FIRST_PASS_LEN + 1);
        door_auth_hash_secret(cfg.wifi.ap_pass, cfg.admin_salt, cfg.admin_hash);
        cfg.must_change_admin_pass = true;
    }
}

void copy_json_str_if_present(cJSON* obj, const char* key, char* dst, size_t dst_size) {
    cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(item) && item->valuestring != nullptr) {
        copy_trunc(dst, dst_size, item->valuestring);
    }
}

void copy_json_secret_if_unmasked(cJSON* obj, const char* key, char* dst, size_t dst_size) {
    cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(item) && !is_masked_or_empty(item->valuestring)) {
        copy_trunc(dst, dst_size, item->valuestring);
    }
}

}  // namespace

esp_err_t door_config_snapshot(DoorConfig* out_cfg) {
    if (!out_cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (!s_cfg_loaded) {
        xSemaphoreGive(s_cfg_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    *out_cfg = s_cfg;
    xSemaphoreGive(s_cfg_mutex);
    return ESP_OK;
}

void door_config_emit_event(DoorUiEvent evt, const char* actor, const char* detail) {
    ensure_mutex();
    DoorEventCallback cb = nullptr;
    if (s_cfg_mutex) {
        xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
        cb = s_event_cb;
        xSemaphoreGive(s_cfg_mutex);
    } else {
        cb = s_event_cb;
    }
    if (cb) {
        cb(evt, actor ? actor : "", detail ? detail : "");
    }
}

esp_err_t door_config_peek_relay(int* out_gpio, uint8_t* out_active_level) {
    if (!out_gpio || !out_active_level) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_gpio = DEFAULT_RELAY_GPIO;
    *out_active_level = DEFAULT_RELAY_ACTIVE_LEVEL;

    esp_err_t nvs_err = ensure_nvs_ready();
    if (nvs_err != ESP_OK) {
        ESP_LOGW(TAG, "NVS init in peek_relay failed (%d), using defaults", nvs_err);
        return ESP_OK;
    }

    DoorConfig tmp{};
    if (load_cfg_from_nvs(&tmp) == ESP_OK) {
        if (is_valid_output_gpio(tmp.relay.gpio_num)) {
            *out_gpio = tmp.relay.gpio_num;
        }
        *out_active_level = (tmp.relay.active_level <= 1) ? tmp.relay.active_level : 1;
    }
    return ESP_OK;
}

esp_err_t door_service_init(void) {
    esp_err_t err = ensure_nvs_ready();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %d", err);
        return err;
    }

    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (load_cfg_from_nvs(&s_cfg) != ESP_OK) {
        ESP_LOGI(TAG, "Initializing default DoorConfig");
        init_defaults(s_cfg);
        save_cfg_to_nvs_locked(s_cfg);
    } else {
        sanitize_loaded_cfg(s_cfg);
    }
    s_cfg_loaded = true;
    s_latch_mode = false;
    door_get_default_eyes_ambient_config(&s_eyes_amb);
    {
        nvs_handle_t lh = 0;
        if (nvs_open(NVS_NS_CFG, NVS_READONLY, &lh) == ESP_OK) {
            uint8_t lv = 0;
            size_t llen = sizeof(lv);
            if (nvs_get_blob(lh, NVS_KEY_LATCH, &lv, &llen) == ESP_OK && llen == sizeof(lv)) {
                s_latch_mode = (lv != 0);
            }
            PersistedEyesAmbient amb{};
            size_t alen = sizeof(amb);
            if (nvs_get_blob(lh, NVS_KEY_EYES_AMB, &amb, &alen) == ESP_OK &&
                alen == sizeof(amb) && amb.version == 1U) {
                s_eyes_amb.mood_cycle_enabled = (amb.mood_cycle_enabled != 0);
                s_eyes_amb.ambient_audio_enabled = (amb.ambient_audio_enabled != 0);
                uint8_t sens = amb.ambient_sensitivity;
                if (sens < 1U) sens = 1U;
                if (sens > 100U) sens = 100U;
                s_eyes_amb.ambient_sensitivity = sens;
            }
            nvs_close(lh);
        }
    }
    s_bell_rung_once = false;
    s_last_bell_ms = 0;
    RelayConfig relay_cfg = s_cfg.relay;
    xSemaphoreGive(s_cfg_mutex);

    door_auth_init();
    access_logger_init();
    err = relay_controller_init(&relay_cfg);
    if (err != ESP_OK) {
        return err;
    }
    nuc_hub_init(true);
    err = face_access_init(true);
    return err;
}

void door_config_sync_schedule_from_hub(const DaySchedule days[7], bool lockdown) {
    if (!days || !door_schedule_validate(days)) {
        return;
    }
    ensure_mutex();
    if (!s_cfg_mutex) return;
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (s_cfg_loaded) {
        bool changed = (s_cfg.lockdown != lockdown) ||
                       (std::memcmp(s_cfg.schedule, days, sizeof(s_cfg.schedule)) != 0);
        if (changed) {
            std::memcpy(s_cfg.schedule, days, sizeof(s_cfg.schedule));
            s_cfg.lockdown = lockdown;
            save_cfg_to_nvs_locked(s_cfg);
        }
    }
    xSemaphoreGive(s_cfg_mutex);
}

void door_register_event_callback(DoorEventCallback cb) {
    ensure_mutex();
    if (!s_cfg_mutex) {
        s_event_cb = cb;
        return;
    }
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    s_event_cb = cb;
    xSemaphoreGive(s_cfg_mutex);
}

DoorStatus door_get_status(void) {
    DoorStatus st{};
    DoorConfig cfg{};
    if (door_config_snapshot(&cfg) != ESP_OK) {
        return st;
    }

    st.lockdown = cfg.lockdown;
    st.allowed_now =
        door_schedule_now_allowed(cfg.schedule, cfg.lockdown, st.rtc_iso, sizeof(st.rtc_iso), &st.today);
    st.hub_enabled = nuc_hub_is_enabled();
    st.hub_online = st.hub_enabled && nuc_hub_is_online();
    st.cam_online = st.hub_enabled ? nuc_hub_is_atom_online() : face_access_is_cam_online();
    st.face_auto_unlock = cfg.face_auto_unlock;
    st.enrolled_faces = st.hub_enabled ? nuc_hub_get_enrolled_faces() : face_access_get_enrolled_count();
    st.rate_lock_remaining_sec = door_auth_member_lock_remaining_sec();
    st.must_change_admin_pass = cfg.must_change_admin_pass;
    st.pin_configured = cfg.pin_configured;
    st.latched_open = relay_controller_is_latched_open();
    st.latch_mode = door_get_latch_mode();
    return st;
}

esp_err_t door_desk_unlock(const char* actor) {
    DoorConfig cfg{};
    esp_err_t err = door_config_snapshot(&cfg);
    if (err != ESP_OK) {
        return err;
    }
    const char* who = (actor && actor[0] != '\0') ? actor : "m5_desk";

    if (nuc_hub_is_enabled()) {
        err = nuc_hub_unlock(who, cfg.relay.pulse_ms);
        if (err != ESP_OK) {
            board_audio_play_chime(ChimeType::AccessDenied);
            access_logger_log(who, "DESK_NUC", "UNLOCK_FAILED", "NUC/Atom offline");
            door_config_emit_event(DoorUiEvent::UnlockDenied, "M5 tại bàn", "NUC / Atom không phản hồi");
            return err;
        }
        board_audio_play_chime(ChimeType::UnlockOk);
        access_logger_log(who, "DESK_NUC", "UNLOCK_OK", "Remote pulse via NUC->Atom");
        door_config_emit_event(DoorUiEvent::UnlockOk, "M5 tại bàn", "Đã mở cửa chính (tự đóng sau 3s)");
        return ESP_OK;
    }

    err = relay_controller_pulse(cfg.relay.pulse_ms);
    if (err != ESP_OK) {
        return err;
    }
    board_audio_play_chime(ChimeType::UnlockOk);
    access_logger_log(who, "DESK", "UNLOCK_OK", "Local relay pulse");
    door_config_emit_event(DoorUiEvent::UnlockOk, "M5 tại bàn", "Đã mở cửa (3s)");
    return ESP_OK;
}

esp_err_t door_desk_unlock_async(const char* actor) {
    return nuc_hub_enqueue_desk_unlock(actor);
}

esp_err_t door_desk_lock_async(const char* actor) {
    return nuc_hub_enqueue_desk_lock(actor);
}

esp_err_t door_admin_override_unlock(const char* admin_user) {
    DoorConfig cfg{};
    esp_err_t err = door_config_snapshot(&cfg);
    if (err != ESP_OK) {
        return err;
    }

    const char* actor = (admin_user && admin_user[0] != '\0') ? admin_user : cfg.admin_user;
    if (nuc_hub_is_enabled()) {
        err = nuc_hub_unlock(actor, cfg.relay.pulse_ms);
        if (err != ESP_OK) {
            board_audio_play_chime(ChimeType::AccessDenied);
            door_config_emit_event(DoorUiEvent::UnlockDenied, actor, "NUC / Atom offline");
            return err;
        }
        board_audio_play_chime(ChimeType::UnlockOk);
        access_logger_log(actor, "ADMIN", "ADMIN_NUC_UNLOCK", "Override via NUC->Atom");
        door_config_emit_event(DoorUiEvent::UnlockOk, actor, "Đã mở cửa chính qua NUC");
        return ESP_OK;
    }

    const bool use_latch = door_get_latch_mode() && !cfg.lockdown;
    err = use_latch ? relay_controller_latch_open() : relay_controller_pulse(cfg.relay.pulse_ms);
    if (err != ESP_OK) {
        return err;
    }

    board_audio_play_chime(ChimeType::UnlockOk);
    access_logger_log(actor, "ADMIN", use_latch ? "ADMIN_LATCH" : "ADMIN_OVERRIDE",
                      use_latch ? "Manual latch open" : "Manual override unlock");
    door_config_emit_event(DoorUiEvent::UnlockOk, actor,
                           use_latch ? "Admin mở giữ cửa" : "Admin override");
    return ESP_OK;
}

esp_err_t door_lock_now(const char* actor, const char* reason) {
    if (nuc_hub_is_enabled()) {
        nuc_hub_lock();
    }
    esp_err_t err = relay_controller_lock();
    if (err != ESP_OK) {
        return err;
    }
    const char* who = (actor && actor[0] != '\0') ? actor : "system";
    const char* detail = (reason && reason[0] != '\0') ? reason : "Door locked";
    board_audio_play_tone(440, 120);
    access_logger_log(who, "LOCK", "DOOR_LOCKED", detail);
    door_config_emit_event(DoorUiEvent::UnlockDenied, who, "Đã khóa cửa");
    return ESP_OK;
}

bool door_is_latched_open(void) {
    return relay_controller_is_latched_open();
}

bool door_get_latch_mode(void) {
    ensure_mutex();
    if (!s_cfg_mutex) {
        return false;
    }
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    bool en = s_latch_mode;
    xSemaphoreGive(s_cfg_mutex);
    return en;
}

esp_err_t door_set_latch_mode(bool enabled) {
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    s_latch_mode = enabled;
    nvs_handle_t lh = 0;
    if (nvs_open(NVS_NS_CFG, NVS_READWRITE, &lh) == ESP_OK) {
        const uint8_t lv = enabled ? 1U : 0U;
        nvs_set_blob(lh, NVS_KEY_LATCH, &lv, sizeof(lv));
        nvs_commit(lh);
        nvs_close(lh);
    }
    xSemaphoreGive(s_cfg_mutex);
    if (!enabled && relay_controller_is_latched_open()) {
        relay_controller_lock();
    }
    return ESP_OK;
}

void door_tick_schedule_latch(void) {
    if (!relay_controller_is_latched_open()) {
        return;
    }
    DoorConfig cfg{};
    if (door_config_snapshot(&cfg) != ESP_OK) {
        return;
    }
    if (cfg.lockdown) {
        door_lock_now("schedule", "Lockdown active");
        return;
    }
    // Guard against transient BM8563 I2C glitches (year 1970) falsely triggering closing-time lock
    struct tm tm_now {};
    if (board_rtc_get(&tm_now) != ESP_OK || (tm_now.tm_year + 1900) < 2020) {
        return;
    }
    if (!door_schedule_now_allowed(cfg.schedule, cfg.lockdown, nullptr, 0, nullptr)) {
        door_lock_now("schedule", "Closing time reached");
    }
}

esp_err_t door_ring_bell(const char* source, const char* message) {
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }

    int64_t now_ms = esp_timer_get_time() / 1000LL;
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (s_bell_rung_once && (now_ms - s_last_bell_ms) < static_cast<int64_t>(BELL_COOLDOWN_MS)) {
        xSemaphoreGive(s_cfg_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    s_bell_rung_once = true;
    s_last_bell_ms = now_ms;
    xSemaphoreGive(s_cfg_mutex);

    const char* actor = (source && source[0] != '\0') ? source : "Visitor";
    const char* detail = (message && message[0] != '\0') ? message : "Doorbell";
    if (!s_quiet_mode) {
        board_audio_play_chime(ChimeType::Doorbell);
    }
    access_logger_log(actor, "BELL", "DOORBELL", detail);
    door_config_emit_event(DoorUiEvent::DoorbellRung, actor, detail);
    return ESP_OK;
}

void door_set_quiet_mode(bool quiet) {
    s_quiet_mode = quiet;
}

bool door_is_quiet_mode(void) {
    return s_quiet_mode;
}

esp_err_t door_get_wifi_config(WifiConfig* out) {
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    DoorConfig cfg{};
    esp_err_t err = door_config_snapshot(&cfg);
    if (err != ESP_OK) {
        return err;
    }
    *out = cfg.wifi;
    return ESP_OK;
}

esp_err_t door_set_wifi_config(const WifiConfig* in) {
    if (!in || in->ap_mode > 2) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (!s_cfg_loaded) {
        xSemaphoreGive(s_cfg_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    WifiConfig updated = s_cfg.wifi;
    const bool ssid_changed = (std::strcmp(s_cfg.wifi.sta_ssid, in->sta_ssid) != 0);
    copy_trunc(updated.sta_ssid, sizeof(updated.sta_ssid), in->sta_ssid);
    updated.sta_enabled = in->sta_enabled;
    if (std::strcmp(in->sta_pass, WIFI_PASS_CLEAR_TOKEN) == 0) {
        updated.sta_pass[0] = '\0';
    } else if (!is_masked_or_empty(in->sta_pass)) {
        copy_trunc(updated.sta_pass, sizeof(updated.sta_pass), in->sta_pass);
    } else if (ssid_changed && in->sta_pass[0] == '\0') {
        // Switching to a new SSID with empty password -> treat as Open Wi-Fi, never reuse old password
        updated.sta_pass[0] = '\0';
    }
    if (in->ap_ssid[0] != '\0') {
        copy_trunc(updated.ap_ssid, sizeof(updated.ap_ssid), in->ap_ssid);
    }
    if (!is_masked_or_empty(in->ap_pass)) {
        copy_trunc(updated.ap_pass, sizeof(updated.ap_pass), in->ap_pass);
    }
    updated.ap_mode = in->ap_mode;

    s_cfg.wifi = updated;
    esp_err_t err = save_cfg_to_nvs_locked(s_cfg);
    xSemaphoreGive(s_cfg_mutex);
    return err;
}

esp_err_t door_get_schedule(DaySchedule out_days[7], bool* out_lockdown) {
    if (!out_days && !out_lockdown) {
        return ESP_ERR_INVALID_ARG;
    }
    DoorConfig cfg{};
    esp_err_t err = door_config_snapshot(&cfg);
    if (err != ESP_OK) {
        return err;
    }
    if (out_days) {
        std::memcpy(out_days, cfg.schedule, sizeof(cfg.schedule));
    }
    if (out_lockdown) {
        *out_lockdown = cfg.lockdown;
    }
    return ESP_OK;
}

esp_err_t door_set_schedule(const DaySchedule in_days[7], bool lockdown) {
    if (!in_days || !door_schedule_validate(in_days)) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (!s_cfg_loaded) {
        xSemaphoreGive(s_cfg_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    std::memcpy(s_cfg.schedule, in_days, sizeof(s_cfg.schedule));
    s_cfg.lockdown = lockdown;
    esp_err_t err = save_cfg_to_nvs_locked(s_cfg);
    xSemaphoreGive(s_cfg_mutex);
    if (err == ESP_OK && nuc_hub_is_enabled()) {
        nuc_hub_push_schedule(in_days, lockdown);
    }
    if (err == ESP_OK && relay_controller_is_latched_open()) {
        if (lockdown || !door_schedule_now_allowed(in_days, lockdown, nullptr, 0, nullptr)) {
            door_lock_now("schedule", lockdown ? "Lockdown active" : "Outside open hours");
        }
    }
    return err;
}

esp_err_t door_get_relay_config(RelayConfig* out) {
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    DoorConfig cfg{};
    esp_err_t err = door_config_snapshot(&cfg);
    if (err != ESP_OK) {
        return err;
    }
    *out = cfg.relay;
    return ESP_OK;
}

esp_err_t door_set_relay_config(const RelayConfig* in) {
    if (!in || !is_valid_output_gpio(in->gpio_num) || in->active_level > 1) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }

    RelayConfig clamped = *in;
    clamped.pulse_ms = relay_clamp_pulse_ms(clamped.pulse_ms);

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (!s_cfg_loaded) {
        xSemaphoreGive(s_cfg_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t apply_err = relay_controller_apply_config(&clamped);
    if (apply_err != ESP_OK) {
        xSemaphoreGive(s_cfg_mutex);
        return apply_err;
    }
    s_cfg.relay = clamped;
    esp_err_t err = save_cfg_to_nvs_locked(s_cfg);
    xSemaphoreGive(s_cfg_mutex);
    if (err == ESP_OK && nuc_hub_is_enabled()) {
        nuc_hub_push_relay(&clamped);
    }
    return err;
}

esp_err_t door_get_hub_config(HubConfig* out) {
    return nuc_hub_get_config(out);
}

esp_err_t door_set_hub_config(const HubConfig* in) {
    return nuc_hub_set_config(in);
}

esp_err_t door_get_xiaozhi_config(XiaozhiConfig* out) {
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    DoorConfig cfg{};
    esp_err_t err = door_config_snapshot(&cfg);
    if (err != ESP_OK) {
        return err;
    }
    *out = cfg.xiaozhi;
    return ESP_OK;
}

esp_err_t door_set_xiaozhi_config(const XiaozhiConfig* in) {
    if (!in) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (!s_cfg_loaded) {
        xSemaphoreGive(s_cfg_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    XiaozhiConfig updated = *in;
    if (is_masked_or_empty(in->manager_token)) {
        copy_trunc(updated.manager_token, sizeof(updated.manager_token), s_cfg.xiaozhi.manager_token);
    }
    if (updated.volume > 100) {
        updated.volume = 100;
    }
    if (updated.brightness > 100) {
        updated.brightness = 100;
    }
    if (updated.follow_up_sec > 30) {
        updated.follow_up_sec = 30;
    }
    if (updated.wake_mode > 1) {
        updated.wake_mode = 0;
    }
    if (updated.wake_model[0] == '\0') {
        copy_trunc(updated.wake_model, sizeof(updated.wake_model), DEFAULT_WAKE_MODEL);
    }
    sanitize_wake_phrase(updated.wake_phrase, sizeof(updated.wake_phrase));
    updated.wake_sensitivity = clamp_u8(updated.wake_sensitivity, 1, 100);
    s_cfg.xiaozhi = updated;
    esp_err_t err = save_cfg_to_nvs_locked(s_cfg);
    xSemaphoreGive(s_cfg_mutex);
    return err;
}

void door_get_display_audio(uint8_t* out_brightness, uint8_t* out_volume) {
    ensure_mutex();
    if (!s_cfg_mutex) return;
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (s_cfg_loaded) {
        if (out_brightness) *out_brightness = s_cfg.xiaozhi.brightness;
        if (out_volume) *out_volume = s_cfg.xiaozhi.volume;
    }
    xSemaphoreGive(s_cfg_mutex);
}

esp_err_t door_set_display_audio(int brightness, int volume) {
    ensure_mutex();
    if (!s_cfg_mutex) return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (!s_cfg_loaded) {
        xSemaphoreGive(s_cfg_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    if (brightness >= 0) {
        s_cfg.xiaozhi.brightness = clamp_u8(brightness, 10, 100);
    }
    if (volume >= 0) {
        s_cfg.xiaozhi.volume = clamp_u8(volume, 0, 100);
    }
    esp_err_t err = save_cfg_to_nvs_locked(s_cfg);
    xSemaphoreGive(s_cfg_mutex);
    return err;
}

void door_get_default_eyes_config(EyesConfig* out) {
    if (!out) {
        return;
    }
    std::memset(out, 0, sizeof(*out));
    out->style = 5;
    out->bg_color = 0xFFE3CC;
    out->idle_color = 0x10B981;
    out->listen_color = 0x34D399;
    out->speak_color = 0x22C55E;
    out->think_color = 0xA3E635;
    out->eye_w = 144;
    out->eye_h = 152;
    out->eye_radius = 72;
    out->eye_gap = 36;
    out->glow_level = 25;
    out->blink_enabled = true;
    out->gaze_enabled = true;
    out->show_top_bar = true;
    out->show_subtitle = true;
    out->show_voice_fx = true;
    out->idle_return_sec = 30;
}

esp_err_t door_get_eyes_config(EyesConfig* out) {
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    DoorConfig cfg{};
    esp_err_t err = door_config_snapshot(&cfg);
    if (err != ESP_OK) {
        door_get_default_eyes_config(out);
        return err;
    }
    *out = cfg.eyes;
    sanitize_eyes_config(*out);
    return ESP_OK;
}

esp_err_t door_set_eyes_config(const EyesConfig* in) {
    if (!in) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }

    EyesConfig sanitized = *in;
    sanitize_eyes_config(sanitized);

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (!s_cfg_loaded) {
        xSemaphoreGive(s_cfg_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    s_cfg.eyes = sanitized;
    esp_err_t err = save_cfg_to_nvs_locked(s_cfg);
    xSemaphoreGive(s_cfg_mutex);
    return err;
}

void door_get_default_eyes_ambient_config(EyesAmbientConfig* out) {
    if (!out) return;
    out->mood_cycle_enabled = true;
    out->ambient_audio_enabled = true;
    out->ambient_sensitivity = 55;
}

esp_err_t door_get_eyes_ambient_config(EyesAmbientConfig* out) {
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_mutex();
    if (!s_cfg_mutex) {
        door_get_default_eyes_ambient_config(out);
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    *out = s_eyes_amb;
    xSemaphoreGive(s_cfg_mutex);
    if (out->ambient_sensitivity < 1U) out->ambient_sensitivity = 1U;
    if (out->ambient_sensitivity > 100U) out->ambient_sensitivity = 100U;
    return ESP_OK;
}

esp_err_t door_set_eyes_ambient_config(const EyesAmbientConfig* in) {
    if (!in) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }
    EyesAmbientConfig sanitized = *in;
    if (sanitized.ambient_sensitivity < 1U) sanitized.ambient_sensitivity = 1U;
    if (sanitized.ambient_sensitivity > 100U) sanitized.ambient_sensitivity = 100U;

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    s_eyes_amb = sanitized;
    esp_err_t err = ESP_OK;
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS_CFG, NVS_READWRITE, &h) == ESP_OK) {
        PersistedEyesAmbient blob{};
        blob.version = 1U;
        blob.mood_cycle_enabled = sanitized.mood_cycle_enabled ? 1U : 0U;
        blob.ambient_audio_enabled = sanitized.ambient_audio_enabled ? 1U : 0U;
        blob.ambient_sensitivity = sanitized.ambient_sensitivity;
        err = nvs_set_blob(h, NVS_KEY_EYES_AMB, &blob, sizeof(blob));
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    } else {
        err = ESP_FAIL;
    }
    xSemaphoreGive(s_cfg_mutex);
    return err;
}

esp_err_t door_set_member_pin(const char* new_pin) {
    if (!new_pin) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t len = std::strlen(new_pin);
    if (len < PIN_MIN_LEN || len > PIN_MAX_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }

    char salt[33]{};
    char hash[65]{};
    esp_err_t err = door_auth_hash_secret(new_pin, salt, hash);
    if (err != ESP_OK) {
        return err;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (!s_cfg_loaded) {
        xSemaphoreGive(s_cfg_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    std::memcpy(s_cfg.pin_salt, salt, sizeof(s_cfg.pin_salt));
    std::memcpy(s_cfg.pin_hash, hash, sizeof(s_cfg.pin_hash));
    s_cfg.pin_configured = true;
    err = save_cfg_to_nvs_locked(s_cfg);
    xSemaphoreGive(s_cfg_mutex);

    if (err == ESP_OK) {
        door_auth_reset_member_failures();
        access_logger_log("admin", "SECURITY", "SET_PIN", "Member PIN updated");
    }
    return err;
}

esp_err_t door_set_admin_password(const char* new_pass) {
    if (!new_pass) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t len = std::strlen(new_pass);
    if (len < 4 || len > 64) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }

    char salt[33]{};
    char hash[65]{};
    esp_err_t err = door_auth_hash_secret(new_pass, salt, hash);
    if (err != ESP_OK) {
        return err;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (!s_cfg_loaded) {
        xSemaphoreGive(s_cfg_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    std::memcpy(s_cfg.admin_salt, salt, sizeof(s_cfg.admin_salt));
    std::memcpy(s_cfg.admin_hash, hash, sizeof(s_cfg.admin_hash));
    s_cfg.must_change_admin_pass = false;
    err = save_cfg_to_nvs_locked(s_cfg);
    xSemaphoreGive(s_cfg_mutex);

    if (err == ESP_OK) {
        access_logger_log("admin", "SECURITY", "SET_ADMIN_PASS", "Admin password updated");
    }
    return err;
}

esp_err_t door_set_rate_limit(uint8_t max_attempts, uint16_t lockout_sec) {
    if (max_attempts == 0 || lockout_sec == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (!s_cfg_loaded) {
        xSemaphoreGive(s_cfg_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    s_cfg.rate_limit_attempts = max_attempts;
    s_cfg.rate_limit_lockout_sec = lockout_sec;
    esp_err_t err = save_cfg_to_nvs_locked(s_cfg);
    xSemaphoreGive(s_cfg_mutex);
    return err;
}

esp_err_t door_face_set_auto_unlock(bool enabled) {
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (!s_cfg_loaded) {
        xSemaphoreGive(s_cfg_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    s_cfg.face_auto_unlock = enabled;
    esp_err_t err = save_cfg_to_nvs_locked(s_cfg);
    xSemaphoreGive(s_cfg_mutex);

    if (err == ESP_OK) {
        access_logger_log("admin",
                          "FACE_ADMIN",
                          "SET_AUTO_UNLOCK",
                          enabled ? "enabled=true" : "enabled=false");
    }
    return err;
}

esp_err_t door_backup_export_json(char* out_buf, size_t buf_size, size_t* out_len) {
    DoorConfig cfg{};
    esp_err_t err = door_config_snapshot(&cfg);
    if (err != ESP_OK) {
        return err;
    }

    cJSON* root = cJSON_CreateObject();
    if (!root) {
        return ESP_ERR_NO_MEM;
    }

    cJSON* wifi = cJSON_AddObjectToObject(root, "wifi");
    cJSON_AddStringToObject(wifi, "sta_ssid", cfg.wifi.sta_ssid);
    cJSON_AddStringToObject(wifi, "sta_pass", "***");
    cJSON_AddBoolToObject(wifi, "sta_enabled", cfg.wifi.sta_enabled);
    cJSON_AddStringToObject(wifi, "ap_ssid", cfg.wifi.ap_ssid);
    cJSON_AddStringToObject(wifi, "ap_pass", "***");
    cJSON_AddNumberToObject(wifi, "ap_mode", cfg.wifi.ap_mode);

    cJSON* sched = cJSON_AddArrayToObject(root, "schedule");
    for (int i = 0; i < 7; ++i) {
        cJSON* d = cJSON_CreateObject();
        cJSON_AddBoolToObject(d, "enabled", cfg.schedule[i].enabled);
        cJSON_AddNumberToObject(d, "open_hhmm", cfg.schedule[i].open_hhmm);
        cJSON_AddNumberToObject(d, "close_hhmm", cfg.schedule[i].close_hhmm);
        cJSON_AddItemToArray(sched, d);
    }
    cJSON_AddBoolToObject(root, "lockdown", cfg.lockdown);

    cJSON* relay = cJSON_AddObjectToObject(root, "relay");
    cJSON_AddNumberToObject(relay, "gpio_num", cfg.relay.gpio_num);
    cJSON_AddNumberToObject(relay, "active_level", cfg.relay.active_level);
    cJSON_AddNumberToObject(relay, "pulse_ms", cfg.relay.pulse_ms);

    cJSON_AddNumberToObject(root, "rate_limit_attempts", cfg.rate_limit_attempts);
    cJSON_AddNumberToObject(root, "rate_limit_lockout_sec", cfg.rate_limit_lockout_sec);

    cJSON_AddBoolToObject(root, "face_auto_unlock", cfg.face_auto_unlock);
    cJSON_AddNumberToObject(root, "face_cooldown_ms", cfg.face_cooldown_ms);
    cJSON_AddNumberToObject(root, "face_min_conf", static_cast<double>(cfg.face_min_conf));

    cJSON* xz = cJSON_AddObjectToObject(root, "xiaozhi");
    cJSON_AddStringToObject(xz, "ota_url", cfg.xiaozhi.ota_url);
    cJSON_AddStringToObject(xz, "ws_url", cfg.xiaozhi.ws_url);
    cJSON_AddStringToObject(xz, "manager_url", cfg.xiaozhi.manager_url);
    cJSON_AddStringToObject(xz, "manager_token", "***");
    cJSON_AddStringToObject(xz, "agent_id", cfg.xiaozhi.agent_id);
    cJSON_AddStringToObject(xz, "voice_id", cfg.xiaozhi.voice_id);
    cJSON_AddStringToObject(xz, "system_prompt", cfg.xiaozhi.system_prompt);
    cJSON_AddNumberToObject(xz, "volume", cfg.xiaozhi.volume);
    cJSON_AddNumberToObject(xz, "brightness", cfg.xiaozhi.brightness);
    cJSON_AddBoolToObject(xz, "wake_word_enabled", cfg.xiaozhi.wake_word_enabled);
    cJSON_AddBoolToObject(xz, "aec_enabled", cfg.xiaozhi.aec_enabled);
    cJSON_AddNumberToObject(xz, "follow_up_sec", cfg.xiaozhi.follow_up_sec);
    cJSON_AddNumberToObject(xz, "wake_mode", cfg.xiaozhi.wake_mode);
    cJSON_AddStringToObject(xz, "wake_model", cfg.xiaozhi.wake_model);
    cJSON_AddStringToObject(xz, "wake_phrase", cfg.xiaozhi.wake_phrase);
    cJSON_AddNumberToObject(xz, "wake_sensitivity", cfg.xiaozhi.wake_sensitivity);

    cJSON* eyes = cJSON_AddObjectToObject(root, "eyes");
    cJSON_AddNumberToObject(eyes, "style", cfg.eyes.style);
    cJSON_AddNumberToObject(eyes, "bg_color", cfg.eyes.bg_color);
    cJSON_AddNumberToObject(eyes, "idle_color", cfg.eyes.idle_color);
    cJSON_AddNumberToObject(eyes, "listen_color", cfg.eyes.listen_color);
    cJSON_AddNumberToObject(eyes, "speak_color", cfg.eyes.speak_color);
    cJSON_AddNumberToObject(eyes, "think_color", cfg.eyes.think_color);
    cJSON_AddNumberToObject(eyes, "eye_w", cfg.eyes.eye_w);
    cJSON_AddNumberToObject(eyes, "eye_h", cfg.eyes.eye_h);
    cJSON_AddNumberToObject(eyes, "eye_radius", cfg.eyes.eye_radius);
    cJSON_AddNumberToObject(eyes, "eye_gap", cfg.eyes.eye_gap);
    cJSON_AddNumberToObject(eyes, "glow_level", cfg.eyes.glow_level);
    cJSON_AddBoolToObject(eyes, "blink_enabled", cfg.eyes.blink_enabled);
    cJSON_AddBoolToObject(eyes, "gaze_enabled", cfg.eyes.gaze_enabled);
    cJSON_AddBoolToObject(eyes, "show_top_bar", cfg.eyes.show_top_bar);
    cJSON_AddBoolToObject(eyes, "show_subtitle", cfg.eyes.show_subtitle);
    cJSON_AddBoolToObject(eyes, "show_voice_fx", cfg.eyes.show_voice_fx);
    cJSON_AddNumberToObject(eyes, "idle_return_sec", cfg.eyes.idle_return_sec);

    cJSON_AddBoolToObject(root, "pin_configured", cfg.pin_configured);
    cJSON_AddStringToObject(root, "pin_hash", "***");
    cJSON_AddStringToObject(root, "pin_salt", "***");
    cJSON_AddStringToObject(root, "admin_user", cfg.admin_user);
    cJSON_AddStringToObject(root, "admin_hash", "***");
    cJSON_AddStringToObject(root, "admin_salt", "***");
    cJSON_AddBoolToObject(root, "must_change_admin_pass", cfg.must_change_admin_pass);

    char* printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!printed) {
        return ESP_ERR_NO_MEM;
    }

    size_t len = std::strlen(printed);
    if (out_len) {
        *out_len = len;
    }
    if (!out_buf || buf_size == 0) {
        cJSON_free(printed);
        return out_len ? ESP_ERR_INVALID_SIZE : ESP_ERR_INVALID_ARG;
    }
    if (len + 1 > buf_size) {
        cJSON_free(printed);
        return ESP_ERR_INVALID_SIZE;
    }
    std::memcpy(out_buf, printed, len + 1);
    cJSON_free(printed);
    return ESP_OK;
}

esp_err_t door_backup_import_json(const char* json_str) {
    if (!json_str || json_str[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }

    cJSON* root = cJSON_Parse(json_str);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (!s_cfg_loaded) {
        xSemaphoreGive(s_cfg_mutex);
        cJSON_Delete(root);
        return ESP_ERR_INVALID_STATE;
    }

    DoorConfig next = s_cfg;
    bool relay_changed = false;

    cJSON* wifi = cJSON_GetObjectItemCaseSensitive(root, "wifi");
    if (cJSON_IsObject(wifi)) {
        copy_json_str_if_present(wifi, "sta_ssid", next.wifi.sta_ssid, sizeof(next.wifi.sta_ssid));
        copy_json_secret_if_unmasked(
            wifi, "sta_pass", next.wifi.sta_pass, sizeof(next.wifi.sta_pass));
        cJSON* sta_en = cJSON_GetObjectItemCaseSensitive(wifi, "sta_enabled");
        if (cJSON_IsBool(sta_en)) {
            next.wifi.sta_enabled = cJSON_IsTrue(sta_en);
        }
        copy_json_str_if_present(wifi, "ap_ssid", next.wifi.ap_ssid, sizeof(next.wifi.ap_ssid));
        copy_json_secret_if_unmasked(wifi, "ap_pass", next.wifi.ap_pass, sizeof(next.wifi.ap_pass));
        cJSON* ap_mode = cJSON_GetObjectItemCaseSensitive(wifi, "ap_mode");
        if (cJSON_IsNumber(ap_mode) && ap_mode->valueint >= 0 && ap_mode->valueint <= 2) {
            next.wifi.ap_mode = static_cast<uint8_t>(ap_mode->valueint);
        }
    }

    cJSON* sched = cJSON_GetObjectItemCaseSensitive(root, "schedule");
    if (cJSON_IsArray(sched) && cJSON_GetArraySize(sched) == 7) {
        DaySchedule parsed_days[7]{};
        bool all_obj = true;
        for (int i = 0; i < 7; ++i) {
            cJSON* d = cJSON_GetArrayItem(sched, i);
            if (!cJSON_IsObject(d)) {
                all_obj = false;
                break;
            }
            cJSON* en = cJSON_GetObjectItemCaseSensitive(d, "enabled");
            cJSON* op = cJSON_GetObjectItemCaseSensitive(d, "open_hhmm");
            cJSON* cl = cJSON_GetObjectItemCaseSensitive(d, "close_hhmm");
            parsed_days[i].enabled = cJSON_IsBool(en) ? cJSON_IsTrue(en) : next.schedule[i].enabled;
            parsed_days[i].open_hhmm =
                cJSON_IsNumber(op) ? static_cast<uint16_t>(op->valueint) : next.schedule[i].open_hhmm;
            parsed_days[i].close_hhmm =
                cJSON_IsNumber(cl) ? static_cast<uint16_t>(cl->valueint) : next.schedule[i].close_hhmm;
        }
        if (all_obj && door_schedule_validate(parsed_days)) {
            std::memcpy(next.schedule, parsed_days, sizeof(next.schedule));
        }
    }

    cJSON* lockdown = cJSON_GetObjectItemCaseSensitive(root, "lockdown");
    if (cJSON_IsBool(lockdown)) {
        next.lockdown = cJSON_IsTrue(lockdown);
    }

    cJSON* relay = cJSON_GetObjectItemCaseSensitive(root, "relay");
    if (cJSON_IsObject(relay)) {
        cJSON* gpio = cJSON_GetObjectItemCaseSensitive(relay, "gpio_num");
        cJSON* lvl = cJSON_GetObjectItemCaseSensitive(relay, "active_level");
        cJSON* pulse = cJSON_GetObjectItemCaseSensitive(relay, "pulse_ms");
        if (gpio != nullptr) {
            if (!cJSON_IsNumber(gpio) || !is_valid_output_gpio(gpio->valueint)) {
                xSemaphoreGive(s_cfg_mutex);
                cJSON_Delete(root);
                return ESP_ERR_INVALID_ARG;
            }
            next.relay.gpio_num = gpio->valueint;
            relay_changed = true;
        }
        if (cJSON_IsNumber(lvl) && (lvl->valueint == 0 || lvl->valueint == 1)) {
            next.relay.active_level = static_cast<uint8_t>(lvl->valueint);
            relay_changed = true;
        }
        if (cJSON_IsNumber(pulse) && pulse->valueint > 0) {
            next.relay.pulse_ms = relay_clamp_pulse_ms(static_cast<uint32_t>(pulse->valueint));
            relay_changed = true;
        }
    }

    cJSON* rl_att = cJSON_GetObjectItemCaseSensitive(root, "rate_limit_attempts");
    if (cJSON_IsNumber(rl_att) && rl_att->valueint >= 1 && rl_att->valueint <= 255) {
        next.rate_limit_attempts = static_cast<uint8_t>(rl_att->valueint);
    }
    cJSON* rl_sec = cJSON_GetObjectItemCaseSensitive(root, "rate_limit_lockout_sec");
    if (cJSON_IsNumber(rl_sec) && rl_sec->valueint >= 1 && rl_sec->valueint <= 65535) {
        next.rate_limit_lockout_sec = static_cast<uint16_t>(rl_sec->valueint);
    }

    cJSON* face_auto = cJSON_GetObjectItemCaseSensitive(root, "face_auto_unlock");
    if (cJSON_IsBool(face_auto)) {
        next.face_auto_unlock = cJSON_IsTrue(face_auto);
    }
    cJSON* face_cd = cJSON_GetObjectItemCaseSensitive(root, "face_cooldown_ms");
    if (cJSON_IsNumber(face_cd) && face_cd->valueint >= 500 && face_cd->valueint <= 60000) {
        next.face_cooldown_ms = static_cast<uint16_t>(face_cd->valueint);
    }
    cJSON* face_conf = cJSON_GetObjectItemCaseSensitive(root, "face_min_conf");
    if (cJSON_IsNumber(face_conf)) {
        float c = static_cast<float>(face_conf->valuedouble);
        if (c >= 0.1f && c <= 1.0f) {
            next.face_min_conf = c;
        }
    }

    cJSON* xz = cJSON_GetObjectItemCaseSensitive(root, "xiaozhi");
    if (cJSON_IsObject(xz)) {
        copy_json_str_if_present(xz, "ota_url", next.xiaozhi.ota_url, sizeof(next.xiaozhi.ota_url));
        copy_json_str_if_present(xz, "ws_url", next.xiaozhi.ws_url, sizeof(next.xiaozhi.ws_url));
        copy_json_str_if_present(
            xz, "manager_url", next.xiaozhi.manager_url, sizeof(next.xiaozhi.manager_url));
        copy_json_secret_if_unmasked(
            xz, "manager_token", next.xiaozhi.manager_token, sizeof(next.xiaozhi.manager_token));
        copy_json_str_if_present(xz, "agent_id", next.xiaozhi.agent_id, sizeof(next.xiaozhi.agent_id));
        copy_json_str_if_present(xz, "voice_id", next.xiaozhi.voice_id, sizeof(next.xiaozhi.voice_id));
        copy_json_str_if_present(
            xz, "system_prompt", next.xiaozhi.system_prompt, sizeof(next.xiaozhi.system_prompt));
        cJSON* vol = cJSON_GetObjectItemCaseSensitive(xz, "volume");
        if (cJSON_IsNumber(vol) && vol->valueint >= 0 && vol->valueint <= 100) {
            next.xiaozhi.volume = static_cast<uint8_t>(vol->valueint);
        }
        cJSON* br = cJSON_GetObjectItemCaseSensitive(xz, "brightness");
        if (cJSON_IsNumber(br) && br->valueint >= 0 && br->valueint <= 100) {
            next.xiaozhi.brightness = static_cast<uint8_t>(br->valueint);
        }
        cJSON* ww = cJSON_GetObjectItemCaseSensitive(xz, "wake_word_enabled");
        if (cJSON_IsBool(ww)) {
            next.xiaozhi.wake_word_enabled = cJSON_IsTrue(ww);
        }
        cJSON* aec = cJSON_GetObjectItemCaseSensitive(xz, "aec_enabled");
        if (cJSON_IsBool(aec)) {
            next.xiaozhi.aec_enabled = cJSON_IsTrue(aec);
        }
        cJSON* fu = cJSON_GetObjectItemCaseSensitive(xz, "follow_up_sec");
        if (cJSON_IsNumber(fu)) {
            next.xiaozhi.follow_up_sec = clamp_u8(fu->valueint, 0, 30);
        }
        cJSON* wm = cJSON_GetObjectItemCaseSensitive(xz, "wake_mode");
        if (cJSON_IsNumber(wm) && (wm->valueint == 0 || wm->valueint == 1)) {
            next.xiaozhi.wake_mode = static_cast<uint8_t>(wm->valueint);
        }
        copy_json_str_if_present(
            xz, "wake_model", next.xiaozhi.wake_model, sizeof(next.xiaozhi.wake_model));
        copy_json_str_if_present(
            xz, "wake_phrase", next.xiaozhi.wake_phrase, sizeof(next.xiaozhi.wake_phrase));
        sanitize_wake_phrase(next.xiaozhi.wake_phrase, sizeof(next.xiaozhi.wake_phrase));
        cJSON* ws = cJSON_GetObjectItemCaseSensitive(xz, "wake_sensitivity");
        if (cJSON_IsNumber(ws)) {
            next.xiaozhi.wake_sensitivity = clamp_u8(ws->valueint, 1, 100);
        }
    }

    cJSON* eyes = cJSON_GetObjectItemCaseSensitive(root, "eyes");
    if (cJSON_IsObject(eyes)) {
        cJSON* st = cJSON_GetObjectItemCaseSensitive(eyes, "style");
        if (cJSON_IsNumber(st) && st->valueint >= 0 && st->valueint <= 4) {
            next.eyes.style = static_cast<uint8_t>(st->valueint);
        }
        parse_json_color(eyes, "bg_color", &next.eyes.bg_color);
        parse_json_color(eyes, "idle_color", &next.eyes.idle_color);
        parse_json_color(eyes, "listen_color", &next.eyes.listen_color);
        parse_json_color(eyes, "speak_color", &next.eyes.speak_color);
        parse_json_color(eyes, "think_color", &next.eyes.think_color);
        cJSON* ew = cJSON_GetObjectItemCaseSensitive(eyes, "eye_w");
        if (cJSON_IsNumber(ew)) next.eyes.eye_w = clamp_u16(ew->valueint, 70, 170);
        cJSON* eh = cJSON_GetObjectItemCaseSensitive(eyes, "eye_h");
        if (cJSON_IsNumber(eh)) next.eyes.eye_h = clamp_u16(eh->valueint, 70, 190);
        cJSON* er = cJSON_GetObjectItemCaseSensitive(eyes, "eye_radius");
        if (cJSON_IsNumber(er)) next.eyes.eye_radius = clamp_u8(er->valueint, 4, 85);
        cJSON* eg = cJSON_GetObjectItemCaseSensitive(eyes, "eye_gap");
        if (cJSON_IsNumber(eg)) next.eyes.eye_gap = clamp_u8(eg->valueint, 20, 120);
        cJSON* gl = cJSON_GetObjectItemCaseSensitive(eyes, "glow_level");
        if (cJSON_IsNumber(gl)) next.eyes.glow_level = clamp_u8(gl->valueint, 0, 100);
        cJSON* bl = cJSON_GetObjectItemCaseSensitive(eyes, "blink_enabled");
        if (cJSON_IsBool(bl)) next.eyes.blink_enabled = cJSON_IsTrue(bl);
        cJSON* gz = cJSON_GetObjectItemCaseSensitive(eyes, "gaze_enabled");
        if (cJSON_IsBool(gz)) next.eyes.gaze_enabled = cJSON_IsTrue(gz);
        cJSON* tb = cJSON_GetObjectItemCaseSensitive(eyes, "show_top_bar");
        if (cJSON_IsBool(tb)) next.eyes.show_top_bar = cJSON_IsTrue(tb);
        cJSON* sb = cJSON_GetObjectItemCaseSensitive(eyes, "show_subtitle");
        if (cJSON_IsBool(sb)) next.eyes.show_subtitle = cJSON_IsTrue(sb);
        cJSON* vf = cJSON_GetObjectItemCaseSensitive(eyes, "show_voice_fx");
        if (cJSON_IsBool(vf)) next.eyes.show_voice_fx = cJSON_IsTrue(vf);
        cJSON* ir = cJSON_GetObjectItemCaseSensitive(eyes, "idle_return_sec");
        if (cJSON_IsNumber(ir)) {
            next.eyes.idle_return_sec = (ir->valueint == 0) ? 0 : clamp_u16(ir->valueint, 5, 120);
        }
        sanitize_eyes_config(next.eyes);
    }

    // Secrets: ignore "***" or empty; only accept well-formed non-masked hashes/salts if both provided.
    cJSON* p_hash = cJSON_GetObjectItemCaseSensitive(root, "pin_hash");
    cJSON* p_salt = cJSON_GetObjectItemCaseSensitive(root, "pin_salt");
    if (cJSON_IsString(p_hash) && cJSON_IsString(p_salt) &&
        !is_masked_or_empty(p_hash->valuestring) && !is_masked_or_empty(p_salt->valuestring) &&
        is_valid_hex(p_hash->valuestring, 64) && is_valid_hex(p_salt->valuestring, 32)) {
        copy_trunc(next.pin_hash, sizeof(next.pin_hash), p_hash->valuestring);
        copy_trunc(next.pin_salt, sizeof(next.pin_salt), p_salt->valuestring);
        next.pin_configured = true;
    }

    cJSON* admin_user = cJSON_GetObjectItemCaseSensitive(root, "admin_user");
    if (cJSON_IsString(admin_user) && admin_user->valuestring &&
        admin_user->valuestring[0] != '\0') {
        copy_trunc(next.admin_user, sizeof(next.admin_user), admin_user->valuestring);
    }

    cJSON* a_hash = cJSON_GetObjectItemCaseSensitive(root, "admin_hash");
    cJSON* a_salt = cJSON_GetObjectItemCaseSensitive(root, "admin_salt");
    if (cJSON_IsString(a_hash) && cJSON_IsString(a_salt) &&
        !is_masked_or_empty(a_hash->valuestring) && !is_masked_or_empty(a_salt->valuestring) &&
        is_valid_hex(a_hash->valuestring, 64) && is_valid_hex(a_salt->valuestring, 32)) {
        copy_trunc(next.admin_hash, sizeof(next.admin_hash), a_hash->valuestring);
        copy_trunc(next.admin_salt, sizeof(next.admin_salt), a_salt->valuestring);
    }

    if (relay_changed) {
        esp_err_t apply_err = relay_controller_apply_config(&next.relay);
        if (apply_err != ESP_OK) {
            xSemaphoreGive(s_cfg_mutex);
            cJSON_Delete(root);
            return apply_err;
        }
    }

    s_cfg = next;
    esp_err_t err = save_cfg_to_nvs_locked(s_cfg);
    xSemaphoreGive(s_cfg_mutex);

    cJSON_Delete(root);
    return err;
}

esp_err_t door_reset_admin_and_wifi(void) {
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (!s_cfg_loaded) {
        init_defaults(s_cfg);
        s_cfg_loaded = true;
    }
    init_wifi_defaults(s_cfg.wifi);
    copy_trunc(s_cfg.admin_user, sizeof(s_cfg.admin_user), DEFAULT_ADMIN_USER);
    door_auth_hash_secret(s_cfg.wifi.ap_pass, s_cfg.admin_salt, s_cfg.admin_hash);
    s_cfg.must_change_admin_pass = true;
    esp_err_t err = save_cfg_to_nvs_locked(s_cfg);
    xSemaphoreGive(s_cfg_mutex);

    door_auth_reset_admin_bucket_and_sessions();
    access_logger_log("system", "RECOVERY", "RESET_ADMIN_WIFI", "8s recovery reset");
    return err;
}

esp_err_t door_factory_reset(void) {
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }

    relay_controller_force_off();

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    init_defaults(s_cfg);
    s_cfg_loaded = true;
    RelayConfig relay_cfg = s_cfg.relay;

    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS_CFG, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    esp_err_t err = save_cfg_to_nvs_locked(s_cfg);
    xSemaphoreGive(s_cfg_mutex);

    door_auth_reset_all_limits_and_sessions();
    door_logs_clear();
    face_access_clear_all();
    relay_controller_apply_config(&relay_cfg);
    return err;
}

esp_err_t door_face_set_min_conf(float min_conf) {
    if (min_conf < 0.30f || min_conf > 0.95f) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_mutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (!s_cfg_loaded) {
        init_defaults(s_cfg);
        s_cfg_loaded = true;
    }
    s_cfg.face_min_conf = min_conf;
    esp_err_t err = save_cfg_to_nvs_locked(s_cfg);
    xSemaphoreGive(s_cfg_mutex);
    return err;
}

float door_face_get_min_conf(void) {
    ensure_mutex();
    if (!s_cfg_mutex) {
        return FACE_MIN_CONFIDENCE;
    }
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    float val = s_cfg_loaded ? s_cfg.face_min_conf : FACE_MIN_CONFIDENCE;
    xSemaphoreGive(s_cfg_mutex);
    return (val >= 0.30f && val <= 0.95f) ? val : FACE_MIN_CONFIDENCE;
}
