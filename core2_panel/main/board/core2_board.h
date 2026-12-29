#pragma once

#include <cstdint>

// The three circles printed under the screen, which are part of the touch surface. Returns 0, 1 or 2 (left to right)
// once for every tap on one of them, else -1. From the LVGL task.
int core2_board_take_button(void);
