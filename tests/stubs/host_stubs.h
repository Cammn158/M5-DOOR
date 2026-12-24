#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "contracts/board_hal.h"

struct HostHttpCall {
    std::string url;
    int method;
    std::string body;
    std::string auth_header;
};

struct HostHttpMockReply {
    int err = 0;
    int status = 200;
    std::string body;
};

struct HostWsSentFrame {
    bool is_binary = false;
    std::string text;
    std::vector<uint8_t> bin;
};

// Reset all host stubs (NVS, fake clock, RTC, relay, audio, UART, HTTP/WS mocks)
void host_stub_reset_all(void);

// Task lifecycle helper for clean test exit
void host_stub_shutdown_tasks(void);

// Fake monotonic clock + esp_timer firing
void host_stub_set_time_us(int64_t now_us);
void host_stub_advance_time_us(int64_t delta_us);
void host_stub_advance_time_ms(int64_t delta_ms);
void host_stub_advance_time_sec(int64_t delta_sec);

// Controllable BM8563 RTC
void host_stub_set_rtc(int year, int mon, int mday, int wday, int hour, int min, int sec);
void host_stub_set_rtc_valid(bool valid);

// Relay inspection
bool host_stub_relay_is_energized(void);
int host_stub_relay_gpio(void);
uint8_t host_stub_relay_active_level(void);
uint32_t host_stub_relay_pulse_on_count(void);
uint32_t host_stub_relay_pulse_off_count(void);
uint32_t host_stub_relay_safe_init_count(void);
void host_stub_relay_reset_counters(void);

// Audio inspection
AudioMode host_stub_audio_mode(void);
uint8_t host_stub_audio_volume(void);
uint8_t host_stub_lcd_brightness(void);
std::vector<ChimeType> host_stub_audio_chimes(void);
void host_stub_audio_clear_chimes(void);

// Grove UART mock / loopback
void host_stub_uart_set_tx_hook(std::function<void(const std::string&)> hook);
void host_stub_uart_push_rx_line(const std::string& line);
std::vector<std::string> host_stub_uart_take_tx_lines(void);

// HTTP mock
void host_stub_http_set_handler(std::function<HostHttpMockReply(const HostHttpCall&)> handler);
std::vector<HostHttpCall> host_stub_http_calls(void);

// WebSocket mock
void host_stub_ws_simulate_connected(void);
void host_stub_ws_simulate_disconnected(void);
void host_stub_ws_simulate_text(const std::string& json_text);
void host_stub_ws_simulate_binary(const std::vector<uint8_t>& bytes);
std::vector<HostWsSentFrame> host_stub_ws_take_sent(void);
