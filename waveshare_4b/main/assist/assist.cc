#include "contracts/assist_bridge.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "application.h"
#include "assist/music_player.h"
#include "assist/reminders.h"
#include "assist/vi_commands.h"
#include "assist/vi_regex.h"
#include "board_hal.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "iot/now_hub.h"
#include "lab_door/nuc_hub_client.h"

using namespace assist;

namespace {

constexpr const char* TAG = "assist";
#ifndef ASSIST_DIR
#define ASSIST_DIR "/data"
#endif
constexpr const char* FILE_PATH = ASSIST_DIR "/reminders.txt";
constexpr const char* TEMP_PATH = ASSIST_DIR "/reminders.tmp";
constexpr const char* LAMP = "đèn";
constexpr const char* NAMES = "trung, chung, jarvis";  // also as the speech recognition may write it
constexpr int64_t ZONE_S = 7 * 3600;                   // Asia/Ho_Chi_Minh, no daylight saving
constexpr int64_t RING_MS = 60000;
constexpr int64_t RING_EVERY_MS = 1200;  // four tones and a pause
constexpr int64_t DOORBELL_MS = 4000;    // the visitor's own recording follows the chime
constexpr size_t FILE_MAX = 32 * 1024;
constexpr const char* TOO_MANY = "Đã có quá nhiều lời nhắc, hãy hủy bớt.";
constexpr const char* NO_CLOCK = "Panel chưa có giờ đúng nên chưa hẹn được, cần Wi-Fi để lấy giờ";

// What a sentence asks for, remembered between assist_understand and assist_execute.
struct Plan {
    enum class What : uint8_t { None, Reminder, Cancel, Queue, Music, Volume, Song, Light } what = What::None;
    vi::ReminderRequest reminder;
    std::string song;
    vi::MusicCommand music = vi::MusicCommand::None;
    vi::VolumeCommand volume;
    vi::LightChange light;
};

SemaphoreHandle_t s_lock = nullptr;  // everything below, except the atomics
Reminders s_reminders;
Plan s_plan;
std::deque<Reminder> s_due;  // still have to ring
std::string s_alarm;         // on the screen while it rings
int64_t s_ring_until = 0;
int64_t s_next_ring = 0;
AssistResult s_light_result = {};
std::string s_news;
int64_t s_news_at = 0;
std::string s_ask_tool, s_ask_args;  // from the touch screen; "" = nothing to do
std::string s_answer;
bool s_answered = false, s_answer_ok = false;

std::atomic<bool> s_ringing{false}, s_talking{false}, s_changed{false}, s_end{false};
std::atomic<int64_t> s_door_until{0};
enum class LightJob : uint8_t { None, Wanted, Done };
std::atomic<LightJob> s_light_job{LightJob::None};
TaskHandle_t s_task = nullptr;

struct Lock {
    Lock() { xSemaphoreTake(s_lock, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(s_lock); }
};

int64_t now_ms() { return esp_timer_get_time() / 1000LL; }

// Days since 1970 of a date (proleptic Gregorian)
int64_t days_of(int y, int m, int d) {
    y -= m <= 2;
    const int64_t era = y / 400;
    const int64_t yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

// The wall clock in "local seconds" (see vi_commands.h), 0 = not known yet.
int64_t local_now() {
    const time_t now = time(nullptr);
    if (now > 1700000000) return static_cast<int64_t>(now) + ZONE_S;
    struct tm t = {};  // started without a network: the clock chip kept the time
    if (board_rtc_get(&t) != ESP_OK || t.tm_year + 1900 < 2024) return 0;
    return days_of(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday) * 86400 + t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
}

void copy(char* out, size_t len, const std::string& text) {
    size_t n = std::min(text.size(), len - 1);
    while (n < text.size() && n > 0 && (text[n] & 0xC0) == 0x80) --n;  // not in the middle of a letter
    std::memcpy(out, text.data(), n);
    out[n] = '\0';
}

// ---- What can be done ----
AssistResult switch_light(const vi::LightChange& change) {
    cJSON* args = cJSON_CreateObject();
    cJSON_AddStringToObject(args, "device", LAMP);
    cJSON_AddBoolToObject(args, "on", change.on);
    if (!change.color.empty()) cJSON_AddStringToObject(args, "color", change.color.c_str());
    if (change.brightness > 0) cJSON_AddNumberToObject(args, "brightness", change.brightness);
    char* text = cJSON_PrintUnformatted(args);
    cJSON_Delete(args);
    constexpr size_t CAP = 1024;
    auto* answer = static_cast<char*>(heap_caps_calloc(1, CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    AssistResult result = {};
    result.ok = text && answer && now_hub_control(text, answer, CAP);
    if (result.ok) {
        std::string done = change.on ? "Đã bật đèn" : "Đã tắt đèn";
        if (change.on && !change.color.empty()) done += " màu " + change.color;
        if (change.on && change.brightness > 0) done += ", sáng " + std::to_string(change.brightness) + " phần trăm";
        copy(result.text, sizeof(result.text), done);
    } else {
        cJSON* root = answer ? cJSON_Parse(answer) : nullptr;
        const cJSON* error = cJSON_GetObjectItemCaseSensitive(root, "error");
        copy(result.text, sizeof(result.text), cJSON_IsString(error) ? error->valuestring : "Đèn không phản hồi");
        cJSON_Delete(root);
    }
    cJSON_free(text);
    heap_caps_free(answer);
    return result;
}

int set_volume(const vi::VolumeCommand& wanted) {
    auto& app = Application::GetInstance();
    uint8_t brightness = 0, volume = 0;
    app.GetEffectiveDisplayAudio(&brightness, &volume);
    const int value = std::clamp(wanted.kind == vi::VolumeKind::Change ? volume + wanted.value : wanted.value, 0, 100);
    board_audio_set_volume(static_cast<uint8_t>(value));
    app.RequestSaveVolume(static_cast<uint8_t>(value));
    return value;
}

// False = `text` says why not.
bool add_reminder(const vi::ReminderRequest& wanted, std::string* text) {
    const int64_t now = local_now();
    if (!now) {
        *text = NO_CLOCK;
        return false;
    }
    Lock lock;
    Reminder added;
    if (!s_reminders.add(wanted, &added)) {
        *text = TOO_MANY;
        return false;
    }
    s_changed.store(true);
    *text = Reminders::describe(added, now);
    ESP_LOGI(TAG, "Reminder %d: %s", added.id, text->c_str());
    return true;
}

std::string control_music(vi::MusicCommand command) {
    if (command == vi::MusicCommand::Stop) {
        music_stop();
        return "Đã dừng nhạc";
    }
    if (command == vi::MusicCommand::Next) {
        music_skip();
        return "Chuyển bài tiếp theo";
    }
    music_hold(kHoldUser, false);
    return "Phát tiếp";
}

// ---- Alarms ----
void stop_ringing() {
    if (!s_ringing.exchange(false)) return;
    ESP_LOGI(TAG, "Alarm ended");
    music_hold(kHoldAlarm, false);
}

void act(const Reminder& r) {
    ESP_LOGI(TAG, "Due: %d '%s'", r.id, r.text.c_str());
    if (r.action == vi::Action::StopMusic) {
        music_stop();
    } else if (r.action == vi::Action::PlaySong && music_usable()) {
        music_request(r.song);
        Application::GetInstance().NotifyUserInteraction();
    } else {
        Reminder ring = r;
        if (r.action == vi::Action::Light) {
            const AssistResult done = switch_light(r.light);
            if (done.ok) return;
            ring.text += std::string(": ") + done.text;  // nobody may be watching, so say it aloud
        }
        Lock lock;
        s_due.push_back(ring);
    }
}

void ring_step(int64_t t) {
    if (s_ringing.load()) {
        if (t >= s_ring_until || s_talking.load()) {
            stop_ringing();
        } else if (t >= s_next_ring) {
            s_next_ring = t + RING_EVERY_MS;
            Application::GetInstance().NotifyUserInteraction();  // not in the dark
            for (const uint16_t tone : {880, 1175, 880, 1175}) board_audio_play_tone(tone, 110);
        }
        return;
    }
    if (s_talking.load() || nuc_hub_intercom_is_active()) return;  // afterwards
    {
        Lock lock;
        if (s_due.empty()) return;
        s_alarm = s_due.front().text.empty() ? "Tới giờ rồi" : s_due.front().text;
        s_due.pop_front();
        ESP_LOGI(TAG, "Ringing: %s", s_alarm.c_str());
    }
    music_hold(kHoldAlarm, true);
    s_ring_until = t + RING_MS;
    s_next_ring = t;
    s_ringing.store(true);
}

bool call_tool(const std::string& name, const cJSON* args, std::string* text);

void do_what_was_asked() {
    std::string tool, json, text;
    {
        Lock lock;
        if (s_ask_tool.empty()) return;
        tool.swap(s_ask_tool);
        json.swap(s_ask_args);
    }
    cJSON* args = cJSON_Parse(json.c_str());
    bool ok = false;
    if (tool == "light") {
        vi::LightChange change;
        change.on = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(args, "on"));
        const cJSON* color = cJSON_GetObjectItemCaseSensitive(args, "color");
        const cJSON* brightness = cJSON_GetObjectItemCaseSensitive(args, "brightness");
        if (cJSON_IsString(color)) change.color = color->valuestring;
        if (cJSON_IsNumber(brightness)) change.brightness = brightness->valueint;
        const AssistResult done = switch_light(change);
        ok = done.ok;
        text = done.text;
    } else {
        ok = call_tool(tool, args, &text);
        constexpr const char* DONE = "Thành công: ";  // meant for the AI
        if (text.rfind(DONE, 0) == 0) text = vi::capitalized(text.substr(std::strlen(DONE)));
    }
    cJSON_Delete(args);
    ESP_LOGI(TAG, "Touch: %s: %s", tool.c_str(), text.c_str());
    Lock lock;
    s_answer.swap(text);
    s_answer_ok = ok;
    s_answered = true;
}

void task(void*) {
    const int64_t t0 = now_ms();
    const size_t size = vi::prepare_commands();
    ESP_LOGI(TAG, "Vietnamese commands ready: %u instructions in %lld ms", static_cast<unsigned>(size),
             static_cast<long long>(now_ms() - t0));
    int64_t next_look = 0;
    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
        const int64_t t = now_ms();
        if (s_light_job.load() == LightJob::Wanted) {
            vi::LightChange change;
            {
                Lock lock;
                change = s_plan.light;
            }
            const AssistResult done = switch_light(change);
            {
                Lock lock;
                s_light_result = done;
            }
            s_light_job.store(LightJob::Done);
        }
        do_what_was_asked();
        if (t >= next_look) {
            next_look = t + 500;
            std::vector<Reminder> due;
            if (const int64_t now = local_now()) {
                Lock lock;
                bool changed = false;
                due = s_reminders.take_due(now, &changed);
                if (changed) s_changed.store(true);
            }
            for (const Reminder& r : due) act(r);
        }
        ring_step(t);

        const int64_t door_until = s_door_until.load();
        const bool door = nuc_hub_intercom_is_active() || t < door_until || (music_held(kHoldDoor) && board_audio_is_playing());
        music_hold(kHoldDoor, door);
    }
}

// ---- AI tools ----

std::string arg_text(const cJSON* args, const char* key) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(args, key);
    std::string out;
    if (!cJSON_IsString(item)) return out;
    for (const char* p = item->valuestring; *p; ++p) {  // one space between words
        const bool space = *p == ' ' || *p == '\n' || *p == '\t' || *p == '\r';
        if (!space) out += *p;
        else if (!out.empty() && out.back() != ' ') out += ' ';
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    char buffer[201];
    copy(buffer, sizeof(buffer), out);
    return buffer;
}

bool arg_number(const cJSON* args, const char* key, double* out) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(args, key);
    if (!cJSON_IsNumber(item)) return false;
    *out = item->valuedouble;
    return true;
}

bool create_reminder(const cJSON* args, std::string* text) {
    vi::ReminderRequest wanted;
    const std::string repeat = arg_text(args, "repeat"), what = arg_text(args, "do"), clock = arg_text(args, "time");
    if (repeat == "mỗi ngày") wanted.repeat = vi::Repeat::Daily;
    else if (repeat == "các ngày trong tuần") wanted.repeat = vi::Repeat::Weekdays;
    else if (!repeat.empty() && repeat != "không") return *text = "Kiểu lặp lại không hợp lệ.", false;
    if (what == "bật đèn" || what == "tắt đèn") {
        wanted.action = vi::Action::Light;
        wanted.light.on = what == "bật đèn";
    } else if (what == "tắt nhạc") {
        wanted.action = vi::Action::StopMusic;
    } else if (what == "mở nhạc") {
        wanted.action = vi::Action::PlaySong;
        wanted.song = vi::kAnyMusic;
    } else if (!what.empty() && what != "nhắc") {
        return *text = "Việc cần làm không hợp lệ.", false;
    }
    const int64_t now = local_now();
    if (!now) return *text = NO_CLOCK, false;
    double minutes = 0, ahead = 0;
    if (!clock.empty()) {
        int hour = -1, minute = -1;
        if (std::sscanf(clock.c_str(), "%d:%d", &hour, &minute) != 2 || hour < 0 || hour > 23 || minute < 0 || minute > 59) {
            return *text = "Giờ phải có dạng HH:MM.", false;
        }
        arg_number(args, "days_ahead", &ahead);
        wanted.at = now - now % 86400 + hour * 3600 + minute * 60 + static_cast<int64_t>(std::clamp(ahead, 0.0, 30.0)) * 86400;
        if (wanted.at <= now) wanted.at += 86400;
        while (wanted.repeat == vi::Repeat::Weekdays && vi::moment(wanted.at).weekday > 4) wanted.at += 86400;
    } else if (arg_number(args, "in_minutes", &minutes) && minutes > 0 && minutes <= 30 * 1440) {
        wanted.at = now + std::max<int64_t>(1, std::llround(minutes * 60));
    } else {
        return *text = "Cần thời gian: in_minutes hoặc time.", false;
    }
    wanted.text = arg_text(args, "message");
    if (wanted.text.empty() && wanted.action != vi::Action::Ring) wanted.text = vi::capitalized(what);
    if (!add_reminder(wanted, text)) return false;
    *text = "Thành công: " + *text;
    return true;
}

bool call_tool(const std::string& name, const cJSON* args, std::string* text) {
    if (name == "panel.play_music" || name == "panel.queue_song") {
        const std::string query = vi::fix_names(arg_text(args, "query"));
        const bool queue = name == "panel.queue_song";
        if (queue && query.empty()) return *text = "Cần tên bài hát hoặc ca sĩ.", false;
        if (!music_usable()) return *text = "Panel chưa phát nhạc được: NUC Hub chưa nối hoặc chưa cập nhật.", false;
        s_end.store(!queue || !music_active());  // it starts when the conversation is over
        if (queue) music_queue(query);
        else music_request(query.empty() ? vi::kAnyMusic : query);
        *text = queue ? "Thành công: đã thêm vào hàng chờ: " + query
                      : "Thành công: panel sẽ phát ngay sau câu trả lời. Chỉ trả lời thật ngắn.";
        return true;
    }
    if (name == "panel.music_control") {
        const std::string action = arg_text(args, "action");
        if (!music_active()) return *text = "Hiện không có nhạc nào đang phát.", false;
        vi::MusicCommand command = vi::MusicCommand::None;
        if (action == "bài tiếp") command = vi::MusicCommand::Next;
        else if (action == "dừng hẳn") command = vi::MusicCommand::Stop;
        else if (action == "phát tiếp") command = vi::MusicCommand::Resume;
        else return *text = "Cần chọn: bài tiếp, dừng hẳn, phát tiếp.", false;
        s_end.store(true);
        *text = "Thành công: " + control_music(command);
        return true;
    }
    if (name == "panel.now_playing") {
        *text = music_describe();
        return true;
    }
    if (name == "panel.set_reminder") return create_reminder(args, text);
    if (name == "panel.list_reminders") {
        const int64_t now = local_now();
        Lock lock;
        for (const Reminder& r : s_reminders.list()) {
            *text += (text->empty() ? "Số " : ". Số ") + std::to_string(r.id) + ": " + Reminders::describe(r, now);
        }
        if (text->empty()) *text = "Không có lời nhắc nào.";
        return true;
    }
    if (name == "panel.cancel_reminder") {
        Lock lock;
        if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(args, "all"))) {
            *text = "Thành công: đã hủy " + std::to_string(s_reminders.cancel_all()) + " lời nhắc.";
        } else {
            double number = 0;
            if (!arg_number(args, "number", &number)) return *text = "Cần số thứ tự của lời nhắc.", false;
            const std::string id = std::to_string(static_cast<int>(number));
            if (!s_reminders.cancel(static_cast<int>(number))) return *text = "Không có lời nhắc số " + id + ".", false;
            *text = "Thành công: đã hủy lời nhắc số " + id + ".";
        }
        s_changed.store(true);
        return true;
    }
    if (name != "lab.get_news") return *text = "Không có việc này.", false;
    if (s_news.empty() || now_ms() - s_news_at > 600000) {
        std::string body;
        const int status = nuc_hub_request("/api/device/news", nullptr, 5000, &body, 4096);
        cJSON* root = status == 200 ? cJSON_Parse(body.c_str()) : nullptr;
        const cJSON* news = cJSON_GetObjectItemCaseSensitive(root, "text");
        if (cJSON_IsString(news)) {
            s_news = news->valuestring;
            s_news_at = now_ms();
        }
        cJSON_Delete(root);
        if (s_news.empty() || now_ms() - s_news_at > 600000) return *text = "Không lấy được tin tức, có thể do mạng.", false;
    }
    *text = s_news;
    return true;
}

