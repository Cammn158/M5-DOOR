# ESP-IDF 5.4.0 moves the whole picture 16 px to the left, for good, whenever the RGB LCD driver
# restarts its DMA (after a late refill). This builds the driver from a corrected copy, made at
# configure time in the build folder, so the shared PlatformIO package stays untouched.
#
# Upstream fixes applied, in this order:
#   1a430290  reset the LCD FIFO before the GDMA channel (issues #15013, #19452), in IDF >= 5.4.1
#   c0fb05b   restart bounce buffer counting from 0 with every (re)start (issue #19070)
#   201ad05   resynchronize after too many refills too, not only after too few
#
# With an ESP-IDF that already has them the texts below are no longer found and the build stops here:
# remove this file and its include() then.

idf_component_get_property(_lcd_lib esp_lcd COMPONENT_LIB)
idf_component_get_property(_lcd_dir esp_lcd COMPONENT_DIR)
set(_src "${_lcd_dir}/rgb/esp_lcd_panel_rgb.c")
set(_dst "${CMAKE_BINARY_DIR}/patched_esp_lcd/esp_lcd_panel_rgb.c")

file(READ "${_src}" _code)
string(REPLACE "\r\n" "\n" _code "${_code}")

function(_lcd_replace old new)
    string(FIND "${_code}" "${old}" _at)
    if(_at EQUAL -1)
        message(FATAL_ERROR "fix_rgb_lcd_restart: ESP-IDF changed, text not found:\n${old}")
    endif()
    string(REPLACE "${old}" "${new}" _out "${_code}")
    set(_code "${_out}" PARENT_SCOPE)
endfunction()

_lcd_replace("    gdma_reset(panel->dma_chan);\n    lcd_ll_fifo_reset(panel->hal.dev);\n"
             "    lcd_ll_fifo_reset(panel->hal.dev);\n    gdma_reset(panel->dma_chan);\n")
_lcd_replace("        rgb_panel->bounce_pos_px = 0;\n        lcd_rgb_panel_fill_bounce_buffer("
             "        rgb_panel->bounce_pos_px = 0;\n        rgb_panel->bb_eof_count = 0;\n        lcd_rgb_panel_fill_bounce_buffer(")
_lcd_replace("panel->bb_eof_count < panel->expect_eof_count"
             "panel->bb_eof_count != panel->expect_eof_count")

set(_old "")
if(EXISTS "${_dst}")
    file(READ "${_dst}" _old)
endif()
if(NOT _old STREQUAL _code)
    file(WRITE "${_dst}" "${_code}")
endif()

get_target_property(_srcs ${_lcd_lib} SOURCES)
list(LENGTH _srcs _before)
list(FILTER _srcs EXCLUDE REGEX "rgb/esp_lcd_panel_rgb\\.c$")
list(LENGTH _srcs _after)
math(EXPR _removed "${_before} - ${_after}")
if(NOT _removed EQUAL 1)
    message(FATAL_ERROR "fix_rgb_lcd_restart: driver source not found in ${_lcd_lib}")
endif()
set_target_properties(${_lcd_lib} PROPERTIES SOURCES "${_srcs};${_dst}")
target_include_directories(${_lcd_lib} PRIVATE "${_lcd_dir}/rgb")
message(STATUS "esp_lcd: RGB driver replaced by the copy with the restart fixes")
