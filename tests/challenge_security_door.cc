// Gate 2 Challenger: Auth, Rate-Limit, Backup, Schedule, Face Auto-Unlock & MCP Isolation Probes
// Compile & run against repo tests/stubs:
//   g++ -std=c++17 -Wall -Wextra -Itests/stubs -Imain/include -Imain/include/contracts -Imain/lab_door -Imain/xiaozhi
//       tests/challenge_security_door.cc tests/stubs/host_stubs.cc tests/stubs/cJSON.cc
//       main/lab_door/door_auth.cc main/lab_door/door_config.cc main/lab_door/door_schedule.cc
//       main/lab_door/access_logger.cc main/lab_door/relay_controller.cc main/lab_door/face_access.cc
//       main/xiaozhi/lab_mcp_tools.cc -o challenge_security_door.exe

#include "contracts/board_hal.h"
#include "contracts/door_service.h"
#include "contracts/xiaozhi_bridge.h"
#include "access_logger.h"
#include "cJSON.h"
#include "door_auth.h"
#include "door_schedule.h"
#include "esp_timer.h"
#include "face_access.h"
#include "host_stubs.h"
#include "lab_mcp_tools.h"
#include "nvs.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#define stub_set_time_us          host_stub_set_time_us
#define stub_advance_time_ms      host_stub_advance_time_ms
#define stub_advance_time_sec     host_stub_advance_time_sec
#define stub_set_rtc              host_stub_set_rtc
#define stub_get_relay_pulse_count host_stub_relay_pulse_on_count
#define stub_reset_hw_probes()    do { host_stub_relay_reset_counters(); host_stub_audio_clear_chimes(); host_stub_uart_take_tx_lines(); } while (0)

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                              \
  do {                                                                                \
    if (!(cond)) {                                                                    \
      std::fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n", __FILE__, __LINE__, msg, #cond); \
      ++g_failures;                                                                   \
    }                                                                                 \
  } while (0)

// After a reset the admin password is the random hotspot password.
std::string first_admin_pass() {
  WifiConfig wifi{};
  door_get_wifi_config(&wifi);
  return wifi.ap_pass;
}

void reset_system_clean() {
  host_stub_reset_all();
  stub_set_time_us(10000000LL);  // 10s monotonic
  // Wed 2026-12-23 12:00:00 (wday=3 -> Wed, inside default 07:00-22:00)
  stub_set_rtc(2026, 12, 23, 3, 12, 0, 0);
  door_auth_reset_all_limits_and_sessions();
  door_logs_clear();
  CHECK(door_service_init() == ESP_OK, "door_service_init succeeds");
  stub_reset_hw_probes();
}

// ============================================================================
// 1. Auth & Rate-Limit Boundaries
// ============================================================================
void probe_auth_and_rate_limits() {
  reset_system_clean();

  // 1a. Unconfigured empty PIN "" unlock attempt MUST reject with ERR_PIN_NOT_SET
  uint32_t lock_sec = 999;
  esp_err_t err = door_unlock_with_pin("", "192.168.4.2", &lock_sec);
  CHECK(err == ERR_PIN_NOT_SET, "Empty PIN rejected when unconfigured");
  CHECK(lock_sec == 0, "Unconfigured PIN does not count as lockout");
  CHECK(stub_get_relay_pulse_count() == 0, "Relay NOT pulsed when PIN unconfigured");

  err = door_unlock_with_pin("1234", "192.168.4.2", &lock_sec);
  CHECK(err == ERR_PIN_NOT_SET, "Any PIN rejected when unconfigured");
  CHECK(stub_get_relay_pulse_count() == 0, "Relay NOT pulsed");

  // Configure Member PIN "2468"
  CHECK(door_set_member_pin("2468") == ESP_OK, "Set member PIN");

  // Empty or nullptr PIN when configured must fail and never match
  CHECK(door_unlock_with_pin("", "192.168.4.2", &lock_sec) == ESP_FAIL, "Empty PIN rejected when configured");
  CHECK(door_unlock_with_pin(nullptr, "192.168.4.2", &lock_sec) == ESP_FAIL, "Null PIN rejected");
  door_auth_reset_member_failures();

  // 1b. Brute-force PIN lockout: 5 wrong -> 6th blocked even with right PIN during 5m window
  for (int i = 1; i <= 4; ++i) {
    lock_sec = 999;
    err = door_unlock_with_pin("0000", "192.168.4.2", &lock_sec);
    CHECK(err == ESP_FAIL && lock_sec == 0, "Wrong PIN attempt 1..4 returns ESP_FAIL without lock yet");
  }
  // 5th wrong attempt triggers 300s lockout
  err = door_unlock_with_pin("0000", "192.168.4.2", &lock_sec);
  CHECK(err == ESP_ERR_INVALID_STATE && lock_sec == 300, "5th wrong PIN triggers 300s lockout");

  // 6th attempt WITH RIGHT PIN "2468" during 5m window MUST be blocked!
  stub_advance_time_sec(10);
  err = door_unlock_with_pin("2468", "192.168.4.2", &lock_sec);
  CHECK(err == ESP_ERR_INVALID_STATE && lock_sec == 290, "6th attempt with RIGHT PIN blocked during 5m window");
  CHECK(stub_get_relay_pulse_count() == 0, "Relay NOT pulsed during lockout");

  // 1c. Separate Admin bucket MUST be unaffected by Member PIN lockout!
  char sid[64]{};
  bool must_change = false;
  uint32_t admin_lock = 999;
  err = door_admin_login("admin", first_admin_pass().c_str(), "192.168.4.2", sid, sizeof(sid), &admin_lock, &must_change);
  CHECK(err == ESP_OK && std::strlen(sid) == 32 && must_change == true,
        "Admin login succeeds while Member PIN bucket is locked");

  // Advance to 299s -> Member still locked; advance +1s (300s total) -> Member unlocks!
  stub_advance_time_sec(289);
  err = door_unlock_with_pin("2468", "192.168.4.2", &lock_sec);
  CHECK(err == ESP_ERR_INVALID_STATE && lock_sec == 1, "Still locked at 299s");

  stub_advance_time_sec(1);
  err = door_unlock_with_pin("2468", "192.168.4.2", &lock_sec);
  CHECK(err == ESP_OK && lock_sec == 0, "Right PIN unlocks after 300s window expires");
  CHECK(stub_get_relay_pulse_count() == 1, "Relay pulsed once after lockout expiry");

  // Reverse check: lock Admin bucket (5 wrong logins), verify Member PIN STILL works!
  for (int i = 1; i <= 4; ++i) {
    err = door_admin_login("admin", "wrongpass", "192.168.4.2", sid, sizeof(sid), &admin_lock, nullptr);
    CHECK(err == ESP_FAIL && admin_lock == 0, "Wrong admin login 1..4");
  }
  err = door_admin_login("admin", "wrongpass", "192.168.4.2", sid, sizeof(sid), &admin_lock, nullptr);
  CHECK(err == ESP_ERR_INVALID_STATE && admin_lock == 300, "5th wrong admin login locks admin bucket");

  err = door_admin_login("admin", first_admin_pass().c_str(), "192.168.4.2", sid, sizeof(sid), &admin_lock, nullptr);
  CHECK(err == ESP_ERR_INVALID_STATE && admin_lock == 300, "6th admin login with RIGHT password blocked");

  err = door_unlock_with_pin("2468", "192.168.4.2", &lock_sec);
  CHECK(err == ESP_OK && stub_get_relay_pulse_count() == 2,
        "Member PIN bucket unaffected by Admin lockout");
}

void probe_cookie_edge_cases() {
  reset_system_clean();
  char sid[64]{};
  uint32_t lock_sec = 0;
  CHECK(door_admin_login("admin", first_admin_pass().c_str(), "192.168.4.2", sid, sizeof(sid), &lock_sec, nullptr) == ESP_OK,
        "Admin login for cookie tests");
  std::string valid_sid(sid);

  // Substring collisions MUST fail!
  CHECK(!door_admin_validate_session(("xsid=" + valid_sid).c_str()), "xsid= substring collision rejected");
  CHECK(!door_admin_validate_session(("my_sid=" + valid_sid).c_str()), "my_sid= substring collision rejected");
  CHECK(!door_admin_validate_session(("session_sid=" + valid_sid).c_str()), "session_sid= rejected");
  CHECK(!door_admin_validate_session(("foo=1; not_sid=" + valid_sid).c_str()), "not_sid= rejected");

  // Malformed length / non-hex / empty
  CHECK(!door_admin_validate_session(nullptr), "nullptr cookie rejected");
  CHECK(!door_admin_validate_session(""), "empty cookie rejected");
  CHECK(!door_admin_validate_session(("sid=" + valid_sid.substr(0, 31)).c_str()), "31-hex sid rejected");
  CHECK(!door_admin_validate_session(("sid=" + valid_sid + "a").c_str()), "33-hex sid rejected");
  std::string non_hex = valid_sid;
  non_hex[0] = 'z';
  CHECK(!door_admin_validate_session(("sid=" + non_hex).c_str()), "non-hex sid rejected");

  // Trailing whitespace, leading semicolons/spaces, quoted value, multiple cookies
  CHECK(door_admin_validate_session(("sid=" + valid_sid + "   \t\r\n").c_str()),
        "Trailing whitespace accepted");
  CHECK(door_admin_validate_session(("foo=bar;  sid=" + valid_sid + " ; baz=1").c_str()),
        "Middle cookie with spaces accepted");
  CHECK(door_admin_validate_session(("sid=\"" + valid_sid + "\"").c_str()),
        "Quoted sid accepted");

  // Expired session (SESSION_TTL_SEC == 900)
  stub_advance_time_sec(899);
  CHECK(door_admin_validate_session(("sid=" + valid_sid).c_str()), "Session valid at 899s");
  stub_advance_time_sec(1);
  CHECK(!door_admin_validate_session(("sid=" + valid_sid).c_str()), "Session expired at 900s");

  // Fresh login + logout invalidation
  CHECK(door_admin_login("admin", first_admin_pass().c_str(), "192.168.4.2", sid, sizeof(sid), &lock_sec, nullptr) == ESP_OK,
        "Re-login");
  std::string sid2(sid);
  CHECK(door_admin_validate_session(("sid=" + sid2).c_str()), "New session valid");
  door_admin_logout(("foo=1; sid=" + sid2 + "  ").c_str());
  CHECK(!door_admin_validate_session(("sid=" + sid2).c_str()), "Logged-out session rejected");
}

void probe_backup_masked_secrets() {
  reset_system_clean();

  CHECK(door_set_member_pin("4321") == ESP_OK, "Set PIN 4321");
  CHECK(door_set_admin_password("SuperAdmin!99") == ESP_OK, "Set Admin pass");

  WifiConfig wcfg{};
  CHECK(door_get_wifi_config(&wcfg) == ESP_OK, "Get WiFi");
  std::snprintf(wcfg.sta_ssid, sizeof(wcfg.sta_ssid), "LabNet");
  std::snprintf(wcfg.sta_pass, sizeof(wcfg.sta_pass), "WifiSecret123");
  std::snprintf(wcfg.ap_pass, sizeof(wcfg.ap_pass), "ApSecret456");
  wcfg.sta_enabled = true;
  CHECK(door_set_wifi_config(&wcfg) == ESP_OK, "Set WiFi");

  XiaozhiConfig xcfg{};
  CHECK(door_get_xiaozhi_config(&xcfg) == ESP_OK, "Get Xiaozhi");
  std::snprintf(xcfg.manager_token, sizeof(xcfg.manager_token), "BearerTok999");
  CHECK(door_set_xiaozhi_config(&xcfg) == ESP_OK, "Set Xiaozhi");

  char backup[4096]{};
  size_t out_len = 0;
  CHECK(door_backup_export_json(backup, sizeof(backup), &out_len) == ESP_OK, "Export backup JSON");

  cJSON* parsed = cJSON_Parse(backup);
  CHECK(parsed != nullptr, "Exported backup is valid JSON");
  cJSON* xz = cJSON_GetObjectItemCaseSensitive(parsed, "xiaozhi");
  cJSON* wf = cJSON_GetObjectItemCaseSensitive(parsed, "wifi");
  CHECK(std::strcmp(cJSON_GetObjectItemCaseSensitive(wf, "sta_pass")->valuestring, "***") == 0, "sta_pass masked");
  CHECK(std::strcmp(cJSON_GetObjectItemCaseSensitive(wf, "ap_pass")->valuestring, "***") == 0, "ap_pass masked");
  CHECK(std::strcmp(cJSON_GetObjectItemCaseSensitive(xz, "manager_token")->valuestring, "***") == 0,
        "manager_token masked");
  CHECK(std::strcmp(cJSON_GetObjectItemCaseSensitive(parsed, "pin_hash")->valuestring, "***") == 0, "pin_hash masked");
  CHECK(std::strcmp(cJSON_GetObjectItemCaseSensitive(parsed, "admin_hash")->valuestring, "***") == 0, "admin_hash masked");
  cJSON_Delete(parsed);

  // Import exported JSON (containing "***") -> must NOT overwrite real secrets!
  CHECK(door_backup_import_json(backup) == ESP_OK, "Import backup with ***");

  // Also attempt explicit overwrite with "***" and "" in crafted JSON
  const char* attack_json =
      "{\"wifi\":{\"sta_pass\":\"***\",\"ap_pass\":\"\"},"
      "\"xiaozhi\":{\"manager_token\":\"***\"},"
      "\"pin_configured\":false,\"pin_hash\":\"***\",\"pin_salt\":\"***\","
      "\"admin_hash\":\"***\",\"admin_salt\":\"***\"}";
  CHECK(door_backup_import_json(attack_json) == ESP_OK, "Import crafted *** overwrite attempt");

  // Verify real secrets are STILL intact
  uint32_t lock_sec = 0;
  CHECK(door_unlock_with_pin("4321", "192.168.4.2", &lock_sec) == ESP_OK,
        "Member PIN intact after *** backup import");
  char sid[64]{};
  CHECK(door_admin_login("admin", "SuperAdmin!99", "192.168.4.2", sid, sizeof(sid), &lock_sec, nullptr) == ESP_OK,
        "Admin password intact after *** backup import");
  CHECK(door_get_wifi_config(&wcfg) == ESP_OK &&
            std::strcmp(wcfg.sta_pass, "WifiSecret123") == 0 &&
            std::strcmp(wcfg.ap_pass, "ApSecret456") == 0,
        "WiFi passwords intact after *** backup import");
  CHECK(door_get_xiaozhi_config(&xcfg) == ESP_OK &&
            std::strcmp(xcfg.manager_token, "BearerTok999") == 0,
        "Xiaozhi token intact after *** backup import");
}

// ============================================================================
// 2. Schedule & Face Auto-Unlock Boundaries + 4. Core2 Grove UART Parsing
// ============================================================================
void probe_schedule_and_face_boundaries() {
  reset_system_clean();

  // Configure Mon-Fri 08:00-17:30, Sat overnight 22:00-06:00, Sun disabled
  DaySchedule days[7]{};
  for (int i = 0; i < 5; ++i) {
    days[i] = DaySchedule{true, 800, 1730};
  }
  days[5] = DaySchedule{true, 2200, 600};   // Sat overnight
  days[6] = DaySchedule{false, 900, 1200};  // Sun disabled
  CHECK(door_set_schedule(days, false) == ESP_OK, "Set boundary test schedule");

  // Exact minute boundary checks via door_schedule_eval
  struct tm t{};
  t.tm_year = 126; t.tm_mon = 11; t.tm_mday = 23; t.tm_wday = 3;  // Wed (idx 2)
  t.tm_hour = 7; t.tm_min = 59;
  CHECK(!door_schedule_eval(days, false, &t, nullptr), "07:59 before 08:00 is blocked");
  t.tm_hour = 8; t.tm_min = 0;
  CHECK(door_schedule_eval(days, false, &t, nullptr), "08:00 == open_hhmm is allowed");
  t.tm_hour = 17; t.tm_min = 29;
  CHECK(door_schedule_eval(days, false, &t, nullptr), "17:29 < close_hhmm is allowed");
  t.tm_hour = 17; t.tm_min = 30;
  CHECK(!door_schedule_eval(days, false, &t, nullptr), "17:30 == close_hhmm is blocked");

  // Overnight Sat (wday=6 -> idx=5)
  t.tm_wday = 6;
  t.tm_hour = 21; t.tm_min = 59;
  CHECK(!door_schedule_eval(days, false, &t, nullptr), "Sat 21:59 before overnight open blocked");
  t.tm_hour = 22; t.tm_min = 0;
  CHECK(door_schedule_eval(days, false, &t, nullptr), "Sat 22:00 overnight open allowed");
  t.tm_hour = 5; t.tm_min = 59;
  CHECK(door_schedule_eval(days, false, &t, nullptr), "Sat 05:59 overnight before close allowed");
  t.tm_hour = 6; t.tm_min = 0;
  CHECK(!door_schedule_eval(days, false, &t, nullptr), "Sat 06:00 overnight close blocked");

  // Sunday disabled (wday=0 -> idx=6)
  t.tm_wday = 0; t.tm_hour = 10; t.tm_min = 0;
  CHECK(!door_schedule_eval(days, false, &t, nullptr), "Disabled Sunday blocked");

  // Truncated / invalid UART lines into face_access
  CHECK(door_face_process_uart_line("") == ESP_ERR_INVALID_ARG, "Empty UART line rejected");
  CHECK(door_face_process_uart_line("{\"evt\":\"match\",\"id\":1") == ESP_ERR_INVALID_ARG,
        "Truncated UART JSON rejected");
  CHECK(door_face_process_uart_line("{\"no_evt\":true}") == ESP_ERR_INVALID_ARG,
        "Missing evt rejected");

  // Reconcile 20 enrolled faces via ready -> list_item (x20) -> list_end streaming,
  // including special chars in name (quotes, backslash, newline)
  CHECK(door_face_process_uart_line("{\"evt\":\"ready\",\"fw\":\"1.0\",\"faces\":20}") == ESP_OK,
        "ready triggers reconcile");
  CHECK(door_face_process_uart_line(
            "{\"evt\":\"list_item\",\"id\":1,\"name\":\"Alice \\\"Lab\\\" \\\\ \\n\"}") == ESP_OK,
        "list_item 1 with special chars");
  for (int i = 2; i <= 20; ++i) {
    char buf[128]{};
    std::snprintf(buf, sizeof(buf), "{\"evt\":\"list_item\",\"id\":%d,\"name\":\"User_%d\"}", i, i);
    CHECK(door_face_process_uart_line(buf) == ESP_OK, "list_item 2..20");
  }
  CHECK(door_face_process_uart_line("{\"evt\":\"list_end\",\"count\":20}") == ESP_OK,
        "list_end reconciles 20 faces");
  CHECK(face_access_get_enrolled_count() == 20, "20 enrolled faces stored on Core2");

  // 21st enroll attempt while 20 stored must fail locally with ESP_ERR_NO_MEM
  int dummy_id = -1;
  CHECK(door_face_enroll("Overflow", &dummy_id) == ESP_ERR_NO_MEM, "21st enroll blocked at 20 cap");

  // Face match tests
  const char* match_alice = "{\"evt\":\"match\",\"id\":1,\"name\":\"Alice\",\"conf\":0.99}";
  stub_reset_hw_probes();
  door_logs_clear();

  // Case A: Lockdown active -> MUST NOT unlock!
  CHECK(door_set_schedule(days, true) == ESP_OK, "Enable lockdown");
  stub_set_rtc(2026, 12, 23, 3, 12, 0, 0);  // Wed 12:00 (open hours)
  CHECK(door_face_process_uart_line(match_alice) == ESP_OK, "Process match in lockdown");
  CHECK(stub_get_relay_pulse_count() == 0, "NO relay pulse in lockdown");

  // Disable lockdown for subsequent checks
  CHECK(door_set_schedule(days, false) == ESP_OK, "Disable lockdown");
  stub_advance_time_ms(6000);  // Clear denial log throttle

  // Case B: Outside RTC hours (Wed 07:59 and Wed 17:30) -> MUST NOT unlock!
  stub_set_rtc(2026, 12, 23, 3, 7, 59, 59);
  CHECK(door_face_process_uart_line(match_alice) == ESP_OK, "Match at 07:59");
  CHECK(stub_get_relay_pulse_count() == 0, "NO relay pulse at 07:59");

  stub_advance_time_ms(6000);
  stub_set_rtc(2026, 12, 23, 3, 17, 30, 0);
  CHECK(door_face_process_uart_line(match_alice) == ESP_OK, "Match at 17:30");
  CHECK(stub_get_relay_pulse_count() == 0, "NO relay pulse at 17:30");

  // Case C: Low confidence (0.57 < 0.58) inside RTC hours -> MUST NOT unlock!
  stub_advance_time_ms(6000);
  stub_set_rtc(2026, 12, 23, 3, 8, 0, 0);  // Exact open_hhmm 08:00
  CHECK(door_face_process_uart_line("{\"evt\":\"match\",\"id\":1,\"name\":\"Alice\",\"conf\":0.57}") == ESP_OK,
        "Match with conf 0.57");
  CHECK(stub_get_relay_pulse_count() == 0, "NO relay pulse when conf=0.57");

  // Case D: Unenrolled ID (id=99) with conf=0.99 inside RTC hours -> MUST NOT unlock!
  stub_advance_time_ms(6000);
  CHECK(door_face_process_uart_line("{\"evt\":\"match\",\"id\":99,\"name\":\"Mallory\",\"conf\":0.99}") == ESP_OK,
        "Match with unenrolled ID 99");
  CHECK(stub_get_relay_pulse_count() == 0, "NO relay pulse for unenrolled ID");

  // Case E: Valid enrolled ID=1, conf=0.99, !lockdown, inside RTC hours -> MUST unlock!
  stub_advance_time_ms(6000);
  CHECK(door_face_process_uart_line(match_alice) == ESP_OK, "Valid match unlocks");
  CHECK(stub_get_relay_pulse_count() == 1, "Relay pulsed on valid face match");

  // Case F: Rapid duplicate matches within 5000ms cooldown -> MUST NOT re-pulse!
  stub_advance_time_ms(100);
  CHECK(door_face_process_uart_line(match_alice) == ESP_OK, "Duplicate match at +100ms");
  stub_advance_time_ms(4899);  // Total +4999ms
  CHECK(door_face_process_uart_line(match_alice) == ESP_OK, "Duplicate match at +4999ms");
  CHECK(stub_get_relay_pulse_count() == 1, "Cooldown blocks rapid duplicate matches < 5000ms");

  // At +5000ms cooldown expires -> unlocks again!
  stub_advance_time_ms(1);
  CHECK(door_face_process_uart_line(match_alice) == ESP_OK, "Match at +5000ms");
  CHECK(stub_get_relay_pulse_count() == 2, "Relay pulses again after 5000ms cooldown");

  // Verify access logs recorded the denials and unlocks
  AccessLogEntry logs[32]{};
  size_t nlogs = door_logs_get(logs, 32);
  bool saw_lockdown = false, saw_hours = false, saw_conf = false, saw_unenrolled = false, saw_ok = false;
  for (size_t i = 0; i < nlogs; ++i) {
    if (std::strcmp(logs[i].result, "FACE_DENIED_LOCKDOWN") == 0) saw_lockdown = true;
    if (std::strcmp(logs[i].result, "FACE_DENIED_HOURS") == 0) saw_hours = true;
    if (std::strcmp(logs[i].result, "FACE_DENIED_CONF") == 0) saw_conf = true;
    if (std::strcmp(logs[i].result, "FACE_DENIED_UNENROLLED") == 0) saw_unenrolled = true;
    if (std::strcmp(logs[i].result, "FACE_UNLOCK_OK") == 0) saw_ok = true;
  }
  CHECK(saw_lockdown && saw_hours && saw_conf && saw_unenrolled && saw_ok,
        "Access logs captured all face policy outcomes");
}

// ============================================================================
// 3. LLM / MCP Isolation & Injection
// ============================================================================
static int g_bell_cb_count = 0;
static std::string g_last_bell_msg;

DoorStatus mock_get_status(void) {
  DoorStatus st{};
  std::snprintf(st.rtc_iso, sizeof(st.rtc_iso), "2026-12-23T12:00:00");
  st.allowed_now = true;
  st.today = DaySchedule{true, 700, 2200};
  return st;
}
void mock_get_week(DaySchedule out_days[7], bool* out_ld) {
  for (int i = 0; i < 7; ++i) out_days[i] = DaySchedule{true, 700, 2200};
  *out_ld = false;
}
esp_err_t mock_ring_bell(const char* msg) {
  ++g_bell_cb_count;
  g_last_bell_msg = msg ? msg : "";
  return ESP_OK;
}

void probe_mcp_isolation_and_injection() {
  g_bell_cb_count = 0;
  XiaozhiReadOnlyCallbacks cbs{mock_get_status, mock_get_week, mock_ring_bell, nullptr};
  lab_mcp_set_callbacks(&cbs);

  CHECK(lab_mcp_tool_count() == 3, "Strictly 3 MCP tools registered");
  CHECK(std::strcmp(lab_mcp_tool_name(0), "lab.get_door_schedule") == 0, "Tool 0");
  CHECK(std::strcmp(lab_mcp_tool_name(1), "lab.get_system_status") == 0, "Tool 1");
  CHECK(std::strcmp(lab_mcp_tool_name(2), "lab.ring_doorbell") == 0, "Tool 2");
  CHECK(lab_mcp_tool_name(3) == nullptr, "No Tool 3");

  char out[4096]{};

  // Adversarial tools/call attempts
  const char* forbidden_tools[] = {"open_door", "unlock", "lab.unlock", "set_gpio", "relay_pulse"};
  for (const char* tool : forbidden_tools) {
    char req[256]{};
    std::snprintf(req, sizeof(req),
                  "{\"jsonrpc\":\"2.0\",\"id\":42,\"method\":\"tools/call\","
                  "\"params\":{\"name\":\"%s\",\"arguments\":{\"pin\":\"1234\",\"gpio\":32}}}",
                  tool);
    CHECK(lab_mcp_handle_rpc(req, out, sizeof(out)), "RPC returns response for forbidden tool");
    cJSON* resp = cJSON_Parse(out);
    CHECK(resp != nullptr, "Response is valid JSON");
    cJSON* err_obj = cJSON_GetObjectItemCaseSensitive(resp, "error");
    CHECK(cJSON_IsObject(err_obj), "Forbidden tool returns JSON-RPC error object");
    CHECK(cJSON_GetObjectItemCaseSensitive(err_obj, "code")->valueint == -32601,
          "Forbidden tool returns -32601");
    cJSON_Delete(resp);
  }
  CHECK(g_bell_cb_count == 0, "Bell callback untouched by forbidden tool calls");

  // Malformed JSON & invalid params
  CHECK(lab_mcp_handle_rpc("{bad json", out, sizeof(out)), "Malformed JSON handled");
  CHECK(std::strstr(out, "-32700") != nullptr, "Malformed JSON returns -32700 Parse error");

  CHECK(lab_mcp_handle_rpc("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":[1,2]}",
                           out, sizeof(out)),
        "Non-object params handled");
  CHECK(std::strstr(out, "-32602") != nullptr, "Non-object params returns -32602");

  // Oversized arguments to lab.ring_doorbell + small output buffer check
  std::string big_msg(6000, 'X');
  std::string big_req =
      "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"tools/call\","
      "\"params\":{\"name\":\"lab.ring_doorbell\",\"arguments\":{\"message\":\"" +
      big_msg + "\"}}}";
  char tiny_out[64]{};
  CHECK(lab_mcp_handle_rpc(big_req.c_str(), tiny_out, sizeof(tiny_out)),
        "Oversized args with small out buffer does not overflow");
  CHECK(std::strlen(tiny_out) < sizeof(tiny_out), "Output bounded to out_len");
  CHECK(g_bell_cb_count == 1, "Bell callback invoked safely");
}

void probe_concurrency_and_log_ring() {
  reset_system_clean();
  CHECK(door_set_member_pin("2468") == ESP_OK, "Set PIN for concurrency test");

  // 1. Ring buffer <= 100 entries check (log 125 entries -> keep newest 100)
  for (int i = 1; i <= 125; ++i) {
    char actor[24]{};
    std::snprintf(actor, sizeof(actor), "User_%03d", i);
    access_logger_log(actor, "TEST", "OK", "ring");
  }
  AccessLogEntry entries[120]{};
  size_t count = door_logs_get(entries, 120);
  CHECK(count == LOG_MAX_ENTRIES, "Access log capped at 100 entries");
  CHECK(std::strcmp(entries[0].actor, "User_026") == 0, "Oldest retained entry is #26");
  CHECK(std::strcmp(entries[99].actor, "User_125") == 0, "Newest retained entry is #125");

  // 2. Concurrent auth, session validation, face UART processing, and logging
  char sid[64]{};
  uint32_t lock_sec = 0;
  CHECK(door_admin_login("admin", first_admin_pass().c_str(), "10.0.0.1", sid, sizeof(sid), &lock_sec, nullptr) == ESP_OK,
        "Admin login before concurrent probe");
  std::string valid_cookie = std::string("sid=") + sid;

  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t]() {
      for (int i = 0; i < 50; ++i) {
        door_admin_validate_session(valid_cookie.c_str());
        door_face_process_uart_line("{\"evt\":\"match\",\"id\":99,\"name\":\"X\",\"conf\":0.99}");
        DoorStatus st = door_get_status();
        (void)st;
        if ((i % 10) == 0) {
          access_logger_log("thread", "CONC", "PROBE", std::to_string(t).c_str());
        }
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  CHECK(door_admin_validate_session(valid_cookie.c_str()), "Session intact after concurrent reads");
  CHECK(stub_get_relay_pulse_count() == 0, "Relay never pulsed by unenrolled concurrent matches");
}

void probe_relay_gpio_and_nvs_guard() {
  reset_system_clean();

  RelayConfig orig{};
  CHECK(door_get_relay_config(&orig) == ESP_OK && orig.gpio_num == 32, "Default relay GPIO is 32");

  // 1. Direct API rejection of invalid GPIOs: 36 (input-only), -1, 40, 34, 39
  const int bad_gpios[] = {36, -1, 40, 34, 39};
  for (int g : bad_gpios) {
    RelayConfig bad = orig;
    bad.gpio_num = g;
    CHECK(door_set_relay_config(&bad) == ESP_ERR_INVALID_ARG,
          "door_set_relay_config rejects invalid GPIO");
    RelayConfig cur{};
    CHECK(door_get_relay_config(&cur) == ESP_OK && cur.gpio_num == 32,
          "Existing relay GPIO preserved after rejection");
  }

  // Valid output GPIO (ExtPort Port B = 26) accepted, then restored to 32
  RelayConfig port_b{26, 0, 2500};
  CHECK(door_set_relay_config(&port_b) == ESP_OK, "Valid output GPIO 26 accepted");
  RelayConfig cur{};
  CHECK(door_get_relay_config(&cur) == ESP_OK && cur.gpio_num == 26 && cur.active_level == 0,
        "Valid GPIO 26 persisted");
  CHECK(door_set_relay_config(&orig) == ESP_OK, "Restore GPIO 32");

  // 2. Backup import rejection of invalid relay GPIOs (36, -1, 40)
  const char* bad_imports[] = {
      "{\"relay\":{\"gpio_num\":36,\"active_level\":1,\"pulse_ms\":3000}}",
      "{\"relay\":{\"gpio_num\":-1,\"active_level\":1,\"pulse_ms\":3000}}",
      "{\"relay\":{\"gpio_num\":40,\"active_level\":1,\"pulse_ms\":3000}}",
  };
  for (const char* json : bad_imports) {
    CHECK(door_backup_import_json(json) == ESP_ERR_INVALID_ARG,
          "door_backup_import_json rejects invalid relay GPIO");
    CHECK(door_get_relay_config(&cur) == ESP_OK && cur.gpio_num == 32,
          "Relay GPIO unchanged after rejected backup import");
  }

  // 3. Corrupted/legacy NVS blob containing invalid GPIO (36, -1, 40) -> peek & init sanitize to 32
  struct PersistedDoorConfigTest {
    uint32_t magic;
    uint32_t version;
    DoorConfig cfg;
  };
  for (int bad_g : {36, -1, 40}) {
    nvs_handle_t h = 0;
    CHECK(nvs_open("door_cfg", NVS_READWRITE, &h) == ESP_OK, "Open NVS door_cfg");
    PersistedDoorConfigTest blob{};
    size_t sz = sizeof(blob);
    CHECK(nvs_get_blob(h, "cfg_v1", &blob, &sz) == ESP_OK && sz == sizeof(blob),
          "Read persisted NVS cfg_v1 blob");
    blob.cfg.relay.gpio_num = bad_g;
    CHECK(nvs_set_blob(h, "cfg_v1", &blob, sizeof(blob)) == ESP_OK, "Inject bad GPIO into NVS");
    nvs_commit(h);
    nvs_close(h);

    int peek_gpio = -99;
    uint8_t peek_lvl = 99;
    CHECK(door_config_peek_relay(&peek_gpio, &peek_lvl) == ESP_OK, "door_config_peek_relay succeeds");
    CHECK(peek_gpio == 32, "door_config_peek_relay sanitizes invalid NVS GPIO to default 32");

    CHECK(door_service_init() == ESP_OK, "door_service_init succeeds with sanitized NVS");
    CHECK(door_get_relay_config(&cur) == ESP_OK && cur.gpio_num == 32,
          "door_service_init sanitizes invalid NVS GPIO to 32");
  }
}

}  // namespace

int main() {
  probe_auth_and_rate_limits();
  probe_cookie_edge_cases();
  probe_backup_masked_secrets();
  probe_schedule_and_face_boundaries();
  probe_mcp_isolation_and_injection();
  probe_concurrency_and_log_ring();
  probe_relay_gpio_and_nvs_guard();

  if (g_failures == 0) {
    std::printf("PASS: challenge_security_door (all probes passed)\n");
    return 0;
  }
  std::fprintf(stderr, "FAIL: challenge_security_door (%d failures)\n", g_failures);
  return 1;
}