struct Tool {
    const char* name;
    const char* description;
    const char* schema;
};
constexpr Tool TOOLS[] = {
    {"panel.play_music", "Tìm và phát một bài hát từ YouTube trên loa của panel.",
     R"({"type":"object","properties":{"query":{"type":"string","description":"Tên bài hát và ca sĩ; trống = nhạc bất kỳ"}}})"},
    {"panel.queue_song", "Thêm một bài vào hàng chờ, phát sau bài hiện tại.",
     R"({"type":"object","properties":{"query":{"type":"string","description":"Tên bài hát và ca sĩ"}},"required":["query"]})"},
    {"panel.music_control", "Điều khiển nhạc đang phát.",
     R"({"type":"object","properties":{"action":{"type":"string","enum":["bài tiếp","dừng hẳn","phát tiếp"]}},"required":["action"]})"},
    {"panel.now_playing", "Cho biết bài đang phát và các bài trong hàng chờ.", R"({"type":"object","properties":{}})"},
    {"panel.set_reminder", "Đặt báo thức, hẹn giờ, lời nhắc hoặc hẹn việc. Cần in_minutes hoặc time.",
     R"({"type":"object","properties":{"message":{"type":"string","description":"Nội dung cần nhắc, ví dụ: họp nhóm"},)"
     R"("in_minutes":{"type":"number","description":"Số phút tính từ bây giờ"},)"
     R"("time":{"type":"string","description":"Giờ 24h HH:MM, ví dụ 07:30"},)"
     R"("days_ahead":{"type":"integer","description":"0 = hôm nay, 1 = ngày mai"},)"
     R"("repeat":{"type":"string","enum":["không","mỗi ngày","các ngày trong tuần"]},)"
     R"("do":{"type":"string","enum":["nhắc","bật đèn","tắt đèn","tắt nhạc","mở nhạc"]}}})"},
    {"panel.list_reminders", "Liệt kê báo thức, hẹn giờ và lời nhắc đang chờ, kèm số thứ tự.", R"({"type":"object","properties":{}})"},
    {"panel.cancel_reminder", "Hủy một lời nhắc theo số thứ tự, hoặc hủy tất cả.",
     R"({"type":"object","properties":{"number":{"type":"integer"},"all":{"type":"boolean"}}})"},
    {"lab.get_news", "Các tin tức mới nhất trong ngày.", R"({"type":"object","properties":{}})"},
};

}  // namespace

