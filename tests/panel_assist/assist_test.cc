// Runs the panel's reminders, alarms and AI tools on the PC, with a pretended speaker, lamp and music player.
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

#include "application.h"
#include "assist/music_player.h"
#include "board_hal.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "iot/now_hub.h"
#include "lab_door/nuc_hub_client.h"

static std::atomic<int> g_tones{0}, g_volume{-1};
static std::atomic<bool> g_intercom{false}, g_lamp_works{true}, g_sound{false}, g_music{false};
static std::atomic<uint32_t> g_holds{0};
static std::mutex g_m;
static std::vector<std::string> g_did;  // what the music player and the lamp were told

static void did(const std::string& what) {
    std::lock_guard<std::mutex> lock(g_m);
    g_did.push_back(what);
}
static std::string last() {
    std::lock_guard<std::mutex> lock(g_m);
    return g_did.empty() ? "" : g_did.back();
}

esp_err_t board_rtc_get(struct tm*) { return ESP_FAIL; }
esp_err_t board_audio_set_volume(uint8_t v) { return g_volume = v, ESP_OK; }
esp_err_t board_audio_play_tone(uint16_t, uint32_t) { return ++g_tones, ESP_OK; }
bool board_audio_is_playing() { return g_sound; }
bool nuc_hub_intercom_is_active() { return g_intercom; }
bool now_hub_control(const char* args, char* out, size_t len) {
    did(std::string("lamp ") + args);
    std::snprintf(out, len, "%s", g_lamp_works ? "{}" : R"({"error":"Đèn đang mất kết nối"})");
    return g_lamp_works;
}
namespace assist {
esp_err_t music_init() { return ESP_OK; }
bool music_usable() { return true; }
bool music_active() { return g_music; }
void music_request(const std::string& q) { g_music = true, did("play " + q); }
void music_queue(const std::string& q) { did("queue " + q); }
void music_skip() { did("skip"); }
void music_stop() { g_music = false, did("stop"); }
void music_hold(MusicHold why, bool on) { on ? g_holds |= why : g_holds &= ~static_cast<uint32_t>(why); }
bool music_held(MusicHold why) { return g_holds & why; }
void music_view(AssistView*) {}
std::string music_describe() { return "Đang phát: X."; }
}  // namespace assist
int nuc_hub_request(const char*, const char*, int, std::string* body, size_t) {
    return *body = R"({"ok":true,"text":"1: Tin A."})", 200;
}
using namespace assist;

static int g_failed = 0;
#define CHECK(ok) check((ok), #ok, __LINE__)
static void check(bool ok, const char* what, int line) {
    if (!ok) ++g_failed, std::printf("FAILED line %d: %s\n", line, what);
}
template <class F>
static bool until(F done, int ms) {
    for (int i = 0; i < ms / 10; ++i) {  // done() is not asked again after a yes: an answer can be taken only once
        if (done()) return true;
        vTaskDelay(10);
    }
    return done();
}
static AssistView view() {
    AssistView v;
    assist_get_view(&v);
    return v;
}
static std::string g_answer;
static bool call(const char* name, const char* args) {
    char out[4096];
    bool ok = false;
    cJSON* root = cJSON_Parse(args);
    CHECK(root && assist_call_tool(name, root, out, sizeof(out), &ok));
    cJSON_Delete(root);
    g_answer = out;
    return ok;
}
static bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }
static AssistResult say(const char* text) {
    AssistResult r = {};
    CHECK(assist_understand(text) == AssistKind::Command);
    assist_execute(&r);
    return r;
}

