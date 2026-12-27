idf_component_register(
    SRCS
        "main.cc"
        "app_assistant.cc"
        "link/host_link.cc"
        "link/now_hub.cc"
        "ui/ui_assistant.cc"
        "ui/fonts/vn_18.c"
        "ui/fonts/vn_22.c"
        "ui/fonts/vn_30.c"
        "board/taiji_board.cc"
        "wake/wake_word_engine.cc"
        "net/wifi_connect.cc"
        "xiaozhi/ota_manager.cc"
        "xiaozhi/xiaozhi_lite.cc"
        "ui/ui_round.cc"
    INCLUDE_DIRS
        "."
        "include"
        "board"
        "link"
        "../../shared"
        "wake"
        "net"
        "xiaozhi"
        "ui"
    REQUIRES
        driver
        esp_driver_ledc
        esp_driver_i2c
        esp_driver_i2s
        esp_driver_spi
        esp_driver_usb_serial_jtag
        esp_timer
        esp_wifi
        esp_netif
        esp_event
        esp_http_client
        esp_websocket_client
        esp-tls
        mbedtls
        nvs_flash
        json
        esp_lcd
        esp_psram
        esp_system
        spi_flash
        lwip
        log
        freertos
        lvgl
        espressif__esp_lcd_st77916
        espressif__esp-sr
        78__esp-opus-encoder
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)

idf_component_get_property(lvgl_lib lvgl__lvgl COMPONENT_LIB)
if(NOT lvgl_lib)
    idf_component_get_property(lvgl_lib lvgl COMPONENT_LIB)
endif()
if(lvgl_lib)
    target_include_directories(${lvgl_lib} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/include")
endif()
