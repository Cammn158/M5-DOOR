#include "assist/reminders.h"

#include <algorithm>
#include <cstdlib>

namespace assist {

namespace {

constexpr int64_t kDay = 86400;
constexpr const char* kHeader = "reminders 1\n";

// One line per reminder, fields separated by tabs.
std::string field(std::string text) {
    std::replace_if(text.begin(), text.end(), [](char c) { return c == '\t' || c == '\n' || c == '\r'; }, ' ');
    return text;
}

}  // namespace

void Reminders::sort() {
    std::stable_sort(items_.begin(), items_.end(), [](const Reminder& a, const Reminder& b) { return a.at < b.at; });
}

bool Reminders::add(const vi::ReminderRequest& wanted, Reminder* added) {
    if (items_.size() >= static_cast<size_t>(kMax)) return false;
    Reminder r;
    const auto taken = [this](int id) { return std::any_of(items_.begin(), items_.end(), [id](const Reminder& x) { return x.id == id; }); };
    for (r.id = 1; taken(r.id);) ++r.id;
    r.at = wanted.at;
    r.text = field(wanted.text);
    r.repeat = wanted.repeat;
    r.action = wanted.action;
    r.light = wanted.light;
    r.song = field(wanted.song);
    if (added) *added = r;
    items_.push_back(std::move(r));
    sort();
    return true;
}

bool Reminders::cancel(int id) {
    const auto it = std::find_if(items_.begin(), items_.end(), [id](const Reminder& r) { return r.id == id; });
    if (it == items_.end()) return false;
    items_.erase(it);
    return true;
}

int Reminders::cancel_all() {
    const int gone = static_cast<int>(items_.size());
    items_.clear();
    return gone;
}

std::string Reminders::describe(const Reminder& r, int64_t now) {
    const char* repeat = r.repeat == vi::Repeat::Daily ? " mỗi ngày" : r.repeat == vi::Repeat::Weekdays ? " các ngày trong tuần" : "";
    return (r.text.empty() ? "Báo thức" : r.text) + ", " + vi::say_time(r.at, now) + repeat;
}

std::vector<Reminder> Reminders::take_due(int64_t now, bool* changed) {
    std::vector<Reminder> due, kept;
    *changed = false;
    for (Reminder& r : items_) {
        if (r.at > now) {
            kept.push_back(std::move(r));
            continue;
        }
        *changed = true;
        if (now - r.at <= (r.action == vi::Action::Ring ? kRingLateS : kActLateS)) due.push_back(r);
        if (r.repeat != vi::Repeat::None) {
            r.at += (now - r.at) / kDay * kDay;
            while (r.at <= now || (r.repeat == vi::Repeat::Weekdays && vi::moment(r.at).weekday > 4)) r.at += kDay;
            kept.push_back(std::move(r));
        }
    }
    items_ = std::move(kept);
    sort();
    return due;
}

std::string Reminders::save() const {
    std::string out = kHeader;
    for (const Reminder& r : items_) {
        out += std::to_string(r.id) + '\t' + std::to_string(r.at) + '\t' + std::to_string(static_cast<int>(r.repeat)) + '\t' +
               std::to_string(static_cast<int>(r.action)) + '\t' + (r.light.on ? '1' : '0') + '\t' + std::to_string(r.light.brightness) +
               '\t' + r.light.color + '\t' + r.song + '\t' + r.text + '\n';
    }
    return out;
}

void Reminders::load(const std::string& saved) {
    items_.clear();
    if (saved.rfind(kHeader, 0) != 0) return;
    for (size_t from = std::string(kHeader).size(); from < saved.size();) {
        const size_t end = saved.find('\n', from);
        if (end == std::string::npos) break;  // cut off while writing
        std::vector<std::string> f;
        for (size_t at = from; at <= end;) {
            const size_t tab = std::min(saved.find('\t', at), end);
            f.push_back(saved.substr(at, tab - at));
            at = tab + 1;
        }
        from = end + 1;
        if (f.size() != 9) continue;
        Reminder r;
        r.id = std::atoi(f[0].c_str());
        r.at = std::strtoll(f[1].c_str(), nullptr, 10);
        const int repeat = std::atoi(f[2].c_str()), action = std::atoi(f[3].c_str());
        r.light.on = f[4] == "1";
        r.light.brightness = std::clamp(std::atoi(f[5].c_str()), 0, 100);
        if (r.id < 1 || r.id > kMax || r.at <= 0 || repeat < 0 || repeat > 2 || action < 0 || action > 3 ||
            items_.size() >= static_cast<size_t>(kMax)) {
            continue;
        }
        r.repeat = static_cast<vi::Repeat>(repeat);
        r.action = static_cast<vi::Action>(action);
        r.light.color = f[6];
        r.song = f[7];
        r.text = f[8];
        items_.push_back(std::move(r));
    }
    sort();
}

}  // namespace assist
