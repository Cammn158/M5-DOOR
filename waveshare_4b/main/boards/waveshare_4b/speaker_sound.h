#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

// Makes the panel's small speaker sound louder and fuller. It cannot play what is below about 150 Hz, so that part is
// left out (it only makes the speaker rattle) and its overtones are added instead: the ear hears the low note in them.
// Then the warm middle is raised, and a compressor with a look-ahead limiter makes everything loud without distortion.
class SpeakerSound {
public:
    // The highest sample that comes out. Near full volume the DAC adds gain of its own and would clip.
    void set_ceiling(float ceiling) { ceiling_ = ceiling; }

    void reset() {
        for (Biquad* f : {&rumble_, &rumble2_, &low_, &low2_, &overtones_, &overtones2_, &warm_, &clear_}) f->z1 = f->z2 = 0;
        std::fill(delay_, delay_ + LOOK_AHEAD, 0.0f);
        level_ = 0;
        held_ = gain_ = 1;
        hold_ = at_ = 0;
    }

    void process(int16_t* pcm, size_t samples) {
        const float ceiling = ceiling_;
        for (size_t i = 0; i < samples; ++i) {
            const float x = pcm[i];
            const float low = low2_.run(low_.run(x));
            const float overtones = overtones2_.run(overtones_.run(std::fabs(low)));
            float y = rumble2_.run(rumble_.run(x)) + OVERTONES * overtones;
            y = clear_.run(warm_.run(y));

            // Quiet parts are raised by the full MAKEUP, loud ones less.
            level_ += (y * y - level_) * (y * y > level_ ? LEVEL_UP : LEVEL_DOWN);
            const float loud = level_ * (1.0f / (KNEE * KNEE));
            y *= loud > 1 ? MAKEUP / std::sqrt(std::sqrt(loud)) : MAKEUP;  // 2:1 above the knee
            // Rounds short peaks off, which is less audible than turning everything down for them.
            const float over = std::fabs(y) / ceiling - ROUND;
            if (over > 0) y = std::copysign(ceiling * (ROUND + over / (1 + over / ROUND_MAX)), y);

            // The limiter sees each peak LOOK_AHEAD samples before it is played.
            const float peak = std::fabs(y);
            const float wanted = peak > ceiling ? ceiling / peak : 1;
            if (wanted <= held_) {
                held_ = wanted;
                hold_ = LOOK_AHEAD;
            } else if (hold_ > 0) {
                --hold_;
            } else {
                held_ += (wanted - held_) * RELEASE;
            }
            gain_ += (held_ - gain_) * (held_ < gain_ ? ATTACK : RELEASE);
            const float out = delay_[at_] * gain_;
            delay_[at_] = y;
            at_ = (at_ + 1) % LOOK_AHEAD;
            pcm[i] = static_cast<int16_t>(std::clamp(out, -ceiling, ceiling));
        }
    }

private:
    struct Biquad {
        float b0, b1, b2, a1, a2;
        float z1 = 0, z2 = 0;
        float run(float x) {
            const float y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            return y;
        }
    };
    enum class Kind { LowPass, HighPass, Peak };
    static Biquad filter(Kind kind, float hz, float q, float db = 0) {  // Audio EQ Cookbook, R. Bristow-Johnson
        const float w = 2 * 3.14159265f * hz / 16000, c = std::cos(w), alpha = std::sin(w) / (2 * q);
        const float a = std::pow(10.0f, db / 40), a0 = kind == Kind::Peak ? 1 + alpha / a : 1 + alpha;
        const float a2 = kind == Kind::Peak ? 1 - alpha / a : 1 - alpha;
        const float edge = kind == Kind::LowPass ? (1 - c) / 2 : (1 + c) / 2;
        const float b0 = kind == Kind::Peak ? 1 + alpha * a : edge;
        const float b1 = kind == Kind::Peak ? -2 * c : kind == Kind::LowPass ? 1 - c : -(1 + c);
        const float b2 = kind == Kind::Peak ? 1 - alpha * a : edge;
        return {b0 / a0, b1 / a0, b2 / a0, -2 * c / a0, a2 / a0};
    }

    static constexpr size_t LOOK_AHEAD = 48;       // 3 ms
    static constexpr float ATTACK = 0.10f;         // there within LOOK_AHEAD
    static constexpr float RELEASE = 1.0f / 1600;  // 100 ms
    static constexpr float LEVEL_UP = 1.0f / 160;  // 10 ms
    static constexpr float LEVEL_DOWN = 1.0f / 3200;
    static constexpr float ROUND = 0.8f, ROUND_MAX = 0.5f;  // from 80 % of the ceiling, to at most 130 %
    static constexpr float KNEE = 6000;            // RMS
    static constexpr float MAKEUP = 4.0f;
    static constexpr float OVERTONES = 1.8f;

    // Fourth-order edges from two second-order halves (Butterworth)
    Biquad rumble_ = filter(Kind::HighPass, 110, 0.541f), rumble2_ = filter(Kind::HighPass, 110, 1.307f);
    Biquad low_ = filter(Kind::LowPass, 150, 0.541f), low2_ = filter(Kind::LowPass, 150, 1.307f);
    Biquad overtones_ = filter(Kind::HighPass, 130, 0.707f), overtones2_ = filter(Kind::LowPass, 600, 0.707f);
    Biquad warm_ = filter(Kind::Peak, 260, 0.7f, 6);
    Biquad clear_ = filter(Kind::Peak, 2800, 0.7f, 3);

    float ceiling_ = 32000;
    float delay_[LOOK_AHEAD] = {};
    size_t at_ = 0, hold_ = 0;
    float level_ = 0, held_ = 1, gain_ = 1;
};
