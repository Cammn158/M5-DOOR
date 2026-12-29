#include "music_player.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "assist/playlist.h"
#include "board_hal.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lab_door/nuc_hub_client.h"

namespace assist {
namespace {

constexpr const char* TAG = "music";
constexpr uint32_t RATE = 16000;
constexpr size_t LEAD = 4 * RATE;           // sound kept ready in the speaker's 10 s buffer
constexpr size_t STORE = 20 * RATE;         // the part of the song that is in PSRAM (640 KB). Taken once at boot: later the
                                            // eyes' pictures may have filled the PSRAM, and running out of it is a crash.
constexpr size_t BEHIND = 6 * RATE;         // of it already given to the speaker: after a pause it is needed again
constexpr size_t REFILL = 5 * RATE;         // after the sound ran out, wait for this much
constexpr uint32_t UNHEARD = RATE * 3 / 10;  // left in the DMA buffers when the sound is cut off
constexpr size_t CHUNK = 2 * RATE;          // fetched at once
constexpr int64_t REPORT_MS = 30000;
constexpr int TIMEOUT_MS = 4000;
constexpr int64_t STALL_MS = 40000;
constexpr int64_t PROBLEM_SHOWN_MS = 7000;
constexpr int64_t OLD_HUB_MS = 10LL * 60 * 1000;
constexpr int RETRIES = 5;

constexpr const char* NO_HUB = "Chưa nối NUC Hub nên chưa phát nhạc được";
constexpr const char* OLD_HUB = "NUC Hub chưa có phần nhạc, cần cập nhật bản mới";
constexpr const char* LOST_HUB = "Không gọi được NUC Hub";

struct Song {
    bool active = false;
    bool by_itself = false;
    std::string query;  // "" = related
    std::string track;  // the hub's name for it
    std::string title;
    int duration = 0;
    uint32_t at = 0;      // next sample to write to the speaker
    uint32_t from = 0;    // s_store has the samples from here
    uint32_t to = 0;      // up to here
    bool complete = false;  // there are no more after these
    bool refilling = false;
};

SemaphoreHandle_t s_lock = nullptr;  // guards everything below, and every write to the speaker
TaskHandle_t s_task = nullptr;
int16_t* s_store = nullptr;  // sample n of the song is at n % STORE
Playlist s_list;
Song s_song;
uint32_t s_generation = 0;  // changes when the current song is dropped
uint32_t s_holds = 0;
std::string s_problem;
int64_t s_problem_until = 0;
int64_t s_old_hub_until = 0;

struct Lock {
    Lock() { xSemaphoreTake(s_lock, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(s_lock); }
};

int64_t now_ms() { return esp_timer_get_time() / 1000LL; }

void wake() {
    if (s_task) xTaskNotifyGive(s_task);
}

void tell_locked(const std::string& problem) {
    s_problem = problem;
    s_problem_until = now_ms() + PROBLEM_SHOWN_MS;
    ESP_LOGW(TAG, "%s", problem.c_str());
}

// Cuts the sound off and remembers what was heard.
void silence_locked() {
    const uint32_t unheard = static_cast<uint32_t>(board_audio_queued_samples());
    if (unheard == 0 && !board_audio_is_playing()) return;
    board_audio_flush_playback();
    const uint32_t back = unheard + UNHEARD;
    s_song.at = s_song.at > back ? s_song.at - back : 0;
}

// Gives the speaker what is due.
void feed_locked() {
    if (!s_song.active || s_holds) return;
    if (s_song.at == s_song.to) {
        if (s_song.to && !s_song.complete && !s_song.refilling && board_audio_queued_samples() == 0) {
            s_song.refilling = true;
            ESP_LOGW(TAG, "The sound ran out at %u s", static_cast<unsigned>(s_song.at / RATE));
        }
        return;
    }
    if (s_song.refilling && !s_song.complete && s_song.to - s_song.at < REFILL) return;
    s_song.refilling = false;
    board_audio_set_background(true);
    while (s_song.at < s_song.to && board_audio_queued_samples() < LEAD) {
        const size_t i = s_song.at % STORE;
        const size_t n = std::min({static_cast<size_t>(s_song.to - s_song.at), STORE - i, static_cast<size_t>(RATE / 2)});
        board_audio_write_pcm(s_store + i, n, 100);
        s_song.at += n;
    }
}

// Apart from the loading, so that a slow connection does not hold up the sound that is already here.
void feeder(void*) {
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(100));
        Lock lock;
        feed_locked();
    }
}

void store_locked(const int16_t* sound, size_t samples) {
    for (size_t done = 0; done < samples;) {
        const size_t i = s_song.to % STORE;
        const size_t n = std::min(samples - done, STORE - i);
        std::memcpy(s_store + i, sound + done, n * sizeof(int16_t));
        s_song.to += n;
        done += n;
    }
    if (s_song.to - s_song.from > STORE) s_song.from = s_song.to - STORE;
}

void drop_locked() {
    ++s_generation;
    if (s_song.active && !s_holds) board_audio_flush_playback();
    s_song = Song();
}

bool take_next_locked() {
    Playlist::Want want;
    s_song = Song();
    if (!s_list.take_next(&want)) return false;
    s_song.active = true;
    s_song.query = want.query;
    s_song.by_itself = want.by_itself;
    return true;
}

std::string text_of(const cJSON* object, const char* key) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) && item->valuestring ? item->valuestring : "";
}

