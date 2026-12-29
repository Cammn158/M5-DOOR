#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "cJSON.h"
#include "contracts/board_hal.h"
#include "contracts/door_service.h"
#include "contracts/xiaozhi_bridge.h"
#include "door_policy.h"
#include "face_intent_gate.h"
#include "face_store.h"
#include "grove_uart_proto.h"
#include "host_stubs.h"
#include "lab_mcp_tools.h"
#include "ota_manager.h"
#include "server_agent_sync.h"
#include "xiaozhi_client.h"

namespace {

int g_tests_run = 0;
int g_tests_failed = 0;

#define CHECK(cond)                                                                              \
    do {                                                                                         \
        if (!(cond)) {                                                                           \
            std::fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
            return false;                                                                        \
        }                                                                                        \
    } while (0)

int g_bell_calls = 0;
std::string g_last_bell_msg;
bool g_bell_cooldown = false;
XiaozhiState g_last_cb_state = XiaozhiState::Idle;
std::string g_last_cb_subtitle;

DoorStatus mock_get_status(void) {
    DoorStatus st{};
    std::snprintf(st.rtc_iso, sizeof(st.rtc_iso), "2026-12-23T10:15:00");
    st.allowed_now = true;
    st.lockdown = false;
    st.today = DaySchedule{true, 700, 2200};
    st.sta_connected = true;
    std::snprintf(st.sta_ip, sizeof(st.sta_ip), "192.168.1.50");
    st.xiaozhi_connected = true;
    st.cam_online = true;
    st.enrolled_faces = 3;
    return st;
}

void mock_get_week_schedule(DaySchedule out_days[7], bool* out_lockdown) {
    for (int i = 0; i < 6; ++i) {
        out_days[i] = DaySchedule{true, 700, 2200};
    }
    out_days[6] = DaySchedule{false, 800, 1700};
    if (out_lockdown) {
        *out_lockdown = false;
    }
}

esp_err_t mock_ring_doorbell(const char* message) {
    if (g_bell_cooldown) {
        return ESP_ERR_INVALID_STATE;
    }
    ++g_bell_calls;
    g_last_bell_msg = message ? message : "";
    return ESP_OK;
}

void mock_on_state_change(XiaozhiState state, const char* subtitle) {
    g_last_cb_state = state;
    g_last_cb_subtitle = subtitle ? subtitle : "";
}

bool wait_until(const std::function<bool()>& pred, int max_ms = 500) {
    for (int i = 0; i < max_ms; i += 5) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

bool test_mcp_strictly_three_readonly_tools(void) {
    g_bell_calls = 0;
    g_last_bell_msg.clear();
    g_bell_cooldown = false;

    XiaozhiReadOnlyCallbacks cbs{};
    cbs.get_status = mock_get_status;
    cbs.get_week_schedule = mock_get_week_schedule;
    cbs.ring_doorbell = mock_ring_doorbell;
    cbs.on_state_change = mock_on_state_change;
    lab_mcp_set_callbacks(&cbs);

    CHECK(lab_mcp_tool_count() == 3);
    CHECK(std::strcmp(lab_mcp_tool_name(0), "lab.get_door_schedule") == 0);
    CHECK(std::strcmp(lab_mcp_tool_name(1), "lab.get_system_status") == 0);
    CHECK(std::strcmp(lab_mcp_tool_name(2), "lab.ring_doorbell") == 0);
    CHECK(lab_mcp_tool_name(3) == nullptr);

    char out[4096]{};
    // notifications/initialized returns false (no response)
    CHECK(!lab_mcp_handle_rpc("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}", out, sizeof(out)));

    // tools/list returns strictly 3 tools and no unlock tool
    CHECK(lab_mcp_handle_rpc("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}", out, sizeof(out)));
    cJSON* resp = cJSON_Parse(out);
    CHECK(resp != nullptr);
    cJSON* result = cJSON_GetObjectItemCaseSensitive(resp, "result");
    cJSON* tools = cJSON_GetObjectItemCaseSensitive(result, "tools");
    CHECK(cJSON_IsArray(tools));
    CHECK(cJSON_GetArraySize(tools) == 3);
    CHECK(std::strstr(out, "unlock") == nullptr);
    CHECK(std::strstr(out, "open_door") == nullptr);
    cJSON_Delete(resp);

    // Call lab.get_door_schedule
    CHECK(lab_mcp_handle_rpc(
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"lab.get_door_schedule\",\"arguments\":{}}}",
        out, sizeof(out)));
    {
        cJSON* sched_resp = cJSON_Parse(out);
        CHECK(sched_resp != nullptr);
        cJSON* res = cJSON_GetObjectItemCaseSensitive(sched_resp, "result");
        cJSON* content = cJSON_GetObjectItemCaseSensitive(res, "content");
        cJSON* first = cJSON_GetArrayItem(content, 0);
        cJSON* txt = cJSON_GetObjectItemCaseSensitive(first, "text");
        CHECK(cJSON_IsString(txt) && txt->valuestring != nullptr);
        CHECK(std::strstr(txt->valuestring, "\"week\"") != nullptr);
        CHECK(std::strstr(txt->valuestring, "\"lockdown\":false") != nullptr);
        cJSON_Delete(sched_resp);
    }

    // Call lab.get_system_status
    CHECK(lab_mcp_handle_rpc(
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"lab.get_system_status\",\"arguments\":{}}}",
        out, sizeof(out)));
    CHECK(std::strstr(out, "2026-12-23T10:15:00") != nullptr);
    CHECK(std::strstr(out, "cam_online") != nullptr);

    // Call lab.ring_doorbell
    CHECK(lab_mcp_handle_rpc(
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"lab.ring_doorbell\",\"arguments\":{\"message\":\"Delivery\"}}}",
        out, sizeof(out)));
    CHECK(g_bell_calls == 1);
    CHECK(g_last_bell_msg == "Delivery");
    CHECK(std::strstr(out, "doorbell_rung") != nullptr);

    // Reject unlock/relay tool calls with JSON-RPC -32601 error
    const char* forbidden[] = {"lab.unlock_door", "open_door", "relay.pulse", "door.override"};
    for (const char* tool_name : forbidden) {
        char req[256]{};
        std::snprintf(req, sizeof(req),
                      "{\"jsonrpc\":\"2.0\",\"id\":99,\"method\":\"tools/call\",\"params\":{\"name\":\"%s\",\"arguments\":{}}}",
                      tool_name);
        CHECK(lab_mcp_handle_rpc(req, out, sizeof(out)));
        cJSON* err_resp = cJSON_Parse(out);
        CHECK(err_resp != nullptr);
        cJSON* err_obj = cJSON_GetObjectItemCaseSensitive(err_resp, "error");
        CHECK(cJSON_IsObject(err_obj));
        cJSON* code = cJSON_GetObjectItemCaseSensitive(err_obj, "code");
        CHECK(cJSON_IsNumber(code) && code->valueint == -32601);
        cJSON_Delete(err_resp);
    }
    return true;
}

bool test_touch_machine_and_bridge_offline_online_bargein(void) {
    // Pure unit checks on XiaozhiTouchMachine
    {
        XiaozhiTouchMachine tm;
        auto p1 = tm.on_press(XiaozhiState::Idle);
        CHECK(!p1.barge_in_stopped);
        uint32_t gen = tm.generation();
        // Release before hold timer (<150ms)
        auto r1 = tm.on_release(XiaozhiState::Idle, true);
        CHECK(!r1.stop_listening);
        // Stale timer firing after release must be ignored
        auto t_stale = tm.on_hold_timer(gen, true);
        CHECK(!t_stale.play_touch_chime);
        CHECK(!t_stale.start_listening);
    }

    // Integration checks with xiaozhi_bridge_init + worker task + mock WS
    host_stub_reset_all();
    XiaozhiReadOnlyCallbacks cbs{};
    cbs.get_status = mock_get_status;
    cbs.get_week_schedule = mock_get_week_schedule;
    cbs.ring_doorbell = mock_ring_doorbell;
    cbs.on_state_change = mock_on_state_change;

    CHECK(xiaozhi_bridge_init(&cbs) == ESP_OK);
    CHECK(xiaozhi_get_state() == XiaozhiState::Idle);
    CHECK(!xiaozhi_is_connected());

    // 1. Brief tap (<150ms): no TouchHold chime, stays Idle
    host_stub_audio_clear_chimes();
    xiaozhi_on_touch_press();
    host_stub_advance_time_ms(100);
    xiaozhi_on_touch_release();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(host_stub_audio_chimes().empty());
    CHECK(xiaozhi_get_state() == XiaozhiState::Idle);
    CHECK(host_stub_audio_mode() == AudioMode::Idle);

    // 2. Hold >= 150ms while offline -> plays TouchHold chime locally + shows offline notice
    host_stub_audio_clear_chimes();
    xiaozhi_on_touch_press();
    host_stub_advance_time_ms(160);
    CHECK(wait_until([&]() { return !host_stub_audio_chimes().empty(); }));
    CHECK(host_stub_audio_chimes().back() == ChimeType::TouchHold);
    CHECK(xiaozhi_get_state() == XiaozhiState::Idle);
    CHECK(g_last_cb_subtitle.find("Offline") != std::string::npos);
    xiaozhi_on_touch_release();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // 3. Connect WS + hello ack -> Hold >= 150ms starts Listening; Release stops Listening
    CHECK(xiaozhi_apply_runtime_config("https://aclab-3.tail700392.ts.net/xiaozhi/ota/",
                                       "wss://aclab-3.tail700392.ts.net/xiaozhi/v1/",
                                       85, 90) == ESP_OK);
    CHECK(wait_until([&]() {
        host_stub_ws_simulate_connected();
        auto sent = host_stub_ws_take_sent();
        for (const auto& f : sent) {
            if (!f.is_binary && f.text.find("\"hello\"") != std::string::npos) return true;
        }
        return false;
    }));
    CHECK(host_stub_audio_volume() == 85);
    CHECK(host_stub_lcd_brightness() == 90);

    host_stub_ws_simulate_text("{\"type\":\"hello\",\"session_id\":\"sess-1\",\"audio_params\":{\"format\":\"pcm\"}}");
    CHECK(xiaozhi_is_connected());

    host_stub_audio_clear_chimes();
    xiaozhi_on_touch_press();
    host_stub_advance_time_ms(160);
    CHECK(wait_until([&]() { return xiaozhi_get_state() == XiaozhiState::Listening; }));
    CHECK(host_stub_audio_chimes().back() == ChimeType::TouchHold);
    CHECK(host_stub_audio_mode() == AudioMode::RxMic);

    xiaozhi_on_touch_release();
    CHECK(wait_until([&]() { return xiaozhi_get_state() == XiaozhiState::Idle; }));
    CHECK(host_stub_audio_mode() == AudioMode::Idle);

    auto ws_msgs = host_stub_ws_take_sent();
    bool saw_start = false, saw_stop = false;
    for (const auto& f : ws_msgs) {
        if (!f.is_binary && f.text.find("\"listen\"") != std::string::npos && f.text.find("\"start\"") != std::string::npos) saw_start = true;
        if (!f.is_binary && f.text.find("\"listen\"") != std::string::npos && f.text.find("\"stop\"") != std::string::npos) saw_stop = true;
    }
    CHECK(saw_start && saw_stop);

    // 4. Barge-in during Speaking
    host_stub_ws_simulate_text("{\"type\":\"tts\",\"state\":\"start\"}");
    CHECK(xiaozhi_get_state() == XiaozhiState::Speaking);
    CHECK(host_stub_audio_mode() == AudioMode::TxSpeaker);

    xiaozhi_on_touch_press();
    CHECK(xiaozhi_get_state() == XiaozhiState::Idle);
    CHECK(host_stub_audio_mode() == AudioMode::Idle);
    ws_msgs = host_stub_ws_take_sent();
    bool saw_abort = false;
    for (const auto& f : ws_msgs) {
        if (!f.is_binary && f.text.find("\"abort\"") != std::string::npos && f.text.find("\"barge_in\"") != std::string::npos) {
            saw_abort = true;
        }
    }
    CHECK(saw_abort);
    xiaozhi_on_touch_release();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // Disconnect WS -> xiaozhi_is_connected() returns false again
    host_stub_ws_simulate_disconnected();
    CHECK(!xiaozhi_is_connected());

    // 5. OTA metadata & Agent Sync HTTP contract
    host_stub_http_set_handler([](const HostHttpCall& call) -> HostHttpMockReply {
        HostHttpMockReply rep{};
        rep.err = ESP_OK;
        rep.status = 200;
        if (call.url.find("/ota") != std::string::npos) {
            rep.body = "{\"websocket\":{\"url\":\"wss://lan.local/ws\",\"token\":\"tok123\"},\"activation\":{\"code\":\"889900\"}}";
        } else {
            rep.body = "{\"ok\":true}";
        }
        return rep;
    });

    XiaozhiOtaInfo ota{};
    CHECK(ota_fetch_metadata("https://aclab-3.tail700392.ts.net", nullptr, &ota) == ESP_OK);
    CHECK(ota.has_websocket && std::strcmp(ota.ws_url, "wss://lan.local/ws") == 0);
    CHECK(ota.has_activation && std::strcmp(ota.activation_code, "889900") == 0);

    CHECK(xiaozhi_sync_agent_settings("https://aclab-3.tail700392.ts.net",
                                      "mgr-secret", "agent-01", "voice-vi", "Be helpful") == ESP_OK);
    auto calls = host_stub_http_calls();
    CHECK(!calls.empty());
    CHECK(calls.back().auth_header == "Bearer mgr-secret");
    CHECK(calls.back().body.find("voice-vi") != std::string::npos);
    return true;
}

class MemoryPersistBackend final : public atoms3r::IFacePersistBackend {
public:
    bool LoadAll(std::vector<atoms3r::FaceEntry>& out_entries, int& out_next_id) override {
        out_entries = saved_;
        out_next_id = next_id_;
        return true;
    }
    bool SaveEntry(const atoms3r::FaceEntry& entry, int next_id) override {
        for (auto& e : saved_) {
            if (e.id == entry.id) { e = entry; next_id_ = next_id; return true; }
        }
        saved_.push_back(entry);
        next_id_ = next_id;
        return true;
    }
    bool DeleteEntry(int id) override {
        for (auto it = saved_.begin(); it != saved_.end(); ++it) {
            if (it->id == id) { saved_.erase(it); return true; }
        }
        return false;
    }
    bool ClearAll(int next_id) override {
        saved_.clear();
        next_id_ = next_id;
        return true;
    }
private:
    std::vector<atoms3r::FaceEntry> saved_;
    int next_id_ = 1;
};

bool test_atoms3r_face_store_and_grove_uart_proto(void) {
    MemoryPersistBackend backend;
    atoms3r::FaceStore store;
    CHECK(store.Init(&backend));

    // Orthogonal unit vectors in 4D for deterministic cosine similarity tests
    const float emb_alice[4] = {3.0f, 4.0f, 0.0f, 0.0f};   // norm 5 -> (0.6, 0.8, 0, 0)
    const float emb_bob[4]   = {0.0f, 0.0f, 1.0f, 0.0f};
    const float probe_alice[4] = {0.62f, 0.78f, 0.05f, 0.0f};
    const float probe_stranger[4] = {0.0f, 0.0f, 0.0f, 1.0f};

    int id1 = 0, id2 = 0;
    CHECK(store.Enroll("Alice", emb_alice, 4, &id1) == atoms3r::EnrollStatus::Ok);
    CHECK(store.Enroll("Bob", emb_bob, 4, &id2) == atoms3r::EnrollStatus::Ok);
    CHECK(store.Count() == 2);

    auto m_ok = store.Match(probe_alice, 4, 0.75f);
    CHECK(m_ok.matched);
    CHECK(m_ok.id == id1);
    CHECK(std::strcmp(m_ok.name, "Alice") == 0);
    CHECK(m_ok.conf >= 0.99f);

    auto m_no = store.Match(probe_stranger, 4, 0.75f);
    CHECK(!m_no.matched);
    CHECK(m_no.conf < 0.75f);

    // Reload from persistence backend
    atoms3r::FaceStore reloaded;
    CHECK(reloaded.Init(&backend));
    CHECK(reloaded.Count() == 2);
    CHECK(reloaded.Match(probe_alice, 4, 0.75f).id == id1);

    // GroveUartProto streaming list_item / list_end + chunked FeedBytes + delete + enroll
    std::vector<std::string> tx_lines;
    atoms3r::GroveUartProto proto(
        reloaded,
        [&](const std::string& line) { tx_lines.push_back(line); },
        [&](const std::string& name) {
            int eid = 0;
            const float emb_new[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            if (reloaded.Enroll(name.c_str(), emb_new, 4, &eid) == atoms3r::EnrollStatus::Ok) {
                tx_lines.push_back(atoms3r::GroveUartProto::FormatEnrolledOk(eid, name.c_str()));
            } else {
                tx_lines.push_back(atoms3r::GroveUartProto::FormatEnrolledErr("full"));
            }
        });

    proto.SendReady();
    CHECK(tx_lines.size() == 1);
    CHECK(tx_lines[0] == std::string("{\"evt\":\"ready\",\"fw\":\"") + atoms3r::kFirmwareVersion + "\",\"faces\":2}\n");

    tx_lines.clear();
    const std::string chunk1 = "{\"cmd\":\"pi";
    const std::string chunk2 = "ng\"}\r\n{\"cmd\":\"list\"}\n";
    proto.FeedBytes(reinterpret_cast<const uint8_t*>(chunk1.data()), chunk1.size());
    CHECK(tx_lines.empty());
    proto.FeedBytes(reinterpret_cast<const uint8_t*>(chunk2.data()), chunk2.size());

    CHECK(tx_lines.size() == 4);
    CHECK(tx_lines[0] == std::string("{\"evt\":\"pong\",\"fw\":\"") + atoms3r::kFirmwareVersion + "\",\"faces\":2}\n");
    CHECK(tx_lines[1] == "{\"evt\":\"list_item\",\"id\":1,\"name\":\"Alice\"}\n");
    CHECK(tx_lines[2] == "{\"evt\":\"list_item\",\"id\":2,\"name\":\"Bob\"}\n");
    CHECK(tx_lines[3] == "{\"evt\":\"list_end\",\"count\":2}\n");

    // Enroll up to kDoorMaxFaces (20) and verify 21st returns "full"
    tx_lines.clear();
    for (int i = 3; i <= static_cast<int>(atoms3r::kDoorMaxFaces); ++i) {
        char cmd[64]{};
        std::snprintf(cmd, sizeof(cmd), "{\"cmd\":\"enroll\",\"name\":\"User%d\"}\n", i);
        proto.ProcessLine(cmd);
    }
    CHECK(reloaded.Count() == atoms3r::kDoorMaxFaces);
    tx_lines.clear();
    proto.ProcessLine("{\"cmd\":\"enroll\",\"name\":\"Overflow\"}");
    CHECK(tx_lines.size() == 1);
    CHECK(tx_lines[0] == "{\"evt\":\"enrolled\",\"ok\":false,\"err\":\"full\"}\n");

    // Delete id 2
    tx_lines.clear();
    proto.ProcessLine("{\"cmd\":\"delete\",\"id\":2}");
    CHECK(tx_lines.size() == 1);
    CHECK(tx_lines[0] == "{\"evt\":\"deleted\",\"ok\":true,\"id\":2}\n");
    CHECK(reloaded.Count() == atoms3r::kDoorMaxFaces - 1);

    // FormatMatch check
    CHECK(atoms3r::GroveUartProto::FormatMatch(1, "Alice", 0.924f) ==
          "{\"evt\":\"match\",\"id\":1,\"name\":\"Alice\",\"conf\":0.92}\n");

    // Verify new Atom v2.0 door policy & USB commands (unlock, sync_time, set_policy)
    atoms3r::DoorPolicyManager pol;
    CHECK(pol.Get().relay_gpio == 2);
    CHECK(pol.Get().relay_active_level == 1);
    CHECK(pol.Get().relay_pulse_ms == 3000);
    std::string perr;
    CHECK(pol.ApplyPolicyJson(
        "{\"cmd\":\"set_policy\",\"lockdown\":false,\"auto_unlock\":true,"
        "\"pulse_ms\":3000,\"relay_gpio\":2,\"relay_active\":1,\"tz_min\":420,"
        "\"schedule\":[[1,700,2200],[1,700,2200],[1,700,2200],[1,700,2200],"
        "[1,700,2200],[1,700,2200],[0,800,1700]]}",
        perr));
    // Unsafe camera GPIO (18) must be rejected
    CHECK(!pol.ApplyPolicyJson("{\"cmd\":\"set_policy\",\"relay_gpio\":18}", perr));
    // Schedule check: 2026-12-21 10:00 UTC+7 (Monday 03:00 UTC = 1797822000)
    const char* reason = "";
    CHECK(pol.EvaluateSchedule(1797822000LL, true, nullptr, nullptr, &reason));
    CHECK(!pol.EvaluateSchedule(1797822000LL, false, nullptr, nullptr, &reason));

    bool unlock_called = false;
    int unlock_pms = 0;
    proto.SetDoorHandlers(
        [&](int pms, const std::string& src, const std::string& actor) {
            unlock_called = true;
            unlock_pms = pms;
            tx_lines.push_back(atoms3r::GroveUartProto::FormatDoorUnlock(
                src.c_str(), actor.c_str(), 0, 0.0f, static_cast<uint32_t>(pms)));
        },
        nullptr, nullptr, nullptr, nullptr);
    tx_lines.clear();
    proto.ProcessLine("{\"cmd\":\"unlock\",\"pulse_ms\":3000,\"src\":\"m5_desk\",\"actor\":\"desk\"}");
    CHECK(unlock_called && unlock_pms == 3000);
    CHECK(tx_lines.size() == 1 && tx_lines[0].find("\"door_unlock\"") != std::string::npos);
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

atoms3r::FaceObservation make_face_obs(int cx, int cy, int bw, int bh, float score = 0.80f, float yaw_shift_px = 0.0f) {
    atoms3r::FaceObservation obs{};
    obs.valid = true;
    obs.score = score;
    obs.img_w = 240;
    obs.img_h = 320;
    obs.x0 = cx - bw / 2;
    obs.x1 = cx + bw / 2;
    obs.y0 = cy - bh / 2;
    obs.y1 = cy + bh / 2;
    obs.has_keypoints = true;
    // esp-dl landmark order: 0=LE, 1=LM, 2=Nose, 3=RE, 4=RM
    const int eye_dx = (bw * 32) / 100;
    const int eye_y = cy - (bh * 12) / 100;
    const int nose_y = cy + (bh * 4) / 100;
    const int mouth_y = cy + (bh * 24) / 100;
    const int mouth_dx = (bw * 26) / 100;
    obs.kp[0] = cx - eye_dx / 2;
    obs.kp[1] = eye_y;
    obs.kp[2] = cx - mouth_dx / 2;
    obs.kp[3] = mouth_y;
    obs.kp[4] = cx + static_cast<int>(yaw_shift_px);
    obs.kp[5] = nose_y;
    obs.kp[6] = cx + eye_dx / 2;
    obs.kp[7] = eye_y;
    obs.kp[8] = cx + mouth_dx / 2;
    obs.kp[9] = mouth_y;
    return obs;
}

bool test_face_intent_gate_anti_passerby() {
    atoms3r::FaceIntentGate gate;
    atoms3r::FaceGateConfig cfg{};
    cfg.dwell_ms = 1500;
    cfg.min_face_pct = 25;
    cfg.require_frontal = true;

    // 1) Slow passerby crossing frame over 2.2s (even staying >1.5s in FOV) must NEVER trigger Ready
    int64_t t_us = 1000000LL;
    for (int i = 0; i <= 14; ++i) {
        const int cx = 50 + i * 10;  // 50..190 px over 2.1s (~67 px/s walk-by)
        auto obs = make_face_obs(cx, 150, 80, 96, 0.80f, 0.0f);
        auto res = gate.Update(obs, t_us, cfg);
        CHECK(res.status != atoms3r::FaceGateStatus::Ready);
        t_us += 150000LL;  // 150ms per frame
    }

    // 2) Side-profile glance (nose shifted sideways -> high yaw) must be rejected
    gate.Reset();
    t_us = 5000000LL;
    for (int i = 0; i < 12; ++i) {
        auto obs = make_face_obs(120, 150, 80, 96, 0.85f, 14.0f);  // eye_dist=25, yaw=14/25=0.56 > 0.28
        auto res = gate.Update(obs, t_us, cfg);
        CHECK(res.status == atoms3r::FaceGateStatus::Idle);
        CHECK(res.reject_reason == atoms3r::FaceGateRejectReason::NotFrontal);
        t_us += 200000LL;
    }

    // 3) Far/small face (<25% frame width) and edge-of-frame face must be rejected
    gate.Reset();
    auto small_obs = make_face_obs(120, 150, 44, 52, 0.85f);  // 44/240 = 18.3% < 25%
    auto small_res = gate.Update(small_obs, 9000000LL, cfg);
    CHECK(small_res.status == atoms3r::FaceGateStatus::Idle);
    CHECK(small_res.reject_reason == atoms3r::FaceGateRejectReason::TooSmall);

    auto edge_obs = make_face_obs(30, 150, 80, 96, 0.85f);  // cx = 30/240 = 12.5% < 18% margin
    auto edge_res = gate.Update(edge_obs, 9200000LL, cfg);
    CHECK(edge_res.status == atoms3r::FaceGateStatus::Idle);
    CHECK(edge_res.reject_reason == atoms3r::FaceGateRejectReason::OutOfRoi);

    // 4) Stationary frontal user standing in front of door for 1.5s (with micro-jitter + 1 dropped blink frame) MUST trigger Ready
    gate.Reset();
    t_us = 12000000LL;
    bool triggered = false;
    const int jitter_x[10] = {0, 2, -2, 3, 1, -1, 2, 0, -2, 1};
    for (int i = 0; i < 10; ++i) {
        if (i == 4) {
            // Simulate 1 brief missed frame (blink/glare) at +200ms -> should tolerate without reset
            atoms3r::FaceObservation empty{};
            auto miss_res = gate.Update(empty, t_us, cfg);
            CHECK(miss_res.status == atoms3r::FaceGateStatus::Holding);
        } else {
            auto obs = make_face_obs(120 + jitter_x[i], 150 + (i % 2), 84, 100, 0.82f, 2.0f);
            auto res = gate.Update(obs, t_us, cfg);
            if (res.status == atoms3r::FaceGateStatus::Ready) {
                CHECK(res.elapsed_ms >= 1500);
                CHECK(res.valid_frames >= 4);
                triggered = true;
                break;
            }
            CHECK(res.status == atoms3r::FaceGateStatus::Holding);
        }
        t_us += 200000LL;  // 200ms steps -> Ready at i=8 (1600ms)
    }
    CHECK(triggered);

    // 5) DoorPolicyManager JSON parsing & clamping of dwell_ms, min_face_pct, require_frontal
    atoms3r::DoorPolicyManager pm;
    std::string err;
    CHECK(pm.ApplyPolicyJson(
        "{\"cmd\":\"set_policy\",\"dwell_ms\":2000,\"min_face_pct\":30,\"require_frontal\":false}", err));
    CHECK(pm.Get().dwell_ms == 2000);
    CHECK(pm.Get().min_face_pct == 30);
    CHECK(pm.Get().require_frontal == false);

    // Out-of-range values clamp safely
    CHECK(pm.ApplyPolicyJson(
        "{\"cmd\":\"set_policy\",\"dwell_ms\":100,\"min_face_pct\":95,\"require_frontal\":true}", err));
    CHECK(pm.Get().dwell_ms == atoms3r::kMinFaceDwellMs);
    CHECK(pm.Get().min_face_pct == atoms3r::kMaxFacePct);
    CHECK(pm.Get().require_frontal == true);

    return true;
}

}  // namespace

int main(void) {
    run_test("mcp_strictly_three_readonly_tools", test_mcp_strictly_three_readonly_tools);
    run_test("touch_machine_and_bridge_offline_online_bargein", test_touch_machine_and_bridge_offline_online_bargein);
    run_test("atoms3r_face_store_and_grove_uart_proto", test_atoms3r_face_store_and_grove_uart_proto);
    run_test("face_intent_gate_anti_passerby", test_face_intent_gate_anti_passerby);

    host_stub_shutdown_tasks();
    std::printf("\nSummary: %d/%d tests passed.\n", g_tests_run - g_tests_failed, g_tests_run);
    return (g_tests_failed == 0) ? 0 : 1;
}
