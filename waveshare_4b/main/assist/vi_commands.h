#pragma once

#include <cstdint>
#include <string>

// Vietnamese commands the panel understands by itself, straight from the transcript: faster than the AI, and it
// works when the language model reads a tool call aloud instead of making it. Whatever is not a plain command is
// left to the AI. The C++ twin of pi_assistant/assistant/shortcuts.py and when.py: tests/panel_assist/ compares
// the two on the same sentences, so a change here belongs there as well.
namespace vi {

// Moments are "local seconds": the wall clock counted in seconds since 1970, as if the zone were UTC.
struct Moment {
    int year, month, day, hour, minute, second;
    int weekday;  // 0 = Monday
};
Moment moment(int64_t local_s);

struct LightChange {
    bool on = false;
    std::string color;   // Vietnamese name, "" = unchanged
    int brightness = 0;  // 1..100, 0 = unchanged
};
bool light_command(const std::string& text, LightChange* out);

// "Trung ơi, ..." but not "Trung Quốc". `names` is a list separated by commas.
bool calls_by_name(const std::string& text, const std::string& names);

// An AI answer that is program text and must not be read aloud.
bool looks_like_code(const std::string& text);

// Repairs artist names that the speech recognition gets wrong.
std::string fix_names(const std::string& text);

inline constexpr const char* kAnyMusic = "nhạc trẻ Việt Nam hay nhất";
// What to look for on YouTube; "" when no music is asked for.
std::string song_request(const std::string& text);
// The song to play after the current one, or "".
std::string queue_request(const std::string& text);

enum class MusicCommand : uint8_t { None, Stop, Next, Resume };
MusicCommand music_command(const std::string& text);  // only meant for when there is music

enum class VolumeKind : uint8_t { None, Exact, Change };
struct VolumeCommand {
    VolumeKind kind = VolumeKind::None;
    int value = 0;
};
VolumeCommand volume_command(const std::string& text);

enum class Repeat : uint8_t { None = 0, Daily = 1, Weekdays = 2 };

struct When {
    int64_t at = 0;
    std::string rest;    // the sentence without the time
    Repeat repeat = Repeat::None;
    std::string length;  // what was said, for a duration ("5 phút")
    bool anchored = false;  // clearly a moment in the future, not a number that happens to be in the sentence
};
bool find_time(const std::string& lower_text, int64_t now, When* out);
std::string say_time(int64_t at, int64_t now);  // a moment, the way it is said aloud

enum class Action : uint8_t { Ring = 0, Light = 1, StopMusic = 2, PlaySong = 3 };
struct ReminderRequest {
    int64_t at = 0;
    std::string text;
    Repeat repeat = Repeat::None;
    Action action = Action::Ring;
    LightChange light;
    std::string song;
};
bool reminder_request(const std::string& text, int64_t now, ReminderRequest* out);

enum class Cancel : uint8_t { None, One, All };
Cancel cancel_request(const std::string& text);

// Compiles the patterns now instead of at the first sentence; returns their size in instructions.
size_t prepare_commands();

std::string capitalized(const std::string& text);

}  // namespace vi
