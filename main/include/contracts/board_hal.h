#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "esp_err.h"

enum class AudioMode {
    Idle,
    RxMic,
    TxSpeaker,
};

enum class ChimeType {
    TouchHold,
    Doorbell,
    UnlockOk,
    AccessDenied,
};

struct BatteryStatus {
    float voltage_v;
    uint8_t percent;
    bool usb_powered;
    bool charging;
};

struct TouchPoint {
    bool pressed;
    uint16_t x;
    uint16_t y;
    uint32_t hold_ms;
};

// Strict boot order AFTER NVS read:
// AXP192 -> BM8563 -> board_relay_safe_init(initial_relay_gpio, initial_relay_active_level)
// -> ILI9342C/FT6336U -> Audio(Idle) -> Grove UART2.
esp_err_t board_hal_init(int initial_relay_gpio, uint8_t initial_relay_active_level);

// Checks if power button / screen corner touch is held continuously for 8000ms at boot
// for Admin/Wi-Fi recovery reset.
bool board_is_recovery_hold_8s(void);

// Hardware RTC (BM8563)
esp_err_t board_rtc_get(struct tm* out_tm);
esp_err_t board_rtc_set(const struct tm* in_tm);

// PMIC (AXP192) & LCD Backlight
esp_err_t board_pmic_get_battery(BatteryStatus* out);
esp_err_t board_lcd_set_brightness(uint8_t percent);

// Touch (FT6336U) & LVGL Display/Input Driver Registration
bool board_touch_read(TouchPoint* out);
esp_err_t board_lvgl_register(void);

// Half-Duplex Audio (SPM1423 PDM Mic / NS4168 I2S Speaker sharing GPIO 0)
// Internally mutex-protected.
esp_err_t board_audio_set_mode(AudioMode mode);
esp_err_t board_audio_set_volume(uint8_t percent);
esp_err_t board_audio_read_pcm(int16_t* dst, size_t samples, size_t* out_read, uint32_t timeout_ms);
esp_err_t board_audio_write_pcm(const int16_t* src, size_t samples, uint32_t timeout_ms);
esp_err_t board_audio_play_chime(ChimeType chime);
esp_err_t board_audio_play_tone(uint16_t freq_hz, uint32_t duration_ms);

// Relay Hardware Control (called during boot & ONLY by main/lab_door/relay_controller)
esp_err_t board_relay_safe_init(int gpio_num, uint8_t active_level);
esp_err_t board_relay_set(bool energized);

// Grove Port C UART2 Transport (Core2 <-> AtomS3R-Cam; NEVER accessed from xiaozhi)
esp_err_t board_cam_uart_init(void);
esp_err_t board_cam_uart_set_baud(int baud_rate);
esp_err_t board_cam_uart_send_line(const char* json_line);
int board_cam_uart_recv_line(char* buf, size_t max_len, uint32_t timeout_ms);
int board_cam_uart_read_bytes(uint8_t* dst, size_t max_len, uint32_t timeout_ms);
