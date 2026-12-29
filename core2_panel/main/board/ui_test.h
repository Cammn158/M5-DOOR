#pragma once

#include "board_hal.h"
#include "lvgl.h"

// Touches and screenshots over the serial port, for checking the screens from a computer (scripts/ui_test.py).
// Only in the build "core2-panel-test"; it could open the door for anyone at the USB port.
#if CORE2_UI_TEST
void ui_test_start(void);
void ui_test_on_flush(const lv_area_t* area, const lv_color_t* pixels);
bool ui_test_touch(TouchPoint* out);
#else
inline void ui_test_start(void) {}
inline void ui_test_on_flush(const lv_area_t*, const lv_color_t*) {}
inline bool ui_test_touch(TouchPoint*) { return false; }
#endif