bool is_current(uint32_t generation) {
    Lock lock;
    return generation == s_generation;
}

// Finds the song on the hub and waits until its sound is there. False = `problem` says why; "" = not wanted any more.
bool find(uint32_t generation, const std::string& query, std::string* problem) {
    problem->clear();
    cJSON* root = cJSON_CreateObject();
    if (query.empty()) {
        cJSON* played = cJSON_AddArrayToObject(root, "played");
        Lock lock;
        for (const std::string& id : s_list.played()) cJSON_AddItemToArray(played, cJSON_CreateString(id.c_str()));
    } else {
        cJSON_AddStringToObject(root, "query", query.c_str());
    }
    char* text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    const std::string body = text ? text : "{}";
    cJSON_free(text);

    std::string answer;
    int status = nuc_hub_request("/api/device/music/find", body.c_str(), TIMEOUT_MS, &answer, 4096);
    while (true) {
        if (!is_current(generation)) return false;
        cJSON* info = status == 200 ? cJSON_Parse(answer.c_str()) : nullptr;
        if (!info) {
            if (status == 404 || status == 405) {
                Lock lock;
                s_old_hub_until = now_ms() + OLD_HUB_MS;
                *problem = OLD_HUB;
            } else if (status == 0) {
                *problem = nuc_hub_is_enabled() ? LOST_HUB : NO_HUB;
            } else if (status == 401 || status == 403) {
                *problem = "NUC Hub không nhận mã thiết bị của panel";
            } else {
                *problem = "NUC Hub báo lỗi " + std::to_string(status);
            }
            return false;
        }
        const std::string state = text_of(info, "state"), title = text_of(info, "title");
        const std::string track = text_of(info, "track"), id = text_of(info, "id");
        const cJSON* duration = cJSON_GetObjectItemCaseSensitive(info, "duration");
        {
            Lock lock;
            if (generation == s_generation) {
                s_song.track = track;
                if (!title.empty()) s_song.title = title;
                if (cJSON_IsNumber(duration)) s_song.duration = duration->valueint;
                if (state == "ready") s_list.started(id);
            }
        }
        if (state == "failed") *problem = text_of(info, "message");
        cJSON_Delete(info);
        if (state == "ready") return true;
        if (state == "failed") {
            if (problem->empty()) *problem = "Không phát được bài này";
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));  // let the door's status have the connection
        status = nuc_hub_request(("/api/device/music/" + track + "?wait=1").c_str(), nullptr, TIMEOUT_MS, &answer, 4096);
        if (status == 404) status = 500;  // it knew the song a moment ago
    }
}

enum class Heard { All, Interrupted, Gone, Broken };