esp_err_t assist_init(void) {
    if (s_lock) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;
    if (FILE* file = std::fopen(FILE_PATH, "rb")) {
        std::string saved;
        char part[256];
        size_t n = 0;
        while (saved.size() < FILE_MAX && (n = std::fread(part, 1, sizeof(part), file)) > 0) saved.append(part, n);
        std::fclose(file);
        s_reminders.load(saved);
        ESP_LOGI(TAG, "%u reminders", static_cast<unsigned>(s_reminders.list().size()));
    }
    if (esp_err_t err = music_init(); err != ESP_OK) return err;
    return xTaskCreatePinnedToCoreWithCaps(task, "assist", 12288, nullptr, 3, &s_task, 0,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void assist_tick_1s(void) {
    if (!s_lock || !s_changed.exchange(false)) return;
    std::string text;
    {
        Lock lock;
        text = s_reminders.save();
    }
    FILE* file = std::fopen(TEMP_PATH, "wb");
    bool ok = file && std::fwrite(text.data(), 1, text.size(), file) == text.size();
    if (file) ok = std::fclose(file) == 0 && ok;
    if (ok) ok = std::rename(TEMP_PATH, FILE_PATH) == 0;  // LittleFS replaces the old file in one step
    if (!ok) ESP_LOGE(TAG, "Saving the reminders failed (errno %d)", errno);
}

void assist_get_view(AssistView* out) {
    std::memset(out, 0, sizeof(*out));
    if (!s_lock) return;
    music_view(out);
    const int64_t now = local_now();
    out->ringing = s_ringing.load();
    Lock lock;
    if (out->ringing) copy(out->alarm, sizeof(out->alarm), s_alarm);
    const auto& list = s_reminders.list();
    out->reminders = static_cast<uint8_t>(list.size());
    if (!list.empty()) copy(out->next, sizeof(out->next), Reminders::describe(list.front(), now));
}

void assist_ask(const char* tool, const char* args_json) {
    if (!s_lock) return;
    {
        Lock lock;
        s_ask_tool = tool;
        s_ask_args = args_json;
        s_answered = false;
    }
    if (s_task) xTaskNotifyGive(s_task);
}

bool assist_answer(std::string* text, bool* ok) {
    if (!s_lock) return false;
    Lock lock;
    if (!s_answered) return false;
    s_answered = false;
    text->swap(s_answer);
    *ok = s_answer_ok;
    return true;
}

size_t assist_list_reminders(AssistReminder* out, size_t max) {
    if (!s_lock) return 0;
    const int64_t now = local_now();
    Lock lock;
    size_t n = 0;
    for (const Reminder& r : s_reminders.list()) {
        if (n == max) break;
        out[n].id = r.id;
        copy(out[n].text, sizeof(out[n].text), Reminders::describe(r, now));
        ++n;
    }
    return n;
}

void assist_music_toggle_pause(void) { music_hold(kHoldUser, !music_held(kHoldUser)); }
void assist_music_next(void) { music_skip(); }
void assist_music_stop(void) { music_stop(); }
void assist_silence_alarm(void) { stop_ringing(); }
bool assist_is_ringing(void) { return s_ringing.load(); }
bool assist_music_active(void) { return music_active(); }

void assist_on_door_event(DoorUiEvent evt) {
    if (evt != DoorUiEvent::DoorbellRung || !s_lock) return;
    s_door_until.store(now_ms() + DOORBELL_MS);
    music_hold(kHoldDoor, true);
}

void assist_on_talk(bool talking) {
    if (!s_lock) return;
    const bool before = s_talking.exchange(talking);
    if (talking) {
        if (!before) s_end.store(false);
        music_hold(kHoldTalk, true);  // before the alarm lets go of it
        stop_ringing();
    } else {
        music_hold(kHoldTalk, false);
    }
}

AssistKind assist_understand(const char* text) {
    if (!s_lock || !text || !text[0]) return AssistKind::None;
    const int64_t t0 = esp_timer_get_time();
    const std::string said = text;
    Plan plan;
    const int64_t now = local_now();
    size_t waiting = 0;
    {
        Lock lock;
        waiting = s_reminders.list().size();
    }
    const vi::Cancel cancel = vi::cancel_request(said);
    if (vi::reminder_request(said, now ? now : 1800000000, &plan.reminder)) {
        plan.what = Plan::What::Reminder;
    } else if (cancel == vi::Cancel::All || (cancel == vi::Cancel::One && waiting == 1)) {
        plan.what = Plan::What::Cancel;  // with several, "hủy báo thức" does not say which one: the AI can ask
    } else if (music_usable() && !(plan.song = vi::queue_request(said)).empty()) {
        plan.what = Plan::What::Queue;
    } else if (music_active() && (plan.music = vi::music_command(said)) != vi::MusicCommand::None) {
        plan.what = Plan::What::Music;
    } else if ((plan.volume = vi::volume_command(said)).kind != vi::VolumeKind::None) {
        plan.what = Plan::What::Volume;
    } else if (music_usable() && !(plan.song = vi::song_request(said)).empty()) {
        plan.what = Plan::What::Song;
    } else if (vi::light_command(said, &plan.light)) {
        plan.what = Plan::What::Light;
    }
    ESP_LOGI(TAG, "Understood %d in %lld ms", static_cast<int>(plan.what),
             static_cast<long long>((esp_timer_get_time() - t0) / 1000));
    const AssistKind kind = plan.what == Plan::What::None    ? AssistKind::None
                            : plan.what == Plan::What::Light ? AssistKind::Light
                                                             : AssistKind::Command;
    Lock lock;
    s_plan = std::move(plan);
    return kind;
}

void assist_execute(AssistResult* out) {
    std::memset(out, 0, sizeof(*out));
    Plan plan;
    {
        Lock lock;
        plan = s_plan;
        s_plan.what = Plan::What::None;
    }
    std::string text;
    out->ok = true;
    switch (plan.what) {
        case Plan::What::Reminder:
            out->ok = add_reminder(plan.reminder, &text);
            if (out->ok) text = "Đã hẹn: " + text;
            break;
        case Plan::What::Cancel: {
            Lock lock;
            text = "Đã hủy " + std::to_string(s_reminders.cancel_all()) + " lời nhắc";
            s_changed.store(true);
            break;
        }
        case Plan::What::Queue:
            music_queue(plan.song);
            text = "Đã thêm vào hàng chờ: " + plan.song;
            out->end = true;
            break;
        case Plan::What::Music:
            text = control_music(plan.music);
            out->end = true;
            break;
        case Plan::What::Volume:
            text = "Âm lượng " + std::to_string(set_volume(plan.volume)) + " phần trăm";
            break;
        case Plan::What::Song:
            music_request(plan.song);
            text = "Đang tìm: " + plan.song;
            out->end = true;
            break;
        default:
            out->ok = false;
            break;
    }
    copy(out->text, sizeof(out->text), text);
    ESP_LOGI(TAG, "%s", out->text);
}

void assist_start_light(void) {
    s_light_job.store(LightJob::Wanted);
    if (s_task) xTaskNotifyGive(s_task);
}

bool assist_finish_light(AssistResult* out) {
    if (s_light_job.load() == LightJob::None) return false;
    for (int i = 0; i < 100 && s_light_job.load() == LightJob::Wanted; ++i) vTaskDelay(pdMS_TO_TICKS(20));
    if (s_light_job.exchange(LightJob::None) != LightJob::Done) return false;
    Lock lock;
    *out = s_light_result;
    return true;
}

bool assist_called_by_name(const char* text) { return text && vi::calls_by_name(text, NAMES); }
bool assist_is_code(const char* text) { return text && vi::looks_like_code(text); }
bool assist_take_end(void) { return s_end.exchange(false); }

void assist_add_tools(cJSON* tools) {
    for (const Tool& tool : TOOLS) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "name", tool.name);
        cJSON_AddStringToObject(item, "description", tool.description);
        cJSON_AddItemToObject(item, "inputSchema", cJSON_Parse(tool.schema));
        cJSON_AddItemToArray(tools, item);
    }
}

bool assist_call_tool(const char* name, const cJSON* args, char* out, size_t len, bool* ok) {
    if (!s_lock || std::none_of(std::begin(TOOLS), std::end(TOOLS),
                                [&](const Tool& t) { return std::strcmp(t.name, name) == 0; })) return false;
    std::string text;
    *ok = call_tool(name, args, &text);
    copy(out, len, text);
    ESP_LOGI(TAG, "%s: %s", name, out);
    return true;
}
