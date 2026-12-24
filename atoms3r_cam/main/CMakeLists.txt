idf_component_register(
    SRCS
        "main.cc"
        "face_store.cc"
        "grove_uart_proto.cc"
        "door_policy.cc"
        "door_relay.cc"
    INCLUDE_DIRS
        "."
    REQUIRES
        driver
        nvs_flash
        esp_timer
        esp_psram
        esp32-camera
        esp-dl
        human_face_detect
        human_face_recognition
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
