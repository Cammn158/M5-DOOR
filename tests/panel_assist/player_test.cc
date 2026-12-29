// Runs the panel's music player on the PC against a real NUC Hub (see test_player.py) and listens to what it plays.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <vector>

#include "assist/music_player.h"
#include "board_hal.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "lab_door/nuc_hub_client.h"

using namespace assist;

// ---- A speaker that plays in real time and remembers what it played ----
static std::mutex g_m;
static std::deque<int16_t> g_ring;
static std::vector<int16_t> g_heard;
extern int g_hub_port;
extern std::atomic<int> g_hub_stall_ms;
static size_t g_most = 0;

esp_err_t board_audio_write_pcm(const int16_t* src, size_t n, uint32_t) {
    std::lock_guard<std::mutex> lock(g_m);
    g_ring.insert(g_ring.end(), src, src + n);
    g_most = std::max(g_most, g_ring.size());
    return ESP_OK;
}
void board_audio_flush_playback() {
    std::lock_guard<std::mutex> lock(g_m);
    g_ring.clear();
}
size_t board_audio_queued_samples() {
    std::lock_guard<std::mutex> lock(g_m);
    return g_ring.size();
}
bool board_audio_is_playing() { return board_audio_queued_samples() > 0; }
void board_audio_set_background(bool) {}
bool nuc_hub_is_enabled() { return true; }

static void speaker() {
    int64_t played = 0;
    const int64_t t0 = esp_timer_get_time();
    while (true) {
        vTaskDelay(5);
        const int64_t due = (esp_timer_get_time() - t0) * 16 / 1000;
        std::lock_guard<std::mutex> lock(g_m);
        for (; played < due; ++played) {
            if (g_ring.empty()) continue;
            g_heard.push_back(g_ring.front());
            g_ring.pop_front();
        }
    }
}

static int g_failed = 0;
#define CHECK(ok) check((ok), #ok, __LINE__)
static void check(bool ok, const char* what, int line) {
    if (!ok) ++g_failed, std::printf("FAILED line %d: %s\n", line, what);
}

static AssistView view() {
    AssistView v = {};
    music_view(&v);
    return v;
}
template <class F>
static bool until(F done, int ms) {
    for (int i = 0; i < ms / 20; ++i) {
        if (done()) return true;
        vTaskDelay(20);
    }
    return done();
}
static size_t heard() {
    std::lock_guard<std::mutex> lock(g_m);
    return g_heard.size();
}
static void forget() {
    std::lock_guard<std::mutex> lock(g_m);
    g_heard.clear();
}
// Jumps in what was heard: how far (in samples, negative = back) and where. The marks repeat every 20000 samples.
static std::vector<int> jumps() {
    std::lock_guard<std::mutex> lock(g_m);
    std::vector<int> out;
    for (size_t i = 1; i < g_heard.size(); ++i) {
        int step = g_heard[i] - g_heard[i - 1];
        if (step == 1 || step == -19999) continue;
        step -= 1;
        if (step > 10000) step -= 20000;
        if (step < -10000) step += 20000;
        out.push_back(step);
    }
    return out;
}
static std::string title() { return view().title; }

