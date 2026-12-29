#pragma once
#include <atomic>
#include <cstdint>
struct Application {
    static Application& GetInstance() { static Application app; return app; }
    void NotifyUserInteraction() { ++woken; }
    void RequestSaveVolume(uint8_t percent) { volume = percent; }
    void GetEffectiveDisplayAudio(uint8_t* brightness, uint8_t* out) const { *brightness = 80; *out = volume; }
    std::atomic<int> woken{0}, volume{50};
};
