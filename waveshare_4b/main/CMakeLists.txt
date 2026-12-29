file(GLOB MAIN_SRCS
    "main.cc"
    "application.cc"
)

file(GLOB_RECURSE BOARD_SRCS
    "boards/waveshare_4b/*.cc"
    "boards/waveshare_4b/*.c"
)

file(GLOB_RECURSE DOOR_SRCS
    "lab_door/*.cc"
    "lab_door/*.c"
)

file(GLOB_RECURSE NET_SRCS
    "net_portal/*.cc"
    "net_portal/*.c"
)

file(GLOB_RECURSE XIAOZHI_SRCS
    "xiaozhi/*.cc"
    "xiaozhi/*.c"
)

file(GLOB_RECURSE IOT_SRCS
    "iot/*.cc"
)

file(GLOB ASSIST_SRCS
    "assist/*.cc"
)

set(UI_SRCS
    "ui_lcd/ui_lcd.cc"
    "ui_lcd/screen_eyes.cc"
    "ui_lcd/screen_clock.cc"
    "ui_lcd/screen_dashboard.cc"
    "ui_lcd/screen_quick_drawer.cc"
    "ui_lcd/screen_door_alert.cc"
    "ui_lcd/screen_music.cc"
    "ui_lcd/screen_alarm.cc"
    "ui_lcd/screen_phone.cc"
    "ui_lcd/phone_apps.cc"
    "ui_lcd/screen_qr.cc"
    "ui_lcd/clock_font_112.c"
    "ui_lcd/clock_font_70.c"
)

file(GLOB ASSET_SRCS
    "../../assets/*.c"
    "../../taiji_pi_s3/main/ui/fonts/vn_30.c"
)

set(ALL_APP_SRCS
    ${MAIN_SRCS}
    ${BOARD_SRCS}
    ${DOOR_SRCS}
    ${NET_SRCS}
    ${XIAOZHI_SRCS}
    ${IOT_SRCS}
    ${ASSIST_SRCS}
    ${UI_SRCS}
    ${ASSET_SRCS}
)

idf_component_register(
    SRCS ${ALL_APP_SRCS}
    INCLUDE_DIRS
        "."
        "include"
        "include/contracts"
        "../../assets"
        "../../shared"
    REQUIRES
        driver
        esp_driver_ledc
        esp_driver_i2c
        esp_driver_i2s
        esp_timer
        esp_wifi
        esp_netif
        esp_event
        esp_http_server
        esp_http_client
        esp_https_ota
        app_update
        nvs_flash
        mbedtls
        json
        esp_lcd
        esp_psram
        esp_system
        lwip
        log
        freertos
        vfs
        esp-tls
        lvgl
        littlefs
        esp_websocket_client
        78__esp-opus-encoder
        espressif__esp_lcd_st7701
        espressif__esp_lcd_panel_io_additions
        espressif__esp_io_expander_tca9554
        espressif__esp_lcd_touch_gt911
        espressif__esp_codec_dev
        espressif__esp-sr
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)

idf_component_get_property(lvgl_lib lvgl__lvgl COMPONENT_LIB)
if(NOT lvgl_lib)
    idf_component_get_property(lvgl_lib lvgl COMPONENT_LIB)
endif()
if(lvgl_lib)
    target_include_directories(${lvgl_lib} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/include")
endif()
