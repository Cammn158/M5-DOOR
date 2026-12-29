// Host test of the panel's reminder store and playlist. Exits with 1 at the first failure.
#include <cstdio>
#include <cstdlib>

#include "assist/playlist.h"
#include "assist/reminders.h"

using assist::Playlist;
using assist::Reminder;
using assist::Reminders;

#define CHECK(ok)                                                    \
    do {                                                             \
        if (!(ok)) {                                                 \
            std::printf("%s:%d: %s\n", __FILE__, __LINE__, #ok);     \
            std::exit(1);                                            \
        }                                                            \
    } while (0)

namespace {

constexpr int64_t kDay = 86400;
const int64_t kFriday = 20721 * kDay + 14 * 3600 + 20 * 60;  // 25 September 2026, 14:20

vi::ReminderRequest wanted(int64_t at, const char* text, vi::Repeat repeat = vi::Repeat::None, vi::Action action = vi::Action::Ring) {
    vi::ReminderRequest r;
    r.at = at;
    r.text = text;
    r.repeat = repeat;
    r.action = action;
    return r;
}

void reminders_ring_once_and_survive_a_restart() {
    Reminders r;
    Reminder added;
    CHECK(r.add(wanted(kFriday + 600, "Họp\tnhóm"), &added) && added.id == 1);
    CHECK(r.add(wanted(kFriday + 60, "Uống nước"), &added) && added.id == 2);
    CHECK(r.list()[0].text == "Uống nước" && r.list()[1].text == "Họp nhóm");
    CHECK(Reminders::describe(r.list()[1], kFriday) == "Họp nhóm, 14 giờ 30 hôm nay");

    Reminders again;
    again.load(r.save());
    CHECK(again.save() == r.save() && again.list().size() == 2);

    bool changed = false;
    CHECK(again.take_due(kFriday, &changed).empty() && !changed);
    const auto due = again.take_due(kFriday + 60, &changed);
    CHECK(changed && due.size() == 1 && due[0].text == "Uống nước" && again.list().size() == 1);
    CHECK(again.add(wanted(kFriday + 900, "x"), &added) && added.id == 2);  // numbers are used again
    CHECK(!again.cancel(7) && again.cancel(2) && again.cancel_all() == 1 && again.list().empty());
}

void late_reminders() {
    bool changed;
    Reminders r;
    CHECK(r.add(wanted(kFriday, "ring"), nullptr) && r.add(wanted(kFriday, "act", vi::Repeat::None, vi::Action::Light), nullptr));
    Reminders later = r;
    CHECK(r.take_due(kFriday + 300, &changed).size() == 2);
    CHECK(later.take_due(kFriday + 301, &changed).size() == 1 && later.list().empty());
    CHECK(r.add(wanted(kFriday, "ring"), nullptr));
    CHECK(r.take_due(kFriday + 3601, &changed).empty() && changed && r.list().empty());
}

void repeating_reminders() {
    bool changed;
    Reminders r;
    CHECK(r.add(wanted(kFriday, "daily", vi::Repeat::Daily), nullptr) && r.add(wanted(kFriday, "week", vi::Repeat::Weekdays), nullptr));
    CHECK(r.take_due(kFriday, &changed).size() == 2);
    CHECK(r.list()[0].at == kFriday + kDay && r.list()[1].at == kFriday + 3 * kDay);  // Saturday, Monday
    CHECK(r.take_due(kFriday + 400 * kDay + 7200, &changed).empty());                 // switched off for a year
    CHECK(r.list().size() == 2 && r.list()[0].at > kFriday + 400 * kDay + 7200 && r.list()[0].at % kDay == kFriday % kDay);
    CHECK(vi::moment(r.list()[1].at).weekday <= 4);
}

void broken_file() {
    Reminders r;
    r.load("");
    r.load("garbage");
    CHECK(r.list().empty());
    r.load("reminders 1\nx\ty\n1\t100\t0\t9\t0\t0\t\t\tbad action\n99\t100\t0\t0\t0\t0\t\t\tbad id\n"
           "3\t100\t1\t3\t0\t0\t\tLạc Trôi\tBật nhạc\n4\t100\t0\t0\t0\t0\t\t\tcut of");
    CHECK(r.list().size() == 1 && r.list()[0].id == 3 && r.list()[0].song == "Lạc Trôi");
    for (int i = 0; i < Reminders::kMax - 1; ++i) CHECK(r.add(wanted(kFriday + i, "x"), nullptr));
    CHECK(!r.add(wanted(kFriday, "too many"), nullptr));
}

void playlist() {
    Playlist p;
    Playlist::Want w;
    CHECK(!p.take_next(&w));
    p.add("two");
    p.play_now("one");
    CHECK(p.titles().size() == 2 && p.take_next(&w) && w.query == "one" && !w.by_itself);
    p.started("id1");
    CHECK(p.take_next(&w) && w.query == "two");
    for (int i = 0; i < Playlist::kAutoplay; ++i) CHECK(p.take_next(&w) && w.query.empty() && w.by_itself);
    CHECK(!p.take_next(&w));
    p.skip();  // asked for, so a failure must be told
    CHECK(p.take_next(&w) && w.query.empty() && !w.by_itself);
    p.play_now("three");
    CHECK(p.take_next(&w));
    p.clear();
    CHECK(!p.take_next(&w) && !p.waiting());
    for (int i = 0; i < 40; ++i) p.started(std::to_string(i));
    CHECK(p.played().size() == Playlist::kRemembered && p.played().back() == "39");
}

}  // namespace

int main() {
    reminders_ring_once_and_survive_a_restart();
    late_reminders();
    repeating_reminders();
    broken_file();
    playlist();
    std::printf("ok\n");
}
