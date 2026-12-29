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
    WakeWord,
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

// Strict Waveshare 4B boot order:
// I2C0 (47/48) -> TCA9554 (0x20) -> AXP2101 (0x34) -> PCF85063 RTC (0x51)
// -> ST7701 480x480 RGB LCD + Backlight -> GT911 Touch -> BoxAudioCodec (ES8311 + ES7210)
esp_err_t board_hal_init(int initial_relay_gpio, uint8_t initial_relay_active_level);

// Checks if BOOT button (GPIO 0) is held continuously for 8000ms at boot for recovery reset.
bool board_is_recovery_hold_8s(void);

// Hardware RTC (PCF85063 at 0x51)
esp_err_t board_rtc_get(struct tm* out_tm);
esp_err_t board_rtc_set(const struct tm* in_tm);

// PMIC (AXP2101 at 0x34) & LCD Backlight (GPIO 4 active-LOW PWM)
esp_err_t board_pmic_get_battery(BatteryStatus* out);
esp_err_t board_lcd_set_brightness(uint8_t percent);

// Touch (GT911 at 0x5D) & LVGL Display/Input Driver Registration
bool board_touch_read(TouchPoint* out);
esp_err_t board_lvgl_register(void);

// Full-Duplex Audio (ES8311 DAC Speaker + ES7210 4-ch Mic ADC w/ AEC Ref)
// Playback uses a dedicated high-priority jitter ring buffer task (non-blocking).
esp_err_t board_audio_set_mode(AudioMode mode);
esp_err_t board_audio_set_volume(uint8_t percent);
// Read mono 16kHz mic PCM (channel 0)
esp_err_t board_audio_read_pcm(int16_t* dst, size_t samples, size_t* out_read, uint32_t timeout_ms);
// Read 2-ch interleaved 16kHz PCM [mic, aec_ref] for ESP-SR AFE ("MR" format).
// `frames` is the number of 2-channel frames (dst must hold frames * 2 int16_t).
esp_err_t board_audio_read_ref_pcm(int16_t* dst, size_t frames, size_t* out_frames, uint32_t timeout_ms);
// Enqueue mono 16kHz PCM into the non-blocking playback jitter buffer
esp_err_t board_audio_write_pcm(const int16_t* src, size_t samples, uint32_t timeout_ms);
// Immediately flush/abort buffered TTS audio (for barge-in)
void board_audio_flush_playback(void);
// Non-blocking chime / tone enqueue (never stalls HTTP or door tasks)
esp_err_t board_audio_play_chime(ChimeType chime);
esp_err_t board_audio_play_tone(uint16_t freq_hz, uint32_t duration_ms);
// Real-time speaker output amplitude (0..100) for expressive eye animation
uint8_t board_audio_get_playback_level(void);
// True while playback buffer is actively outputting audio
bool board_audio_is_playing(void);
// Samples written but not yet sent to the speaker
size_t board_audio_queued_samples(void);
// What is being streamed is music: chimes play in between instead of waiting for its end
void board_audio_set_background(bool background);

// Relay stubs (Waveshare 4B controls door via NUC Hub; optional local GPIO if configured)
esp_err_t board_relay_safe_init(int gpio_num, uint8_t active_level);
esp_err_t board_relay_set(bool energized);

// Unused Grove UART stubs (kept for contract compatibility)
esp_err_t board_cam_uart_init(void);
esp_err_t board_cam_uart_set_baud(int baud_rate);
esp_err_t board_cam_uart_send_line(const char* json_line);
int board_cam_uart_recv_line(char* buf, size_t max_len, uint32_t timeout_ms);
int board_cam_uart_read_bytes(uint8_t* dst, size_t max_len, uint32_t timeout_ms);
