#include "door_auth.h"

#include <cctype>
#include <cstdio>
#include <cstring>

#include "access_logger.h"
#include "door_config.h"
#include "door_schedule.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mbedtls/sha256.h"
#include "nuc_hub_client.h"
#include "relay_controller.h"

#if __has_include("contracts/board_hal.h")
#include "contracts/board_hal.h"
#else
#include "board_hal.h"
#endif

namespace {

constexpr const char* TAG = "door_auth";
constexpr size_t MAX_ACTIVE_SESSIONS = 8;
constexpr size_t SID_HEX_LEN = 32;  // 128-bit random token as 32 hex chars

struct RateLimitBucket {
    uint32_t failures = 0;
    bool locked = false;
    int64_t lock_until_sec = 0;
};

struct AdminSession {
    bool active = false;
    char sid[SID_HEX_LEN + 1]{};
    int64_t expires_at_sec = 0;
    int64_t created_at_sec = 0;
};

SemaphoreHandle_t s_auth_mutex = nullptr;
RateLimitBucket s_member_bucket{};
RateLimitBucket s_admin_bucket{};
AdminSession s_sessions[MAX_ACTIVE_SESSIONS]{};

void ensure_mutex(void) {
    if (s_auth_mutex == nullptr) {
        s_auth_mutex = xSemaphoreCreateMutex();
    }
}

int64_t now_monotonic_sec(void) {
    return esp_timer_get_time() / 1000000LL;
}

void bytes_to_hex(const uint8_t* src, size_t len, char* dst) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; ++i) {
        dst[i * 2] = kHex[(src[i] >> 4) & 0x0F];
        dst[i * 2 + 1] = kHex[src[i] & 0x0F];
    }
    dst[len * 2] = '\0';
}

void secure_zero(void* ptr, size_t len) {
    volatile uint8_t* p = static_cast<volatile uint8_t*>(ptr);
    for (size_t i = 0; i < len; ++i) {
        p[i] = 0;
    }
}

bool compute_salted_sha256(const char* salt_hex, const char* secret, char out_hash[65]) {
    if (!salt_hex || !secret || !out_hash) {
        return false;
    }
    uint8_t digest[32]{};
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, reinterpret_cast<const uint8_t*>(salt_hex), std::strlen(salt_hex));
    mbedtls_sha256_update(&ctx, reinterpret_cast<const uint8_t*>(secret), std::strlen(secret));
    mbedtls_sha256_finish(&ctx, digest);
    mbedtls_sha256_free(&ctx);

    bytes_to_hex(digest, sizeof(digest), out_hash);
    secure_zero(digest, sizeof(digest));
    return true;
}

uint32_t bucket_remaining_locked(RateLimitBucket& bucket, int64_t now_sec) {
    if (!bucket.locked) {
        return 0;
    }
    if (now_sec < bucket.lock_until_sec) {
        return static_cast<uint32_t>(bucket.lock_until_sec - now_sec);
    }
    bucket.locked = false;
    bucket.lock_until_sec = 0;
    bucket.failures = 0;
    return 0;
}

uint32_t bucket_record_failure_locked(RateLimitBucket& bucket,
                                      int64_t now_sec,
                                      uint8_t max_attempts,
                                      uint16_t lockout_sec) {
    uint8_t eff_max = (max_attempts == 0) ? RATE_LIMIT_DEFAULT_ATTEMPTS : max_attempts;
    uint16_t eff_lockout = (lockout_sec == 0) ? RATE_LIMIT_DEFAULT_LOCKOUT_SEC : lockout_sec;
    ++bucket.failures;
    if (bucket.failures >= eff_max) {
        bucket.locked = true;
        bucket.lock_until_sec = now_sec + eff_lockout;
        bucket.failures = 0;
        return eff_lockout;
    }
    return 0;
}

void bucket_reset_locked(RateLimitBucket& bucket) {
    bucket.failures = 0;
    bucket.locked = false;
    bucket.lock_until_sec = 0;
}

