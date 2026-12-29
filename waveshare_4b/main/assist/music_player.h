#pragma once

#include <cstdint>
#include <string>

#include "contracts/assist_bridge.h"
#include "esp_err.h"

// Plays songs that the NUC Hub finds on YouTube, one after the other. It gives way to everything that is more
// important and goes on from the same moment afterwards.
namespace assist {

enum MusicHold : uint32_t {
    kHoldTalk = 1U << 0,
    kHoldAlarm = 1U << 1,
    kHoldDoor = 1U << 2,
    kHoldUser = 1U << 3,
};

esp_err_t music_init();
bool music_usable();  // there is a hub that knows songs, as far as we know
bool music_active();  // playing, paused, looking for a song or about to
void music_request(const std::string& query);  // now, before anything that is waiting
void music_queue(const std::string& query);
void music_skip();
void music_stop();
void music_hold(MusicHold why, bool on);  // returns when the speaker is free
bool music_held(MusicHold why);
void music_view(AssistView* out);
std::string music_describe();

}  // namespace assist