int main(int argc, char** argv) {
    const bool again = argc > 1 && std::strcmp(argv[1], "again") == 0;
    CHECK(assist_init() == ESP_OK);
    if (again) {  // what the first run saved
        CHECK(view().reminders == 2 && has(view().next, "họp") && has(view().next, "ngày"));
        std::printf(g_failed ? "FAILED\n" : "ok\n");
        std::fflush(stdout);
        std::_Exit(g_failed ? 1 : 0);
    }

    // The tools are well-formed and stay small: they travel with those of the lab in one message.
    cJSON* tools = cJSON_CreateArray();
    assist_add_tools(tools);
    CHECK(cJSON_GetArraySize(tools) == 8);
    const cJSON* tool = nullptr;
    cJSON_ArrayForEach(tool, tools) CHECK(cJSON_IsObject(cJSON_GetObjectItem(cJSON_GetObjectItem(tool, "inputSchema"), "properties")));
    char* text = cJSON_PrintUnformatted(tools);
    std::printf("tools: %u bytes\n", static_cast<unsigned>(std::strlen(text)));
    CHECK(std::strlen(text) < 4096);
    bool ok = false;
    char out[64];
    CHECK(!assist_call_tool("lab.open_door", nullptr, out, sizeof(out), &ok));
    CHECK(assist_call_tool("panel.now_playing", nullptr, out, sizeof(out), &ok) && ok);  // no arguments at all

    // An alarm rings until it is silenced; music waits meanwhile
    CHECK(call("panel.set_reminder", R"({"message":"họp nhóm","in_minutes":0.01})"));
    CHECK(until([] { return assist_is_ringing(); }, 2500));
    CHECK(has(view().alarm, "họp nhóm") && view().ringing && view().reminders == 0);
    CHECK(g_holds & kHoldAlarm);
    CHECK(until([] { return g_tones >= 8; }, 2500));
    CHECK(Application::GetInstance().woken >= 2);
    assist_silence_alarm();
    CHECK(!assist_is_ringing() && !(g_holds & kHoldAlarm));
    vTaskDelay(150);
    const int tones = g_tones;
    vTaskDelay(1400);
    CHECK(g_tones == tones);

    // During a conversation it waits, and speaking to the panel silences it
    assist_on_talk(true);
    CHECK(call("panel.set_reminder", R"({"in_minutes":0.01})"));
    vTaskDelay(1600);
    CHECK(!assist_is_ringing() && (g_holds & kHoldTalk));
    assist_on_talk(false);
    CHECK(until([] { return assist_is_ringing(); }, 500));
    assist_on_talk(true);
    CHECK(!assist_is_ringing() && (g_holds == kHoldTalk));
    assist_on_talk(false);

    // Things to do at a time. A lamp that does not answer rings instead.
    CHECK(call("panel.set_reminder", R"({"in_minutes":0.01,"do":"bật đèn"})"));
    CHECK(until([] { return has(last(), "lamp"); }, 2500));
    CHECK(has(last(), R"("on":true)"));
    vTaskDelay(200);
    CHECK(!assist_is_ringing());
    g_lamp_works = false;
    CHECK(call("panel.set_reminder", R"({"in_minutes":0.01,"do":"tắt đèn"})"));
    CHECK(until([] { return assist_is_ringing(); }, 2500));
    CHECK(has(view().alarm, "mất kết nối"));
    assist_silence_alarm();
    CHECK(call("panel.set_reminder", R"({"in_minutes":0.01,"do":"mở nhạc"})"));
    CHECK(until([] { return has(last(), "play "); }, 2500));

    // What the AI may get wrong
    for (const char* bad : {R"({})", R"({"time":"25:00"})", R"({"time":"7 giờ"})", R"({"in_minutes":-5})", R"({"in_minutes":"5"})",
                            R"({"time":"07:00","repeat":"hàng năm"})", R"({"time":"07:00","do":"mở cửa"})", R"([])"}) {
        CHECK(!call("panel.set_reminder", bad));
    }
    CHECK(!call("panel.cancel_reminder", "{}") && !call("panel.cancel_reminder", R"({"number":99})"));
    CHECK(!call("panel.queue_song", "{}") && !call("panel.music_control", R"({"action":"to lên"})"));
    CHECK(view().reminders == 0);

    // Spoken commands, done without the AI
    AssistResult r = say("mở bài lạc trôi của sơn tùng");
    CHECK(r.ok && r.end && has(last(), "play lạc trôi"));
    r = say("bài tiếp theo");
    CHECK(r.ok && r.end && last() == "skip");
    r = say("tăng âm lượng");
    CHECK(r.ok && !r.end && g_volume > 50 && Application::GetInstance().volume == g_volume);
    r = say("tắt nhạc");
    CHECK(r.ok && last() == "stop");
    CHECK(assist_understand("thời tiết hôm nay thế nào") == AssistKind::None);
    CHECK(assist_understand("mở cửa") == AssistKind::None && assist_understand("mở cửa phòng lab") == AssistKind::None);
    g_lamp_works = true;
    CHECK(assist_understand("bật đèn màu đỏ") == AssistKind::Light);
    assist_start_light();
    CHECK(assist_finish_light(&r) && r.ok && has(r.text, "Đã bật đèn"));
    CHECK(!assist_finish_light(&r));
    CHECK(has(last(), "lamp"));

    // An AI tool may end the conversation, but not the next one
    assist_on_talk(true);
    CHECK(call("panel.play_music", R"({"query":"Nơi này có anh"})"));
    assist_on_talk(true);
    CHECK(assist_take_end() && !assist_take_end());
    CHECK(call("panel.play_music", "{}"));
    assist_on_talk(false);
    assist_on_talk(true);
    CHECK(!assist_take_end());
    assist_on_talk(false);

    // The doorbell and the intercom get the speaker
    assist_on_door_event(DoorUiEvent::DoorbellRung);
    CHECK(g_holds & kHoldDoor);
    vTaskDelay(1000);
    CHECK(g_holds & kHoldDoor);
    g_sound = true;  // the visitor's message is still being played
    vTaskDelay(3400);
    CHECK(g_holds & kHoldDoor);
    g_intercom = true, g_sound = false;
    vTaskDelay(300);
    CHECK(g_holds & kHoldDoor);
    g_intercom = false;
    CHECK(until([] { return !(g_holds & kHoldDoor); }, 500));

    CHECK(call("lab.get_news", "{}") && g_answer == "1: Tin A.");

    // Touches: the same tools, in the background
    std::string answer;
    CHECK(!assist_answer(&answer, &ok));
    assist_ask("light", R"({"on":true,"color":"đỏ","brightness":40})");
    CHECK(until([&] { return assist_answer(&answer, &ok); }, 1000) && ok && answer == "Đã bật đèn màu đỏ, sáng 40 phần trăm");
    CHECK(has(last(), R"("brightness":40)") && !assist_answer(&answer, &ok));
    assist_ask("panel.set_reminder", R"({"in_minutes":5})");
    CHECK(until([&] { return assist_answer(&answer, &ok); }, 1000) && ok && !has(answer, "Thành công"));
    AssistReminder list[3];
    CHECK(assist_list_reminders(list, 3) == 1 && list[0].text[0]);
    assist_ask("panel.cancel_reminder", ("{\"number\":" + std::to_string(list[0].id) + "}").c_str());
    CHECK(until([&] { return assist_answer(&answer, &ok); }, 1000) && ok && assist_list_reminders(list, 3) == 0);
    assist_ask("lab.open_door", "{}");  // not one of them
    CHECK(until([&] { return assist_answer(&answer, &ok); }, 1000) && !ok);

    // Saved over a restart
    r = say("báo thức 6 giờ sáng mai");
    CHECK(r.ok && has(r.text, "Đã hẹn"));
    CHECK(call("panel.set_reminder", R"({"message":"họp","time":"00:00","repeat":"mỗi ngày"})"));
    CHECK(call("panel.list_reminders", "{}") && has(g_answer, "Số ") && has(g_answer, ". Số "));
    std::printf("%s\n", g_answer.c_str());
    CHECK(view().reminders == 2);
    CHECK(assist_understand("hủy báo thức") == AssistKind::None);  // which one? the AI asks
    assist_tick_1s();
    assist_tick_1s();
    std::printf(g_failed ? "FAILED\n" : "ok\n");
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}