// Loads the sound ahead of the speaker until something else needs the connection.
Heard stream(uint32_t generation, std::string& sound) {
    int64_t last_data = now_ms(), report = last_data, busy = 0;
    size_t got = 0;
    while (true) {
        std::string path;
        uint32_t start = 0;
        {
            Lock lock;
            if (generation != s_generation || s_holds) return Heard::Interrupted;
            if (s_song.at < s_song.from) s_song.from = s_song.to = s_song.at;
            start = s_song.to;
            if (start - s_song.at + CHUNK + BEHIND <= STORE) {
                path = "/api/device/music/" + s_song.track + "/pcm?start=" + std::to_string(start) +
                       "&count=" + std::to_string(CHUNK);
            }
        }
        if (path.empty()) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
            last_data = now_ms();
            continue;
        }
        const int64_t asked = now_ms();
        const int status = nuc_hub_request(path.c_str(), nullptr, TIMEOUT_MS, &sound, 2 * CHUNK);
        const int64_t now = now_ms();
        busy += now - asked;
        if (status == 204) {
            Lock lock;
            if (generation == s_generation && s_song.to == start) s_song.complete = true;
            return Heard::All;
        }
        if (status == 404) return Heard::Gone;
        if (status == 202 && now - last_data < STALL_MS) continue;  // the hub has waited a second for it
        if (status != 200 || sound.size() < 2) return Heard::Broken;
        last_data = now;
        got += sound.size();
        Lock lock;
        if (generation != s_generation) return Heard::Interrupted;
        if (s_song.to != start) continue;
        store_locked(reinterpret_cast<const int16_t*>(sound.data()), sound.size() / 2);
        feed_locked();
        if (now - report >= REPORT_MS && busy > 0) {
            ESP_LOGI(TAG, "%u s ready, loading at %u KB/s (32 needed), free int=%u psram=%u",
                     static_cast<unsigned>((s_song.to - s_song.at + board_audio_queued_samples()) / RATE),
                     static_cast<unsigned>(static_cast<int64_t>(got) / busy),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
            report = now;
            got = 0;
            busy = 0;
        }
    }
}

// Returns when the song has ended or is not wanted any more. Text = what to tell about it.
std::string play(uint32_t generation, const std::string& query, std::string& sound) {
    std::string problem;
    if (!find(generation, query, &problem)) return problem;
    {
        Lock lock;
        ESP_LOGI(TAG, "Playing '%s' (%d s), free_int=%u", s_song.title.c_str(), s_song.duration,
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
    }
    bool found_again = false;
    int failures = 0;
    uint32_t reached = 0;
    while (true) {
        bool held = false;
        std::string title;
        uint32_t at = 0;
        {
            Lock lock;
            if (generation != s_generation) return "";
            held = s_holds != 0;
            title = s_song.title;
            at = s_song.to;
        }
        if (held) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
            continue;
        }
        if (at > reached + 5 * RATE) {  // it works again
            failures = 0;
            reached = at;
        }
        switch (stream(generation, sound)) {
            case Heard::Interrupted:
                break;
            case Heard::Gone:  // the hub was restarted
                if (found_again) return "Bài này không còn trên NUC Hub";
                found_again = true;
                if (!find(generation, title, &problem)) return problem;
                break;
            case Heard::Broken:
                if (++failures > RETRIES) return LOST_HUB;
                ESP_LOGW(TAG, "Sound broke off (%d), again in %d s", failures, failures);
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000 * failures));
                break;
            case Heard::All: {
                while (true) {  // let the rest be heard, unless it is cut off: then it is played again
                    {
                        Lock lock;
                        if (generation != s_generation) return "";
                        if (s_holds) break;
                        if (s_song.at == s_song.to && board_audio_queued_samples() == 0) return s_song.at ? "" : "Không phát được bài này";
                    }
                    vTaskDelay(pdMS_TO_TICKS(100));
                }
                break;
            }
        }
    }
}

void task(void*) {
    std::string sound;  // large, so it lives in PSRAM
    sound.reserve(2 * CHUNK + 1);
    while (true) {
        std::string query;
        uint32_t generation = 0;
        bool by_itself = false, active = false;
        {
            Lock lock;
            active = s_song.active || take_next_locked();
            query = s_song.query;
            by_itself = s_song.by_itself;
            generation = s_generation;
        }
        if (!active) {
            board_audio_set_background(false);
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        ESP_LOGI(TAG, "Looking for '%s'", query.empty() ? "a related song" : query.c_str());
        const std::string problem = play(generation, query, sound);
        Lock lock;
        if (generation != s_generation) continue;  // replaced meanwhile
        ++s_generation;
        if (!problem.empty()) {
            if (by_itself) {
                ESP_LOGW(TAG, "No related song: %s", problem.c_str());  // nobody asked for it: just be silent
                s_list.clear();
            } else {
                tell_locked(problem);
                if (problem == NO_HUB || problem == OLD_HUB || problem == LOST_HUB) s_list.clear();
            }
        }
        take_next_locked();
    }
}

}  // namespace

