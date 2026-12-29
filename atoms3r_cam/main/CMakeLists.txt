idf_component_register(
    SRCS
        "main.cc"
        "face_store.cc"
        "face_intent_gate.cc"
        "grove_uart_proto.cc"
        "door_policy.cc"
        "door_relay.cc"
        "echo_audio.cc"
    INCLUDE_DIRS
        "."
    REQUIRES
        driver
        esp_driver_i2c
        esp_driver_i2s
        nvs_flash
        esp_timer
        esp_psram
        esp32-camera
        esp-dl
        human_face_detect
        human_face_recognition
        espressif__esp_codec_dev
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