bool is_hex_str(const char* s, size_t len) {
    if (!s) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        if (!std::isxdigit(static_cast<unsigned char>(s[i]))) {
            return false;
        }
    }
    return true;
}

bool extract_sid_from_cookie(const char* cookie_header, char out_sid[SID_HEX_LEN + 1]) {
    if (!cookie_header || !out_sid) {
        return false;
    }
    const char* p = cookie_header;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == ';') {
            ++p;
        }
        if (*p == '\0') {
            break;
        }
        const char* semi = std::strchr(p, ';');
        size_t token_len = semi ? static_cast<size_t>(semi - p) : std::strlen(p);

        if (token_len > 4 && std::strncmp(p, "sid=", 4) == 0) {
            const char* val = p + 4;
            size_t val_len = token_len - 4;
            while (val_len > 0 &&
                   (val[val_len - 1] == ' ' || val[val_len - 1] == '\t' ||
                    val[val_len - 1] == '\r' || val[val_len - 1] == '\n')) {
                --val_len;
            }
            if (val_len >= 2 && val[0] == '"' && val[val_len - 1] == '"') {
                ++val;
                val_len -= 2;
            }
            if (val_len == SID_HEX_LEN && is_hex_str(val, SID_HEX_LEN)) {
                for (size_t i = 0; i < SID_HEX_LEN; ++i) {
                    out_sid[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(val[i])));
                }
                out_sid[SID_HEX_LEN] = '\0';
                return true;
            }
        }

        if (!semi) {
            break;
        }
        p = semi + 1;
    }
    return false;
}

}  // namespace

esp_err_t door_auth_init(void) {
    ensure_mutex();
    if (!s_auth_mutex) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_auth_mutex, portMAX_DELAY);
    s_member_bucket = RateLimitBucket{};
    s_admin_bucket = RateLimitBucket{};
    for (size_t i = 0; i < MAX_ACTIVE_SESSIONS; ++i) {
        s_sessions[i] = AdminSession{};
    }
    xSemaphoreGive(s_auth_mutex);
    return ESP_OK;
}

void door_auth_reset_all_limits_and_sessions(void) {
    ensure_mutex();
    if (!s_auth_mutex) {
        return;
    }
    xSemaphoreTake(s_auth_mutex, portMAX_DELAY);
    s_member_bucket = RateLimitBucket{};
    s_admin_bucket = RateLimitBucket{};
    for (size_t i = 0; i < MAX_ACTIVE_SESSIONS; ++i) {
        secure_zero(&s_sessions[i], sizeof(s_sessions[i]));
    }
    xSemaphoreGive(s_auth_mutex);
}

void door_auth_reset_member_failures(void) {
    ensure_mutex();
    if (!s_auth_mutex) {
        return;
    }
    xSemaphoreTake(s_auth_mutex, portMAX_DELAY);
    bucket_reset_locked(s_member_bucket);
    xSemaphoreGive(s_auth_mutex);
}

void door_auth_reset_admin_bucket_and_sessions(void) {
    ensure_mutex();
    if (!s_auth_mutex) {
        return;
    }
    xSemaphoreTake(s_auth_mutex, portMAX_DELAY);
    bucket_reset_locked(s_admin_bucket);
    for (size_t i = 0; i < MAX_ACTIVE_SESSIONS; ++i) {
        secure_zero(&s_sessions[i], sizeof(s_sessions[i]));
    }
    xSemaphoreGive(s_auth_mutex);
}

bool door_auth_timing_safe_equal(const char* a, size_t a_len, const char* b, size_t b_len) {
    if (!a || !b) {
        return false;
    }
    uint8_t diff = (a_len != b_len) ? 1U : 0U;
    size_t max_len = (a_len > b_len) ? a_len : b_len;
    for (size_t i = 0; i < max_len; ++i) {
        uint8_t ca = (i < a_len) ? static_cast<uint8_t>(a[i]) : 0U;
        uint8_t cb = (i < b_len) ? static_cast<uint8_t>(b[i]) : 0U;
        diff = static_cast<uint8_t>(diff | (ca ^ cb));
    }
    volatile uint8_t sink = diff;
    return sink == 0U;
}

