#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "assist/vi_commands.h"

// Timers, alarms, reminders and delayed commands, with the rules of pi_assistant/assistant/reminders.py.
// Plain logic: the caller provides the clock, the lock and the file.
namespace assist {

struct Reminder {
    int id = 0;
    int64_t at = 0;  // local seconds, see vi_commands.h
    std::string text;
    vi::Repeat repeat = vi::Repeat::None;
    vi::Action action = vi::Action::Ring;
    vi::LightChange light;
    std::string song;
};

class Reminders {
public:
    static constexpr int kMax = 50;
    static constexpr int64_t kRingLateS = 3600;  // the panel was off: still worth telling
    static constexpr int64_t kActLateS = 300;    // but do not switch the lamp on an hour late

    bool add(const vi::ReminderRequest& wanted, Reminder* added);  // false = there are too many
    const std::vector<Reminder>& list() const { return items_; }   // soonest first
    bool cancel(int id);
    int cancel_all();

    // "Họp nhóm, 7 giờ ngày mai mỗi ngày"
    static std::string describe(const Reminder& r, int64_t now);

    // Those whose moment has come; repeating ones move to their next day. `changed` = save again.
    std::vector<Reminder> take_due(int64_t now, bool* changed);

    std::string save() const;
    void load(const std::string& saved);  // skips lines it cannot read

private:
    void sort();
    std::vector<Reminder> items_;
};

}  // namespace assist