esp_err_t music_init() {
    s_lock = xSemaphoreCreateMutex();
    s_store = static_cast<int16_t*>(heap_caps_malloc(STORE * sizeof(int16_t), MALLOC_CAP_SPIRAM));
    if (!s_lock || !s_store) return ESP_ERR_NO_MEM;
    constexpr uint32_t CAPS = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    return xTaskCreatePinnedToCoreWithCaps(feeder, "music_feed", 4096, nullptr, 4, nullptr, 0, CAPS) == pdPASS &&
                   xTaskCreatePinnedToCoreWithCaps(task, "music", 12288, nullptr, 3, &s_task, 0, CAPS) == pdPASS
               ? ESP_OK
               : ESP_ERR_NO_MEM;
}

bool music_usable() {
    if (!s_task || !nuc_hub_is_enabled()) return false;
    Lock lock;
    return now_ms() >= s_old_hub_until;
}

bool music_active() {
    if (!s_lock) return false;
    Lock lock;
    return s_song.active || s_list.waiting();
}

void music_request(const std::string& query) {
    {
        Lock lock;
        drop_locked();
        s_list.play_now(query);
        s_holds &= ~kHoldUser;
        s_problem.clear();
        take_next_locked();
    }
    wake();
}

void music_queue(const std::string& query) {
    {
        Lock lock;
        s_list.add(query);
        if (!s_song.active) {
            s_holds &= ~kHoldUser;
            take_next_locked();
        }
    }
    wake();
}

void music_skip() {
    {
        Lock lock;
        if (!s_song.active && !s_list.waiting()) return;
        drop_locked();
        s_list.skip();
        s_holds &= ~kHoldUser;
        take_next_locked();
    }
    wake();
}

void music_stop() {
    {
        Lock lock;
        s_list.clear();
        drop_locked();
        s_holds &= ~kHoldUser;
        s_problem.clear();
    }
    wake();
}

void music_hold(MusicHold why, bool on) {
    if (!s_lock) return;
    {
        Lock lock;
        const uint32_t before = s_holds;
        s_holds = on ? before | why : before & ~static_cast<uint32_t>(why);
        if (s_holds == before) return;
        if (on && before == 0) {
            if (s_song.active) silence_locked();
            board_audio_set_background(false);
        }
    }
    wake();
}

bool music_held(MusicHold why) {
    Lock lock;
    return (s_holds & why) != 0;
}

void music_view(AssistView* out) {
    if (!s_lock) return;
    Lock lock;
    if (now_ms() < s_problem_until) std::snprintf(out->problem, sizeof(out->problem), "%s", s_problem.c_str());
    out->waiting = static_cast<uint8_t>(std::min<size_t>(s_list.titles().size(), 99));
    if (!s_song.active) return;
    const bool found = !s_song.title.empty();
    out->paused_by_user = (s_holds & kHoldUser) != 0;
    const size_t queued = s_holds ? 0 : board_audio_queued_samples();
    out->music = s_holds && found ? AssistMusic::Paused
                 : s_song.at == 0 ? AssistMusic::Searching
                                  : AssistMusic::Playing;
    out->position_s = static_cast<uint16_t>((s_song.at > queued ? s_song.at - queued : 0) / RATE);
    out->duration_s = static_cast<uint16_t>(std::clamp(s_song.duration, 0, 65535));
    std::snprintf(out->title, sizeof(out->title), "%s",
                  found ? s_song.title.c_str() : s_song.query.empty() ? "Bài tiếp theo" : s_song.query.c_str());
}

std::string music_describe() {
    Lock lock;
    if (!s_song.active) return "Hiện không có nhạc nào đang phát.";
    std::string waiting;
    for (const std::string& title : s_list.titles()) waiting += (waiting.empty() ? "" : ", ") + title;
    return "Đang phát: " + (s_song.title.empty() ? "đang tìm bài" : s_song.title) + ". Hàng chờ: " +
           (waiting.empty() ? "trống" : waiting) + ".";
}

}  // namespace assist
