#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "xiaozhi_bridge.h"

// Pure touch-and-hold state machine helper (also host-testable)
struct XiaozhiTouchOutcome {
    bool barge_in_stopped;
    bool play_touch_chime;
    bool start_listening;
    bool stop_listening;
    bool show_offline_notice;
    XiaozhiState next_state;
    const char* subtitle;
};

class XiaozhiTouchMachine {
public:
    static constexpr uint32_t kHoldThresholdMs = 150;

    XiaozhiTouchOutcome on_press(XiaozhiState current_state);
    XiaozhiTouchOutcome on_hold_timer(uint32_t gen, bool ws_connected);
    XiaozhiTouchOutcome on_release(XiaozhiState current_state, bool ws_connected);

    uint32_t generation() const { return generation_; }
    bool is_pressed() const { return pressed_; }
    bool is_hold_confirmed() const { return hold_confirmed_; }

private:
    bool pressed_ = false;
    bool hold_confirmed_ = false;
    uint32_t generation_ = 0;
};

bool xiaozhi_is_connected(void);
