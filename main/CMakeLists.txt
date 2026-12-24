file(GLOB MAIN_SRCS
    "main.cc"
    "application.cc"
)

file(GLOB_RECURSE BOARD_SRCS
    "boards/m5stack_core2_door/*.cc"
    "boards/m5stack_core2_door/*.c"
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

file(GLOB_RECURSE UI_SRCS
    "ui_lcd/*.cc"
    "ui_lcd/*.c"
)

file(GLOB ASSET_SRCS
    "../assets/*.c"
)

set(ALL_APP_SRCS
    ${MAIN_SRCS}
    ${BOARD_SRCS}
    ${DOOR_SRCS}
    ${NET_SRCS}
    ${XIAOZHI_SRCS}
    ${UI_SRCS}
    ${ASSET_SRCS}
)

idf_component_register(
    SRCS ${ALL_APP_SRCS}
    INCLUDE_DIRS
        "."
        "include"
        "include/contracts"
        "../assets"
    REQUIRES
        driver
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
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
