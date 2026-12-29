// Runs the panel's command parser on lines from stdin ("function<TAB>local time<TAB>text"), one answer per line.
// test_commands.py feeds the same sentences to the Python original and compares.
#include <cstdio>
#include <iostream>
#include <string>

#include "assist/vi_commands.h"
#include "assist/vi_regex.h"

namespace {

std::string light(const vi::LightChange& c) {
    return std::string(c.on ? "on" : "off") + "/" + c.color + "/" + std::to_string(c.brightness);
}

std::string answer(const std::string& what, int64_t now, const std::string& text) {
    if (what == "light") {
        vi::LightChange c;
        return vi::light_command(text, &c) ? light(c) : "-";
    }
    if (what == "name") return vi::calls_by_name(text, "trung, chung, jarvis") ? "1" : "0";
    if (what == "code") return vi::looks_like_code(text) ? "1" : "0";
    if (what == "fix") return vi::fix_names(text);
    if (what == "song") return vi::song_request(text);
    if (what == "queue") return vi::queue_request(text);
    if (what == "music") return std::to_string(static_cast<int>(vi::music_command(text)));
    if (what == "cancel") return std::to_string(static_cast<int>(vi::cancel_request(text)));
    if (what == "volume") {
        const vi::VolumeCommand v = vi::volume_command(text);
        return std::to_string(static_cast<int>(v.kind)) + "/" + std::to_string(v.value);
    }
    if (what == "time") {
        vi::When w;
        if (!vi::find_time(vi::encode(vi::lower(vi::decode(text))), now, &w)) return "-";
        return std::to_string(w.at) + "|" + w.rest + "|" + std::to_string(static_cast<int>(w.repeat)) + "|" + w.length + "|" +
               (w.anchored ? "1" : "0") + "|" + vi::say_time(w.at, now);
    }
    if (what == "reminder") {
        vi::ReminderRequest r;
        if (!vi::reminder_request(text, now, &r)) return "-";
        return std::to_string(r.at) + "|" + r.text + "|" + std::to_string(static_cast<int>(r.repeat)) + "|" +
               std::to_string(static_cast<int>(r.action)) + "|" + (r.action == vi::Action::Light ? light(r.light) : "") + "|" + r.song;
    }
    return "?";
}

}  // namespace

int main() {
    std::ios::sync_with_stdio(false);
    std::cerr << "largest patterns: " << vi::prepare_commands() << " instructions\n";
    for (std::string line; std::getline(std::cin, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t a = line.find('\t'), b = line.find('\t', a + 1);
        std::cout << answer(line.substr(0, a), std::stoll(line.substr(a + 1, b - a - 1)), line.substr(b + 1)) << '\n';
    }
}
