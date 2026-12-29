# Most sources are those of the panel. What depends on its hardware is replaced: the drivers (board/), the wake word
# engine (voice/) and the screens (ui/), which are drawn for 320x240 here.
get_filename_component(REPO "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(PANEL "${REPO}/waveshare_4b/main")
set(DOOR_BOARD "${REPO}/main/boards/m5stack_core2_door")

file(GLOB OWN_SRCS "*.cc" "board/*.cc" "voice/*.cc" "ui/*.cc" "ui/*.c")
file(GLOB PANEL_SRCS
    "${PANEL}/application.cc"
    "${PANEL}/assist/*.cc"
    "${PANEL}/iot/*.cc"
    "${PANEL}/lab_door/*.cc"
    "${PANEL}/net_portal/*.cc"
    "${PANEL}/xiaozhi/*.cc"
    "${PANEL}/ui_lcd/ui_lcd.cc"
)
list(REMOVE_ITEM PANEL_SRCS "${PANEL}/xiaozhi/wake_word_engine.cc")

idf_component_register(
    SRCS
        ${OWN_SRCS}
        ${PANEL_SRCS}
        "${DOOR_BOARD}/axp192_pmic.cc"
        "${DOOR_BOARD}/bm8563_rtc.cc"
        "${REPO}/assets/vn_font_16.c"
        "${REPO}/taiji_pi_s3/main/ui/fonts/vn_22.c"
        "${PANEL}/ui_lcd/clock_font_70.c"
    INCLUDE_DIRS
        "."
        "${PANEL}"
        "${PANEL}/include"
        "${PANEL}/include/contracts"
        "${PANEL}/ui_lcd"
        "${PANEL}/xiaozhi"
        "${DOOR_BOARD}"
        "${REPO}/assets"
        "${REPO}/shared"
    REQUIRES
        driver
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_i2s
        esp_driver_spi
        esp_driver_uart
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
        esp_psram
        esp_system
        spi_flash
        lwip
        log
        freertos
        vfs
        esp-tls
        lvgl
        littlefs
        esp_websocket_client
        78__esp-opus-encoder
        espressif__esp-sr
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)

# See board/flash_proxy.cc
foreach(name esp_flash_read esp_flash_write esp_flash_erase_region spi_flash_mmap spi_flash_munmap)
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${name}")
endforeach()

idf_component_get_property(lvgl_lib lvgl__lvgl COMPONENT_LIB)
target_include_directories(${lvgl_lib} PRIVATE "${PANEL}/include")
