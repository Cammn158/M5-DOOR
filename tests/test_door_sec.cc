#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "access_logger.h"
#include "cJSON.h"
#include "contracts/board_hal.h"
#include "contracts/door_service.h"
#include "door_auth.h"
#include "door_config.h"
#include "door_schedule.h"
#include "face_access.h"
#include "host_stubs.h"
#include "relay_controller.h"

namespace {

int g_tests_run = 0;
int g_tests_failed = 0;
std::string g_test_log_path;

#define CHECK(cond)                                                                              \
    do {                                                                                         \
        if (!(cond)) {                                                                           \
            std::fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
            return false;                                                                        \
        }                                                                                        \
    } while (0)

// After a reset the admin password is the random hotspot password.
std::string first_admin_pass(void) {
    WifiConfig wifi{};
    door_get_wifi_config(&wifi);
    return wifi.ap_pass;
}

void setup_clean_door_service(void) {
    face_access_deinit();
    host_stub_uart_push_rx_line("");
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    host_stub_reset_all();
    // Wednesday 2026-12-23 10:00:00 (within default Mon-Sat 07:00-22:00)
    host_stub_set_rtc(2026, 12, 23, 3, 10, 0, 0);
    std::remove(g_test_log_path.c_str());
    access_logger_set_storage_path(g_test_log_path.c_str());
    assert(door_service_init() == ESP_OK);
    door_auth_reset_all_limits_and_sessions();
    host_stub_relay_reset_counters();
    host_stub_audio_clear_chimes();
}

bool test_unconfigured_pin_and_salted_sha256(void) {
    setup_clean_door_service();

    DoorStatus st = door_get_status();
    CHECK(!st.pin_configured);
    CHECK(st.must_change_admin_pass);

    uint32_t lockout = 99;
    CHECK(door_unlock_with_pin("", "192.168.4.2", &lockout) == ERR_PIN_NOT_SET);
    CHECK(door_unlock_with_pin("1234", "192.168.4.2", &lockout) == ERR_PIN_NOT_SET);
    CHECK(!host_stub_relay_is_energized());
    CHECK(host_stub_relay_pulse_on_count() == 0);

    // Reject too short / too long PIN
    CHECK(door_set_member_pin("123") == ESP_ERR_INVALID_ARG);
    CHECK(door_set_member_pin("12345678901234567") == ESP_ERR_INVALID_ARG);

    CHECK(door_set_member_pin("2468") == ESP_OK);
    DoorConfig cfg{};
    CHECK(door_config_snapshot(&cfg) == ESP_OK);
    CHECK(cfg.pin_configured);
    CHECK(std::strlen(cfg.pin_salt) == 32);
    CHECK(std::strlen(cfg.pin_hash) == 64);
    CHECK(std::strcmp(cfg.pin_hash, "2468") != 0);
    CHECK(door_auth_verify_secret("2468", cfg.pin_salt, cfg.pin_hash));
    CHECK(!door_auth_verify_secret("2469", cfg.pin_salt, cfg.pin_hash));

    // Re-hashing same PIN uses a fresh salt
    char salt2[33]{};
    char hash2[65]{};
    CHECK(door_auth_hash_secret("2468", salt2, hash2) == ESP_OK);
    CHECK(std::strcmp(salt2, cfg.pin_salt) != 0);
    CHECK(std::strcmp(hash2, cfg.pin_hash) != 0);

    // Valid PIN unlocks during open hours
    CHECK(door_unlock_with_pin("2468", "192.168.4.2", &lockout) == ESP_OK);
    CHECK(host_stub_relay_is_energized());
    CHECK(host_stub_relay_pulse_on_count() == 1);
    host_stub_advance_time_ms(RELAY_PULSE_DEFAULT_MS);
    CHECK(!host_stub_relay_is_energized());
    return true;
}

bool test_separate_pin_and_admin_rate_limits(void) {
    setup_clean_door_service();
    CHECK(door_set_member_pin("2468") == ESP_OK);

    uint32_t lockout = 0;
    for (int i = 0; i < 4; ++i) {
        CHECK(door_unlock_with_pin("0000", "192.168.4.10", &lockout) == ESP_FAIL);
        CHECK(lockout == 0);
    }
    // 5th wrong PIN locks member bucket for 300s
    CHECK(door_unlock_with_pin("0000", "192.168.4.10", &lockout) == ESP_ERR_INVALID_STATE);
    CHECK(lockout == RATE_LIMIT_DEFAULT_LOCKOUT_SEC);

    // Even correct PIN is rejected while locked
    CHECK(door_unlock_with_pin("2468", "192.168.4.10", &lockout) == ESP_ERR_INVALID_STATE);
    CHECK(lockout > 0);
    CHECK(host_stub_relay_pulse_on_count() == 0);

    // Admin login bucket MUST remain independent and succeed immediately
    char sid[64]{};
    bool must_change = false;
    CHECK(door_admin_login(DEFAULT_ADMIN_USER, first_admin_pass().c_str(), "192.168.4.10",
                           sid, sizeof(sid), &lockout, &must_change) == ESP_OK);
    CHECK(std::strlen(sid) == 32);
    CHECK(must_change);

    // Advance 299s -> member still locked; +2s (301s) -> member unlocked
    host_stub_advance_time_sec(299);
    CHECK(door_unlock_with_pin("2468", "192.168.4.10", &lockout) == ESP_ERR_INVALID_STATE);
    host_stub_advance_time_sec(2);
    CHECK(door_unlock_with_pin("2468", "192.168.4.10", &lockout) == ESP_OK);
    host_stub_advance_time_ms(RELAY_PULSE_DEFAULT_MS);

    // Now lock Admin bucket with 5 wrong logins; Member PIN must STILL work
    for (int i = 0; i < 4; ++i) {
        CHECK(door_admin_login("admin", "wrong", "192.168.4.10",
                               sid, sizeof(sid), &lockout, &must_change) == ESP_FAIL);
        CHECK(lockout == 0);
    }
    CHECK(door_admin_login("admin", "wrong", "192.168.4.10",
                           sid, sizeof(sid), &lockout, &must_change) == ESP_ERR_INVALID_STATE);
    CHECK(lockout == RATE_LIMIT_DEFAULT_LOCKOUT_SEC);

    // Member PIN unaffected by Admin lockout
    CHECK(door_unlock_with_pin("2468", "192.168.4.10", &lockout) == ESP_OK);
    host_stub_advance_time_ms(RELAY_PULSE_DEFAULT_MS);

    // Admin recovers after 300s
    host_stub_advance_time_sec(301);
    CHECK(door_admin_login(DEFAULT_ADMIN_USER, first_admin_pass().c_str(), "192.168.4.10",
                           sid, sizeof(sid), &lockout, &must_change) == ESP_OK);
    return true;
}

bool test_admin_session_ttl_and_logout(void) {
    setup_clean_door_service();
    char sid[64]{};
    uint32_t lockout = 0;
    bool must_change = false;
    CHECK(door_admin_login(DEFAULT_ADMIN_USER, first_admin_pass().c_str(), "192.168.4.2",
                           sid, sizeof(sid), &lockout, &must_change) == ESP_OK);

    std::string cookie = std::string("theme=dark; sid=") + sid + "; path=/";
    CHECK(door_admin_validate_session(cookie.c_str()));
    CHECK(!door_admin_validate_session("sid=00000000000000000000000000000000"));
    CHECK(!door_admin_validate_session(nullptr));

    // Valid at 899s, expired at 901s (15 min = 900s)
    host_stub_advance_time_sec(899);
    CHECK(door_admin_validate_session(cookie.c_str()));
    host_stub_advance_time_sec(2);
    CHECK(!door_admin_validate_session(cookie.c_str()));

    // New login + password change + logout
    CHECK(door_admin_login(DEFAULT_ADMIN_USER, first_admin_pass().c_str(), "192.168.4.2",
                           sid, sizeof(sid), &lockout, &must_change) == ESP_OK);
    cookie = std::string("sid=") + sid;
    CHECK(door_admin_validate_session(cookie.c_str()));
    door_admin_logout(cookie.c_str());
    CHECK(!door_admin_validate_session(cookie.c_str()));

    CHECK(door_set_admin_password("NewSecret#2026") == ESP_OK);
    CHECK(door_admin_login(DEFAULT_ADMIN_USER, first_admin_pass().c_str(), "192.168.4.2",
                           sid, sizeof(sid), &lockout, &must_change) == ESP_FAIL);
    CHECK(door_admin_login(DEFAULT_ADMIN_USER, "NewSecret#2026", "192.168.4.2",
                           sid, sizeof(sid), &lockout, &must_change) == ESP_OK);
    CHECK(!must_change);
    return true;
}

bool test_schedule_boundaries_lockdown_and_override(void) {
    setup_clean_door_service();
    CHECK(door_set_member_pin("4321") == ESP_OK);

    DaySchedule days[7]{};
    bool lockdown = false;
    CHECK(door_get_schedule(days, &lockdown) == ESP_OK);
    CHECK(!lockdown);

    uint32_t lockout = 0;
    // Monday 06:59 -> denied
    host_stub_set_rtc(2026, 12, 21, 1, 6, 59, 59);
    CHECK(door_unlock_with_pin("4321", "10.0.0.5", &lockout) == ESP_ERR_INVALID_STATE);

    // Monday 07:00 -> allowed
    host_stub_set_rtc(2026, 12, 21, 1, 7, 0, 0);
    CHECK(door_unlock_with_pin("4321", "10.0.0.5", &lockout) == ESP_OK);
    host_stub_advance_time_ms(RELAY_PULSE_DEFAULT_MS);

    // Saturday 21:59 -> allowed
    host_stub_set_rtc(2026, 12, 26, 6, 21, 59, 0);
    CHECK(door_unlock_with_pin("4321", "10.0.0.5", &lockout) == ESP_OK);
    host_stub_advance_time_ms(RELAY_PULSE_DEFAULT_MS);

    // Saturday 22:00 -> denied (half-open)
    host_stub_set_rtc(2026, 12, 26, 6, 22, 0, 0);
    CHECK(door_unlock_with_pin("4321", "10.0.0.5", &lockout) == ESP_ERR_INVALID_STATE);

    // Sunday 12:00 -> denied (disabled by default)
    host_stub_set_rtc(2026, 12, 27, 0, 12, 0, 0);
    CHECK(door_unlock_with_pin("4321", "10.0.0.5", &lockout) == ESP_ERR_INVALID_STATE);

    // Admin override works even on disabled Sunday outside hours
    uint32_t prev_on = host_stub_relay_pulse_on_count();
    CHECK(door_admin_override_unlock("admin") == ESP_OK);
    CHECK(host_stub_relay_pulse_on_count() == prev_on + 1);
    host_stub_advance_time_ms(RELAY_PULSE_DEFAULT_MS);

    // Enable Lockdown during valid Wednesday 10:00 -> PIN denied, Admin override allowed
    host_stub_set_rtc(2026, 12, 23, 3, 10, 0, 0);
    CHECK(door_set_schedule(days, true) == ESP_OK);
    CHECK(door_unlock_with_pin("4321", "10.0.0.5", &lockout) == ESP_ERR_INVALID_STATE);
    CHECK(door_admin_override_unlock("admin") == ESP_OK);
    host_stub_advance_time_ms(RELAY_PULSE_DEFAULT_MS);

    // Overnight schedule: Sunday 22:00 - 06:00
    days[6] = DaySchedule{true, 2200, 600};
    CHECK(door_set_schedule(days, false) == ESP_OK);
    host_stub_set_rtc(2026, 12, 27, 0, 23, 15, 0);
    CHECK(door_unlock_with_pin("4321", "10.0.0.5", &lockout) == ESP_OK);
    host_stub_advance_time_ms(RELAY_PULSE_DEFAULT_MS);

    host_stub_set_rtc(2026, 12, 27, 0, 21, 59, 0);
    CHECK(door_unlock_with_pin("4321", "10.0.0.5", &lockout) == ESP_ERR_INVALID_STATE);
    return true;
}

bool test_relay_clamping_pulse_and_peek(void) {
    setup_clean_door_service();

    // Clamp low (<1000) -> 1000
    RelayConfig rcfg{26, 0, 250};
    CHECK(door_set_relay_config(&rcfg) == ESP_OK);
    RelayConfig got{};
    CHECK(door_get_relay_config(&got) == ESP_OK);
    CHECK(got.gpio_num == 26);
    CHECK(got.active_level == 0);
    CHECK(got.pulse_ms == 1000);
    CHECK(host_stub_relay_gpio() == 26);
    CHECK(host_stub_relay_active_level() == 0);
    CHECK(!host_stub_relay_is_energized());

    // NVS peek returns updated GPIO and active_level before HAL init
    int peek_gpio = -1;
    uint8_t peek_lvl = 99;
    CHECK(door_config_peek_relay(&peek_gpio, &peek_lvl) == ESP_OK);
    CHECK(peek_gpio == 26);
    CHECK(peek_lvl == 0);

    // Reject input-only GPIO (36) and out-of-range GPIOs (-1, 40) without corrupting NVS
    const int bad_gpios[] = {-1, 36, 40};
    for (int bad_gpio : bad_gpios) {
        RelayConfig bad_cfg{bad_gpio, 1, 3000};
        CHECK(door_set_relay_config(&bad_cfg) == ESP_ERR_INVALID_ARG);
    }
    RelayConfig intact{};
    CHECK(door_get_relay_config(&intact) == ESP_OK);
    CHECK(intact.gpio_num == 26);
    CHECK(intact.active_level == 0);
    CHECK(intact.pulse_ms == 1000);
    CHECK(door_config_peek_relay(&peek_gpio, &peek_lvl) == ESP_OK);
    CHECK(peek_gpio == 26);
    CHECK(peek_lvl == 0);

    // Clamp high (>10000) -> 10000
    rcfg = RelayConfig{32, 1, 25000};
    CHECK(door_set_relay_config(&rcfg) == ESP_OK);
    CHECK(door_get_relay_config(&got) == ESP_OK);
    CHECK(got.pulse_ms == 10000);

    // Pulse 2500ms: energized until 2499ms, released at 2500ms
    rcfg = RelayConfig{32, 1, 2500};
    CHECK(door_set_relay_config(&rcfg) == ESP_OK);
    CHECK(door_set_member_pin("7788") == ESP_OK);
    uint32_t lockout = 0;
    CHECK(door_unlock_with_pin("7788", "local", &lockout) == ESP_OK);
    CHECK(host_stub_relay_is_energized());
    host_stub_advance_time_ms(2490);
    CHECK(host_stub_relay_is_energized());
    host_stub_advance_time_ms(20);
    CHECK(!host_stub_relay_is_energized());
    return true;
}

bool test_logs_ring_buffer_and_csv(void) {
    setup_clean_door_service();
    CHECK(door_logs_clear() == ESP_OK);

    for (int i = 1; i <= 125; ++i) {
        char actor[24]{};
        char detail[64]{};
        std::snprintf(actor, sizeof(actor), "user_%03d", i);
        std::snprintf(detail, sizeof(detail), "ev, \"%d\"", i);
        access_logger_log(actor, "PIN", "UNLOCK_OK", detail);
    }

    AccessLogEntry entries[LOG_MAX_ENTRIES + 10]{};
    size_t count = door_logs_get(entries, LOG_MAX_ENTRIES + 10);
    CHECK(count == LOG_MAX_ENTRIES);
    CHECK(std::strcmp(entries[0].actor, "user_026") == 0);
    CHECK(std::strcmp(entries[99].actor, "user_125") == 0);

    // Reload from JSONL file and verify persistence
    CHECK(access_logger_init() == ESP_OK);
    AccessLogEntry reloaded[LOG_MAX_ENTRIES]{};
    size_t reloaded_count = door_logs_get(reloaded, LOG_MAX_ENTRIES);
    CHECK(reloaded_count == LOG_MAX_ENTRIES);
    CHECK(std::strcmp(reloaded[0].actor, "user_026") == 0);
    CHECK(std::strcmp(reloaded[99].actor, "user_125") == 0);

    // CSV export check (header + 100 lines, proper quoting)
    char csv_buf[16384]{};
    size_t csv_len = 0;
    CHECK(door_logs_export_csv(csv_buf, sizeof(csv_buf), &csv_len) == ESP_OK);
    CHECK(std::strncmp(csv_buf, "ts,actor,method,result,detail\n", 30) == 0);
    CHECK(std::strstr(csv_buf, "\"ev, \"\"125\"\"\"") != nullptr);

    size_t lines = 0;
    for (size_t i = 0; i < csv_len; ++i) {
        if (csv_buf[i] == '\n') ++lines;
    }
    CHECK(lines == 101);
    return true;
}

bool test_backup_export_import_masks_secrets(void) {
    setup_clean_door_service();

    WifiConfig wcfg{};
    CHECK(door_get_wifi_config(&wcfg) == ESP_OK);
    std::snprintf(wcfg.sta_ssid, sizeof(wcfg.sta_ssid), "LabWiFi");
    std::snprintf(wcfg.sta_pass, sizeof(wcfg.sta_pass), "SuperWifiSecret");
    std::snprintf(wcfg.ap_pass, sizeof(wcfg.ap_pass), "ApSecret999");
    wcfg.sta_enabled = true;
    CHECK(door_set_wifi_config(&wcfg) == ESP_OK);

    XiaozhiConfig xcfg{};
    CHECK(door_get_xiaozhi_config(&xcfg) == ESP_OK);
    std::snprintf(xcfg.manager_token, sizeof(xcfg.manager_token), "mgr-tok-xyz");
    std::snprintf(xcfg.agent_id, sizeof(xcfg.agent_id), "agent-42");
    CHECK(door_set_xiaozhi_config(&xcfg) == ESP_OK);

    CHECK(door_set_member_pin("9876") == ESP_OK);
    CHECK(door_set_admin_password("AdminPass2026") == ESP_OK);

    char json_buf[4096]{};
    size_t json_len = 0;
    CHECK(door_backup_export_json(json_buf, sizeof(json_buf), &json_len) == ESP_OK);

    // Must not leak secrets in backup export
    CHECK(std::strstr(json_buf, "SuperWifiSecret") == nullptr);
    CHECK(std::strstr(json_buf, "ApSecret999") == nullptr);
    CHECK(std::strstr(json_buf, "mgr-tok-xyz") == nullptr);

    // Mutate a non-secret field while keeping "***" masked fields intact
    cJSON* root = cJSON_Parse(json_buf);
    CHECK(root != nullptr);
    cJSON* xz = cJSON_GetObjectItemCaseSensitive(root, "xiaozhi");
    CHECK(cJSON_IsObject(xz));
    cJSON* vol = cJSON_GetObjectItemCaseSensitive(xz, "volume");
    CHECK(cJSON_IsNumber(vol));
    vol->valueint = 55;
    vol->valuedouble = 55.0;
    char* edited = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    CHECK(edited != nullptr);

    CHECK(door_backup_import_json(edited) == ESP_OK);
    cJSON_free(edited);

    // Verify non-secret updated AND all secrets preserved
    XiaozhiConfig xafter{};
    CHECK(door_get_xiaozhi_config(&xafter) == ESP_OK);
    CHECK(xafter.volume == 55);
    CHECK(std::strcmp(xafter.manager_token, "mgr-tok-xyz") == 0);

    WifiConfig wafter{};
    CHECK(door_get_wifi_config(&wafter) == ESP_OK);
    CHECK(std::strcmp(wafter.sta_pass, "SuperWifiSecret") == 0);
    CHECK(std::strcmp(wafter.ap_pass, "ApSecret999") == 0);

    uint32_t lockout = 0;
    CHECK(door_unlock_with_pin("9876", "192.168.4.3", &lockout) == ESP_OK);
    host_stub_advance_time_ms(RELAY_PULSE_DEFAULT_MS);

    char sid[64]{};
    bool must_change = true;
    CHECK(door_admin_login("admin", "AdminPass2026", "192.168.4.3",
                           sid, sizeof(sid), &lockout, &must_change) == ESP_OK);
    return true;
}

bool test_face_access_streaming_and_policy(void) {
    setup_clean_door_service();

    // Simulate AtomS3R-Cam streaming list_item/list_end upon ready reconciliation
    CHECK(door_face_process_uart_line("{\"evt\":\"ready\",\"fw\":\"1.0\",\"faces\":2}") == ESP_OK);
    CHECK(door_face_process_uart_line("{\"evt\":\"list_item\",\"id\":1,\"name\":\"Alice\"}") == ESP_OK);
    CHECK(door_face_process_uart_line("{\"evt\":\"list_item\",\"id\":2,\"name\":\"Bob\"}") == ESP_OK);
    CHECK(door_face_process_uart_line("{\"evt\":\"list_end\",\"count\":2}") == ESP_OK);

    DoorStatus st = door_get_status();
    CHECK(st.cam_online);
    CHECK(st.enrolled_faces == 2);

    // 1. Low confidence (<0.58) -> denied
    CHECK(door_face_process_uart_line("{\"evt\":\"match\",\"id\":1,\"name\":\"Alice\",\"conf\":0.57}") == ESP_OK);
    CHECK(host_stub_relay_pulse_on_count() == 0);

    // 2. Unenrolled ID -> denied
    CHECK(door_face_process_uart_line("{\"evt\":\"match\",\"id\":99,\"name\":\"Mallory\",\"conf\":0.98}") == ESP_OK);
    CHECK(host_stub_relay_pulse_on_count() == 0);

    // 3. Lockdown active -> denied
    DaySchedule days[7]{};
    bool lockdown = false;
    CHECK(door_get_schedule(days, &lockdown) == ESP_OK);
    CHECK(door_set_schedule(days, true) == ESP_OK);
    host_stub_advance_time_ms(FACE_UNLOCK_COOLDOWN_MS + 100);
    CHECK(door_face_process_uart_line("{\"evt\":\"match\",\"id\":1,\"name\":\"Alice\",\"conf\":0.93}") == ESP_OK);
    CHECK(host_stub_relay_pulse_on_count() == 0);

    // 4. Outside RTC hours -> denied
    CHECK(door_set_schedule(days, false) == ESP_OK);
    host_stub_set_rtc(2026, 12, 23, 3, 23, 0, 0);  // 23:00 > 22:00
    host_stub_advance_time_ms(FACE_UNLOCK_COOLDOWN_MS + 100);
    CHECK(door_face_process_uart_line("{\"evt\":\"match\",\"id\":1,\"name\":\"Alice\",\"conf\":0.93}") == ESP_OK);
    CHECK(host_stub_relay_pulse_on_count() == 0);

    // 5. Auto-unlock disabled -> denied even inside RTC hours
    host_stub_set_rtc(2026, 12, 23, 3, 10, 0, 0);
    CHECK(door_face_set_auto_unlock(false) == ESP_OK);
    host_stub_advance_time_ms(FACE_UNLOCK_COOLDOWN_MS + 100);
    CHECK(door_face_process_uart_line("{\"evt\":\"match\",\"id\":1,\"name\":\"Alice\",\"conf\":0.93}") == ESP_OK);
    CHECK(host_stub_relay_pulse_on_count() == 0);

    // 6. All policy conditions satisfied -> UNLOCK + 5000ms cooldown enforced
    CHECK(door_face_set_auto_unlock(true) == ESP_OK);
    host_stub_advance_time_ms(FACE_UNLOCK_COOLDOWN_MS + 100);
    CHECK(door_face_process_uart_line("{\"evt\":\"match\",\"id\":1,\"name\":\"Alice\",\"conf\":0.91}") == ESP_OK);
    CHECK(host_stub_relay_pulse_on_count() == 1);
    CHECK(host_stub_relay_is_energized());

    // Immediate match within 5000ms cooldown -> no second pulse
    host_stub_advance_time_ms(RELAY_PULSE_DEFAULT_MS);
    CHECK(!host_stub_relay_is_energized());
    CHECK(door_face_process_uart_line("{\"evt\":\"match\",\"id\":2,\"name\":\"Bob\",\"conf\":0.95}") == ESP_OK);
    CHECK(host_stub_relay_pulse_on_count() == 1);

    // After cooldown (>5000ms) -> unlocks again
    host_stub_advance_time_ms(2500);
    CHECK(door_face_process_uart_line("{\"evt\":\"match\",\"id\":2,\"name\":\"Bob\",\"conf\":0.95}") == ESP_OK);
    CHECK(host_stub_relay_pulse_on_count() == 2);
    host_stub_advance_time_ms(RELAY_PULSE_DEFAULT_MS);

    // 6b. Any-face mode: unknown human face unlocks inside open hours, blocked outside/lockdown
    CHECK(door_face_set_any_face_unlock(true) == ESP_OK);
    CHECK(door_face_get_any_face_unlock());
    host_stub_advance_time_ms(FACE_UNLOCK_COOLDOWN_MS + 100);
    CHECK(door_face_process_uart_line("{\"evt\":\"unknown\",\"conf\":0.15}") == ESP_OK);
    CHECK(host_stub_relay_pulse_on_count() == 3);
    host_stub_advance_time_ms(RELAY_PULSE_DEFAULT_MS);

    // Outside open hours -> any-face still denied
    host_stub_set_rtc(2026, 12, 23, 3, 23, 0, 0);
    host_stub_advance_time_ms(FACE_UNLOCK_COOLDOWN_MS + 100);
    CHECK(door_face_process_uart_line("{\"evt\":\"unknown\",\"conf\":0.15}") == ESP_OK);
    CHECK(host_stub_relay_pulse_on_count() == 3);

    // Lockdown -> any-face still denied
    host_stub_set_rtc(2026, 12, 23, 3, 10, 0, 0);
    CHECK(door_set_schedule(days, true) == ESP_OK);
    host_stub_advance_time_ms(FACE_UNLOCK_COOLDOWN_MS + 100);
    CHECK(door_face_process_uart_line("{\"evt\":\"unknown\",\"conf\":0.15}") == ESP_OK);
    CHECK(host_stub_relay_pulse_on_count() == 3);
    CHECK(door_set_schedule(days, false) == ESP_OK);
    CHECK(door_face_set_any_face_unlock(false) == ESP_OK);

    // 7. Synchronous enroll & delete via UART hook
    host_stub_uart_set_tx_hook([](const std::string& line) {
        if (line.find("\"enroll\"") != std::string::npos) {
            host_stub_uart_push_rx_line("{\"evt\":\"enrolled\",\"ok\":true,\"id\":3,\"name\":\"Charlie\"}");
        } else if (line.find("\"delete\"") != std::string::npos) {
            host_stub_uart_push_rx_line("{\"evt\":\"deleted\",\"ok\":true,\"id\":2}");
        }
    });
    int new_id = -1;
    CHECK(door_face_enroll("Charlie", &new_id) == ESP_OK);
    CHECK(new_id == 3);
    CHECK(door_face_delete(2) == ESP_OK);
    CHECK(face_access_get_enrolled_count() == 2);

    // 8. Doorbell 15s cooldown check
    CHECK(door_ring_bell("Portal", "Hello") == ESP_OK);
    CHECK(door_ring_bell("Portal", "Spam") == ESP_ERR_INVALID_STATE);
    host_stub_advance_time_sec(16);
    CHECK(door_ring_bell("Portal", "Second") == ESP_OK);

    // 9. First-Person Latch mode: stays energized past pulse_ms, auto-locks at closing time & manual lock
    CHECK(door_set_latch_mode(true) == ESP_OK);
    CHECK(door_get_latch_mode());
    host_stub_set_rtc(2026, 12, 23, 3, 10, 0, 0);  // Inside open hours
    host_stub_advance_time_ms(FACE_UNLOCK_COOLDOWN_MS + 100);
    CHECK(door_face_process_uart_line("{\"evt\":\"match\",\"id\":1,\"name\":\"Alice\",\"conf\":0.92}") == ESP_OK);
    CHECK(door_is_latched_open());
    CHECK(host_stub_relay_is_energized());

    // Remains latched open well past default pulse duration
    host_stub_advance_time_ms(RELAY_PULSE_MAX_MS + 5000);
    CHECK(door_is_latched_open());
    CHECK(host_stub_relay_is_energized());

    // Auto-locks immediately when closing time arrives
    host_stub_set_rtc(2026, 12, 23, 3, 22, 0, 0);
    door_tick_schedule_latch();
    CHECK(!door_is_latched_open());
    CHECK(!host_stub_relay_is_energized());

    // PIN unlock latches open, PIN lock re-locks immediately
    CHECK(door_set_member_pin("2468") == ESP_OK);
    host_stub_set_rtc(2026, 12, 23, 3, 11, 0, 0);
    uint32_t lock_sec = 0;
    CHECK(door_unlock_with_pin("2468", "192.168.4.2", &lock_sec) == ESP_OK);
    CHECK(door_is_latched_open());
    CHECK(host_stub_relay_is_energized());
    CHECK(door_lock_with_pin("2468", "192.168.4.2", &lock_sec) == ESP_OK);
    CHECK(!door_is_latched_open());
    CHECK(!host_stub_relay_is_energized());

    CHECK(door_set_latch_mode(false) == ESP_OK);
    return true;
}

void run_test(const char* name, bool (*fn)(void)) {
    ++g_tests_run;
    std::printf("[RUN ] %s\n", name);
    if (fn()) {
        std::printf("[PASS] %s\n", name);
    } else {
        ++g_tests_failed;
        std::printf("[FAIL] %s\n", name);
    }
}

}  // namespace

int main(void) {
    g_test_log_path = "tests_access_log_tmp.jsonl";

    run_test("unconfigured_pin_and_salted_sha256", test_unconfigured_pin_and_salted_sha256);
    run_test("separate_pin_and_admin_rate_limits", test_separate_pin_and_admin_rate_limits);
    run_test("admin_session_ttl_and_logout", test_admin_session_ttl_and_logout);
    run_test("schedule_boundaries_lockdown_and_override", test_schedule_boundaries_lockdown_and_override);
    run_test("relay_clamping_pulse_and_peek", test_relay_clamping_pulse_and_peek);
    run_test("logs_ring_buffer_and_csv", test_logs_ring_buffer_and_csv);
    run_test("backup_export_import_masks_secrets", test_backup_export_import_masks_secrets);
    run_test("face_access_streaming_and_policy", test_face_access_streaming_and_policy);

    face_access_deinit();
    host_stub_uart_push_rx_line("");
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    host_stub_shutdown_tasks();
    std::remove(g_test_log_path.c_str());
    std::remove((g_test_log_path + ".tmp").c_str());

    std::printf("\nSummary: %d/%d tests passed.\n", g_tests_run - g_tests_failed, g_tests_run);
    return (g_tests_failed == 0) ? 0 : 1;
}
