#pragma once

#ifdef __has_include
#  if __has_include("lvgl.h")
#    include "lvgl.h"
#  else
#    include "lvgl/lvgl.h"
#  endif
#else
#  include "lvgl.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

extern const lv_font_t clock_font_112;

#ifdef __cplusplus
}
#endif
