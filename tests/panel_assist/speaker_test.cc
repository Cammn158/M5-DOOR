// What the panel does to every sound before the speaker (speaker_sound.h).
#include <cstdio>
#include <vector>

#include "speaker_sound.h"

static int g_failed = 0;
#define CHECK(ok) check((ok), #ok, __LINE__)
static void check(bool ok, const char* what, int line) {
    if (!ok) ++g_failed, std::printf("FAILED line %d: %s\n", line, what);
}

using Sound = std::vector<int16_t>;
static Sound tone(float hz, float loud) {
    Sound s(32000);
    for (size_t i = 0; i < s.size(); ++i) s[i] = static_cast<int16_t>(loud * std::sin(6.2831853f * hz * i / 16000));
    return s;
}
static Sound play(Sound s, float ceiling = 32000, size_t chunk = 240) {
    SpeakerSound speaker;
    speaker.set_ceiling(ceiling);
    for (size_t i = 0; i < s.size(); i += chunk) speaker.process(&s[i], std::min(chunk, s.size() - i));
    return s;
}
static float part(const Sound& s, float hz) {  // how loud this one frequency is in the last second
    double re = 0, im = 0;
    for (size_t i = s.size() - 16000; i < s.size(); ++i) {
        re += s[i] * std::cos(6.283185307 * hz * i / 16000);
        im += s[i] * std::sin(6.283185307 * hz * i / 16000);
    }
    return static_cast<float>(std::sqrt(re * re + im * im) / 8000);
}

int main() {
    for (const float ceiling : {32000.0f, 21000.0f}) {
        for (const float hz : {60.0f, 250.0f, 1000.0f, 5000.0f}) {
            for (const int16_t v : play(tone(hz, 32767), ceiling)) CHECK(std::abs(v) <= ceiling);
        }
    }
    CHECK(part(play(tone(1000, 1000)), 1000) > 3500);                               // quiet things are raised
    const Sound loud = play(tone(1000, 20000));
    CHECK(part(loud, 1000) > 28000 && part(loud, 3000) < part(loud, 1000) * 0.2f);  // loud ones are not torn
    const Sound low = play(tone(70, 8000));                                         // a low note: heard in its overtone
    CHECK(part(low, 140) > 3 * part(low, 70));
    CHECK(play(tone(300, 0)) == tone(300, 0));
    CHECK(play(tone(300, 9000)) == play(tone(300, 9000), 32000, 77));
    std::printf(g_failed ? "FAILED %d\n" : "ok\n", g_failed);
    return g_failed != 0;
}