int main(int argc, char** argv) {
    g_hub_port = argc > 1 ? std::atoi(argv[1]) : 0;
    const std::string phase = argc > 2 ? argv[2] : "play";
    std::thread(speaker).detach();
    CHECK(music_init() == ESP_OK);

    if (phase == "play") {  // from the beginning to the end, then related songs, and stop
        music_request("Bài Một 3");
        CHECK(view().music == AssistMusic::Searching);
        CHECK(until([] { return view().music == AssistMusic::Playing; }, 5000));
        CHECK(title() == "Bài Một 3");
        CHECK(view().duration_s == 3);
        CHECK(until([] { return heard() >= 3 * 16000; }, 6000));
        CHECK(jumps().empty());
        CHECK(until([] { return title().rfind("liên quan", 0) == 0; }, 10000));  // the next one by itself
        CHECK(until([] { return heard() > 3 * 16000 + 4000; }, 5000));
        music_stop();
        CHECK(!music_active() && view().music == AssistMusic::Off);
        const size_t n = heard();
        vTaskDelay(400);
        CHECK(heard() == n);
    } else if (phase == "pause") {  // a conversation, an alarm during it, and the user's own pause
        music_request("Bài Dài 60");
        CHECK(until([] { return heard() > 20000; }, 8000));
        music_hold(kHoldTalk, true);
        const size_t n = heard();
        CHECK(view().music == AssistMusic::Paused && !view().paused_by_user);
        music_hold(kHoldAlarm, true);
        music_hold(kHoldTalk, false);
        vTaskDelay(500);
        CHECK(heard() == n);
        music_hold(kHoldAlarm, false);
        CHECK(until([&] { return heard() > n + 16000; }, 4000));
        std::vector<int> j = jumps();
        CHECK(j.size() == 1 && j[0] <= -4000 && j[0] >= -5600);  // goes back the 0.3 s that may not have been heard
        music_hold(kHoldUser, true);
        music_hold(kHoldTalk, true);
        music_hold(kHoldTalk, false);
        const size_t n2 = heard();
        vTaskDelay(400);
        CHECK(heard() == n2 && view().paused_by_user);
        music_hold(kHoldUser, false);
        CHECK(until([&] { return heard() > n2 + 16000; }, 4000));
        CHECK(jumps().size() == 2);
        for (int i = 0; i < 25; ++i) {  // pressed again and again: no sound is lost
            music_hold(kHoldUser, i % 2 == 0);
            vTaskDelay(15 + i * 7 % 60);
        }
        music_hold(kHoldUser, false);
        const size_t n3 = heard();
        CHECK(until([&] { return heard() > n3 + 24000; }, 5000));
        for (const int step : jumps()) CHECK(step <= 0 && step >= -9900);
        CHECK(g_most <= 6 * 16000);  // never fills the speaker's 10 s
        music_stop();
    } else if (phase == "stall") {  // the connection hangs for a while: nothing of it may be heard
        music_request("Bài Dài 60");
        CHECK(until([] { return heard() > 2 * 16000; }, 8000));
        for (int i = 0; i < 2; ++i) {
            const size_t n = heard();
            g_hub_stall_ms = 9000;
            vTaskDelay(10000);
            CHECK(g_hub_stall_ms == 0);
            CHECK(heard() - n > 16000 * 97 / 10);
        }
        CHECK(jumps().empty());
        music_stop();
    } else if (phase == "queue") {  // skip, queue, replace, not found
        music_request("Bài A 30");
        music_queue("Bài B 30");
        CHECK(view().waiting == 1);
        CHECK(until([] { return heard() > 8000; }, 6000));
        CHECK(music_describe() == "Đang phát: Bài A 30. Hàng chờ: Bài B 30.");
        music_skip();
        CHECK(until([] { return title() == "Bài B 30" && view().music == AssistMusic::Playing; }, 6000));
        for (const char* query : {"Bài C 30", "Bài D 30", "Bài E 2"}) music_request(query);  // changed their mind
        CHECK(until([] { return title() == "Bài E 2" && view().music == AssistMusic::Playing; }, 9000));
        forget();
        vTaskDelay(500);
        CHECK(jumps().size() <= 1);
        music_queue("không có");
        CHECK(until([] { return std::strcmp(view().problem, "Không tìm thấy bài này trên YouTube") == 0; }, 8000));
        music_stop();
        CHECK(view().problem[0] == '\0');
    } else {  // the hub goes away and comes back (phase "lost"), or is not there at all
        music_request("Bài Dài 60");
        if (phase == "nohub") {
            CHECK(until([] { return std::strcmp(view().problem, "Không gọi được NUC Hub") == 0; }, 9000));
            CHECK(!music_active());
        } else {
            CHECK(until([] { return heard() > 16000; }, 8000));
            std::printf("RESTART\n");
            std::fflush(stdout);
            vTaskDelay(7000);
            const size_t n = heard();
            CHECK(until([&] { return heard() > n + 32000; }, 20000));
            CHECK(jumps().size() <= 1);
            for (const int step : jumps()) CHECK(std::abs(step) < 200);  // goes on where it was
        }
    }
    std::printf(g_failed ? "FAILED %d\n" : "ok\n", g_failed);
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}
