#pragma once

#include "driver/gpio.h"
#include "driver/uart.h"

namespace atoms3r {

// AtomS3R-Cam (ESP32-S3-PICO-1-N8R8) + GC0308 Camera Pinout (SPEC §2.3)
constexpr gpio_num_t kCamPinPwdn  = GPIO_NUM_18;  // Active LOW: drive 0 and wait >=500ms before init
constexpr int        kCamPwdnActiveLevel = 0;
constexpr uint32_t   kCamPwdnDelayMs     = 550;  // >= 500ms mandatory stabilization delay
constexpr int        kCamPinReset = -1;          // Not connected

constexpr gpio_num_t kCamPinXclk  = GPIO_NUM_21;
constexpr gpio_num_t kCamPinSiod  = GPIO_NUM_12;
constexpr gpio_num_t kCamPinSioc  = GPIO_NUM_9;
constexpr gpio_num_t kCamPinVsync = GPIO_NUM_10;
constexpr gpio_num_t kCamPinHref  = GPIO_NUM_14;
constexpr gpio_num_t kCamPinPclk  = GPIO_NUM_40;

// Parallel 8-bit DVP Data Bus D0..D7
constexpr gpio_num_t kCamPinD0 = GPIO_NUM_3;
constexpr gpio_num_t kCamPinD1 = GPIO_NUM_42;
constexpr gpio_num_t kCamPinD2 = GPIO_NUM_46;
constexpr gpio_num_t kCamPinD3 = GPIO_NUM_48;
constexpr gpio_num_t kCamPinD4 = GPIO_NUM_4;
constexpr gpio_num_t kCamPinD5 = GPIO_NUM_17;
constexpr gpio_num_t kCamPinD6 = GPIO_NUM_11;
constexpr gpio_num_t kCamPinD7 = GPIO_NUM_13;

// Grove Port A (HY2.0-4P): Black=GND, Red=5V, White=GPIO1, Yellow=GPIO2
// M5Stack Mini 3A Relay Unit (U023) uses the Yellow wire (DIN/Signal) -> GPIO_NUM_2.
constexpr gpio_num_t  kRelayDefaultGpio        = GPIO_NUM_2;  // Yellow wire on Grove Port A
constexpr gpio_num_t  kRelayAltGpio            = GPIO_NUM_1;  // White wire on Grove Port A
constexpr uint8_t     kRelayDefaultActiveLevel = 1;           // Active HIGH for M5 Relay Unit
constexpr uint32_t    kRelayDefaultPulseMs     = 3000;        // 3s one-shot pulse (auto-off)
constexpr uint32_t    kRelayMinPulseMs         = 300;
constexpr uint32_t    kRelayMaxPulseMs         = 10000;

// Legacy Grove UART constants kept for compatibility with host tests
constexpr uart_port_t kGroveUartNum    = UART_NUM_1;
constexpr gpio_num_t  kGroveUartRxPin  = GPIO_NUM_1;   // White
constexpr gpio_num_t  kGroveUartTxPin  = GPIO_NUM_2;   // Yellow
constexpr int         kGroveUartBaud   = 115200;

// Atomic Echo Base (ES8311 Full-Duplex Audio Codec + NS4150B Amp + PI4IOE5V6408)
// Zero pin overlap with GC0308 camera or Grove Port A Relay (GPIO 1 / GPIO 2).
constexpr gpio_num_t  kEchoI2cSdaPin   = GPIO_NUM_38;
constexpr gpio_num_t  kEchoI2cSclPin   = GPIO_NUM_39;
constexpr uint8_t     kEchoPi4ioAddr   = 0x43;         // 7-bit I2C addr (Pin 0 = NS4150B Amp EN)
constexpr uint8_t     kEchoEs8311Addr7 = 0x18;         // 7-bit I2C addr (8-bit 0x30 for esp_codec_dev)
constexpr gpio_num_t  kEchoI2sBclkPin  = GPIO_NUM_8;
constexpr gpio_num_t  kEchoI2sWsPin    = GPIO_NUM_6;
constexpr gpio_num_t  kEchoI2sDoutPin  = GPIO_NUM_5;   // MCU -> ES8311 Speaker
constexpr gpio_num_t  kEchoI2sDinPin   = GPIO_NUM_7;   // ES8311 Mic -> MCU
constexpr uint32_t    kEchoSampleRate  = 16000;

}  // namespace atoms3r