void door_auth_random_password(char* out, size_t size) {
    static constexpr char kChars[] = "abcdefghjkmnpqrstuvwxyz23456789";  // none that look alike
    if (!out || size == 0) return;
    esp_fill_random(out, size - 1);
    for (size_t i = 0; i + 1 < size; ++i) {
        out[i] = kChars[static_cast<uint8_t>(out[i]) % (sizeof(kChars) - 1)];
    }
    out[size - 1] = '\0';
}

esp_err_t door_auth_hash_secret(const char* secret, char out_salt[33], char out_hash[65]) {
    if (!secret || !out_salt || !out_hash) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t raw_salt[16]{};
    esp_fill_random(raw_salt, sizeof(raw_salt));
    bytes_to_hex(raw_salt, sizeof(raw_salt), out_salt);
    secure_zero(raw_salt, sizeof(raw_salt));
    if (!compute_salted_sha256(out_salt, secret, out_hash)) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

bool door_auth_verify_secret(const char* secret,
                             const char salt[33],
                             const char expected_hash[65]) {
    if (!secret || !salt || !expected_hash) {
        return false;
    }
    if (std::strlen(salt) != 32 || std::strlen(expected_hash) != 64) {
        return false;
    }
    char computed[65]{};
    if (!compute_salted_sha256(salt, secret, computed)) {
        return false;
    }
    bool ok = door_auth_timing_safe_equal(computed, 64, expected_hash, 64);
    secure_zero(computed, sizeof(computed));
    return ok;
}

uint32_t door_auth_member_lock_remaining_sec(void) {
    ensure_mutex();
    if (!s_auth_mutex) {
        return 0;
    }
    xSemaphoreTake(s_auth_mutex, portMAX_DELAY);
    uint32_t rem = bucket_remaining_locked(s_member_bucket, now_monotonic_sec());
    xSemaphoreGive(s_auth_mutex);
    return rem;
}

esp_err_t door_unlock_with_pin(const char* pin, const char* client_ip, uint32_t* out_lockout_sec) {
    if (out_lockout_sec) {
        *out_lockout_sec = 0;
    }
    ensure_mutex();
    if (!s_auth_mutex) {
        return ESP_ERR_NO_MEM;
    }

    DoorConfig cfg{};
    if (door_config_snapshot(&cfg) != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }

    const char* ip_str = (client_ip && client_ip[0] != '\0') ? client_ip : "local";

    // Reject empty/unconfigured PIN immediately; never accept "".
    if (!cfg.pin_configured || cfg.pin_hash[0] == '\0' || cfg.pin_salt[0] == '\0') {
        access_logger_log("Member", "PIN", "PIN_NOT_SET", ip_str);
        return ERR_PIN_NOT_SET;
    }

    // Check member rate-limit bucket
    int64_t now_sec = now_monotonic_sec();
    xSemaphoreTake(s_auth_mutex, portMAX_DELAY);
    uint32_t rem = bucket_remaining_locked(s_member_bucket, now_sec);
    xSemaphoreGive(s_auth_mutex);

    if (rem > 0) {
        if (out_lockout_sec) {
            *out_lockout_sec = rem;
        }
        access_logger_log("Member", "PIN", "PIN_LOCKED", ip_str);
        door_config_emit_event(DoorUiEvent::UnlockDenied, "Member", "Rate limited");
        return ESP_ERR_INVALID_STATE;
    }

    bool valid = (pin != nullptr && pin[0] != '\0') &&
                 door_auth_verify_secret(pin, cfg.pin_salt, cfg.pin_hash);
    if (!valid) {
        xSemaphoreTake(s_auth_mutex, portMAX_DELAY);
        uint32_t lock_sec = bucket_record_failure_locked(
            s_member_bucket, now_sec, cfg.rate_limit_attempts, cfg.rate_limit_lockout_sec);
        xSemaphoreGive(s_auth_mutex);

        if (out_lockout_sec) {
            *out_lockout_sec = lock_sec;
        }
        board_audio_play_chime(ChimeType::AccessDenied);
        access_logger_log("Member", "PIN", lock_sec > 0 ? "PIN_LOCKED" : "PIN_DENIED", ip_str);
        door_config_emit_event(
            DoorUiEvent::UnlockDenied, "Member", lock_sec > 0 ? "Locked out" : "Invalid PIN");
        return (lock_sec > 0) ? ESP_ERR_INVALID_STATE : ESP_FAIL;
    }

    // Valid PIN: reset failure counter before checking schedule/lockdown
    xSemaphoreTake(s_auth_mutex, portMAX_DELAY);
    bucket_reset_locked(s_member_bucket);
    xSemaphoreGive(s_auth_mutex);

    // Check RTC schedule & lockdown
    bool allowed = door_schedule_now_allowed(cfg.schedule, cfg.lockdown, nullptr, 0, nullptr);
    if (!allowed) {
        const char* reason = cfg.lockdown ? "PIN_DENIED_LOCKDOWN" : "PIN_DENIED_HOURS";
        const char* ui_detail = cfg.lockdown ? "Lockdown active" : "Outside open hours";
        board_audio_play_chime(ChimeType::AccessDenied);
        access_logger_log("Member", "PIN", reason, ip_str);
        door_config_emit_event(DoorUiEvent::UnlockDenied, "Member", ui_detail);
        return ESP_ERR_INVALID_STATE;
    }

    if (nuc_hub_is_enabled()) {
        esp_err_t hub_err = nuc_hub_unlock(ip_str, cfg.relay.pulse_ms);
        if (hub_err != ESP_OK) {
            ESP_LOGE(TAG, "NUC Hub unlock failed: %d", hub_err);
            board_audio_play_chime(ChimeType::AccessDenied);
            door_config_emit_event(DoorUiEvent::UnlockDenied, "Member", "NUC / Atom offline");
            return hub_err;
        }
        board_audio_play_chime(ChimeType::UnlockOk);
        access_logger_log("Member", "PIN_NUC", "UNLOCK_OK", ip_str);
        door_config_emit_event(DoorUiEvent::UnlockOk, "Member", "Đã mở cửa chính qua NUC");
        return ESP_OK;
    }

    if (door_get_latch_mode()) {
        esp_err_t latch_err = relay_controller_latch_open();
        if (latch_err != ESP_OK) {
            ESP_LOGE(TAG, "Relay latch failed: %d", latch_err);
            return latch_err;
        }
        board_audio_play_chime(ChimeType::UnlockOk);
        access_logger_log("Member", "PIN", "UNLOCK_LATCH", ip_str);
        door_config_emit_event(DoorUiEvent::UnlockOk, "Member", "Đã mở khóa Lab (giữ mở tới hết giờ)");
        return ESP_OK;
    }

    esp_err_t pulse_err = relay_controller_pulse(cfg.relay.pulse_ms);
    if (pulse_err != ESP_OK) {
        ESP_LOGE(TAG, "Relay pulse failed: %d", pulse_err);
        return pulse_err;
    }

    board_audio_play_chime(ChimeType::UnlockOk);
    access_logger_log("Member", "PIN", "UNLOCK_OK", ip_str);
    door_config_emit_event(DoorUiEvent::UnlockOk, "Member", "PIN unlock");
    return ESP_OK;
}

esp_err_t door_lock_with_pin(const char* pin, const char* client_ip, uint32_t* out_lockout_sec) {
    if (out_lockout_sec) {
        *out_lockout_sec = 0;
    }
    ensure_mutex();
    if (!s_auth_mutex) {
        return ESP_ERR_NO_MEM;
    }

    DoorConfig cfg{};
    if (door_config_snapshot(&cfg) != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }

    const char* ip_str = (client_ip && client_ip[0] != '\0') ? client_ip : "local";
    if (!cfg.pin_configured || cfg.pin_hash[0] == '\0' || cfg.pin_salt[0] == '\0') {
        return ERR_PIN_NOT_SET;
    }

    int64_t now_sec = now_monotonic_sec();
    xSemaphoreTake(s_auth_mutex, portMAX_DELAY);
    uint32_t rem = bucket_remaining_locked(s_member_bucket, now_sec);
    xSemaphoreGive(s_auth_mutex);
    if (rem > 0) {
        if (out_lockout_sec) *out_lockout_sec = rem;
        return ESP_ERR_INVALID_STATE;
    }

    bool valid = (pin != nullptr && pin[0] != '\0') &&
                 door_auth_verify_secret(pin, cfg.pin_salt, cfg.pin_hash);
    if (!valid) {
        xSemaphoreTake(s_auth_mutex, portMAX_DELAY);
        uint32_t lock_sec = bucket_record_failure_locked(
            s_member_bucket, now_sec, cfg.rate_limit_attempts, cfg.rate_limit_lockout_sec);
        xSemaphoreGive(s_auth_mutex);
        if (out_lockout_sec) *out_lockout_sec = lock_sec;
        board_audio_play_chime(ChimeType::AccessDenied);
        access_logger_log("Member", "PIN", lock_sec > 0 ? "PIN_LOCKED" : "PIN_DENIED", ip_str);
        return (lock_sec > 0) ? ESP_ERR_INVALID_STATE : ESP_FAIL;
    }

    xSemaphoreTake(s_auth_mutex, portMAX_DELAY);
    bucket_reset_locked(s_member_bucket);
    xSemaphoreGive(s_auth_mutex);

    return door_lock_now("Member", ip_str);
}

esp_err_t door_admin_login(const char* user,
                           const char* pass,
                           const char* client_ip,
                           char* out_sid,
                           size_t sid_len,
                           uint32_t* out_lockout_sec,
                           bool* out_must_change_pass) {
    if (out_lockout_sec) {
        *out_lockout_sec = 0;
    }
    if (out_must_change_pass) {
        *out_must_change_pass = false;
    }
    if (!out_sid || sid_len < SID_HEX_LEN + 1) {
        return ESP_ERR_INVALID_ARG;
    }
    out_sid[0] = '\0';

    ensure_mutex();
    if (!s_auth_mutex) {
        return ESP_ERR_NO_MEM;
    }

    DoorConfig cfg{};
    if (door_config_snapshot(&cfg) != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }

    const char* ip_str = (client_ip && client_ip[0] != '\0') ? client_ip : "local";
    int64_t now_sec = now_monotonic_sec();

    // Check separate Admin login rate-limit bucket
    xSemaphoreTake(s_auth_mutex, portMAX_DELAY);
    uint32_t rem = bucket_remaining_locked(s_admin_bucket, now_sec);
    xSemaphoreGive(s_auth_mutex);

    if (rem > 0) {
        if (out_lockout_sec) {
            *out_lockout_sec = rem;
        }
        access_logger_log(user ? user : "admin", "ADMIN_LOGIN", "LOGIN_LOCKED", ip_str);
        return ESP_ERR_INVALID_STATE;
    }

    const char* safe_user = user ? user : "";
    const char* safe_pass = pass ? pass : "";

    // Always verify both user and password in constant time to reduce timing side-channel
    bool user_ok = door_auth_timing_safe_equal(
        safe_user, std::strlen(safe_user), cfg.admin_user, std::strlen(cfg.admin_user));
    bool pass_ok = door_auth_verify_secret(safe_pass, cfg.admin_salt, cfg.admin_hash);

    if (!(user_ok && pass_ok && safe_user[0] != '\0' && safe_pass[0] != '\0')) {
        xSemaphoreTake(s_auth_mutex, portMAX_DELAY);
        uint32_t lock_sec = bucket_record_failure_locked(
            s_admin_bucket, now_sec, cfg.rate_limit_attempts, cfg.rate_limit_lockout_sec);
        xSemaphoreGive(s_auth_mutex);

        if (out_lockout_sec) {
            *out_lockout_sec = lock_sec;
        }
        access_logger_log(
            safe_user[0] ? safe_user : "unknown", "ADMIN_LOGIN", "LOGIN_DENIED", ip_str);
        return (lock_sec > 0) ? ESP_ERR_INVALID_STATE : ESP_FAIL;
    }

    // Generate 128-bit random hex session ID
    uint8_t raw_sid[16]{};
    esp_fill_random(raw_sid, sizeof(raw_sid));
    char new_sid[SID_HEX_LEN + 1]{};
    bytes_to_hex(raw_sid, sizeof(raw_sid), new_sid);
    secure_zero(raw_sid, sizeof(raw_sid));

    xSemaphoreTake(s_auth_mutex, portMAX_DELAY);
    bucket_reset_locked(s_admin_bucket);

    // Find free or oldest/expired session slot
    size_t target_idx = 0;
    bool found_slot = false;
    int64_t oldest_created = INT64_MAX;
    for (size_t i = 0; i < MAX_ACTIVE_SESSIONS; ++i) {
        if (s_sessions[i].active && now_sec >= s_sessions[i].expires_at_sec) {
            secure_zero(&s_sessions[i], sizeof(s_sessions[i]));
        }
        if (!s_sessions[i].active && !found_slot) {
            target_idx = i;
            found_slot = true;
        } else if (s_sessions[i].active && s_sessions[i].created_at_sec < oldest_created) {
            oldest_created = s_sessions[i].created_at_sec;
            if (!found_slot) {
                target_idx = i;
            }
        }
    }

    s_sessions[target_idx].active = true;
    std::memcpy(s_sessions[target_idx].sid, new_sid, SID_HEX_LEN + 1);
    s_sessions[target_idx].created_at_sec = now_sec;
    s_sessions[target_idx].expires_at_sec = now_sec + static_cast<int64_t>(SESSION_TTL_SEC);
    xSemaphoreGive(s_auth_mutex);

    std::memcpy(out_sid, new_sid, SID_HEX_LEN + 1);
    secure_zero(new_sid, sizeof(new_sid));

    if (out_must_change_pass) {
        *out_must_change_pass = cfg.must_change_admin_pass;
    }

    access_logger_log(cfg.admin_user, "ADMIN_LOGIN", "LOGIN_OK", ip_str);
    return ESP_OK;
}

bool door_admin_validate_session(const char* cookie_header) {
    char sid[SID_HEX_LEN + 1]{};
    if (!extract_sid_from_cookie(cookie_header, sid)) {
        return false;
    }

    ensure_mutex();
    if (!s_auth_mutex) {
        return false;
    }

    int64_t now_sec = now_monotonic_sec();
    bool matched = false;

    xSemaphoreTake(s_auth_mutex, portMAX_DELAY);
    for (size_t i = 0; i < MAX_ACTIVE_SESSIONS; ++i) {
        if (!s_sessions[i].active) {
            continue;
        }
        if (now_sec >= s_sessions[i].expires_at_sec) {
            secure_zero(&s_sessions[i], sizeof(s_sessions[i]));
            continue;
        }
        if (door_auth_timing_safe_equal(sid, SID_HEX_LEN, s_sessions[i].sid, SID_HEX_LEN)) {
            matched = true;
        }
    }
    xSemaphoreGive(s_auth_mutex);

    secure_zero(sid, sizeof(sid));
    return matched;
}

void door_admin_logout(const char* cookie_header) {
    char sid[SID_HEX_LEN + 1]{};
    if (!extract_sid_from_cookie(cookie_header, sid)) {
        return;
    }

    ensure_mutex();
    if (!s_auth_mutex) {
        return;
    }

    xSemaphoreTake(s_auth_mutex, portMAX_DELAY);
    for (size_t i = 0; i < MAX_ACTIVE_SESSIONS; ++i) {
        if (s_sessions[i].active &&
            door_auth_timing_safe_equal(sid, SID_HEX_LEN, s_sessions[i].sid, SID_HEX_LEN)) {
            secure_zero(&s_sessions[i], sizeof(s_sessions[i]));
        }
    }
    xSemaphoreGive(s_auth_mutex);
    secure_zero(sid, sizeof(sid));
}
