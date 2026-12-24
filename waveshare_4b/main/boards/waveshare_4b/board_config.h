#pragma once

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_io_expander_tca9554.h"

// ============================================================================
// Waveshare ESP32-S3-Touch-LCD-4B Hardware Pinout (Verified from board BSP)
// ============================================================================

// Shared I2C0 Bus: TCA9554 (0x20), AXP2101 (0x34), ES8311 (0x18), ES7210 (0x40),
//                  PCF85063 RTC (0x51), GT911 Touch (0x5D)
#define WS4B_I2C_PORT               I2C_NUM_0
#define WS4B_I2C_SDA_GPIO           GPIO_NUM_47
#define WS4B_I2C_SCL_GPIO           GPIO_NUM_48
#define WS4B_I2C_FREQ_HZ            400000

#define WS4B_TCA9554_ADDR           ESP_IO_EXPANDER_I2C_TCA9554_ADDRESS_000
#define WS4B_AXP2101_ADDR           0x34
#define WS4B_PCF85063_ADDR          0x51
#define WS4B_ES8311_ADDR            0x30  // 8-bit address (0x18 << 1) for esp_codec_dev
#define WS4B_ES7210_ADDR            0x80  // 8-bit address (0x40 << 1) for esp_codec_dev

// BOOT button (active LOW)
#define WS4B_BOOT_BTN_GPIO          GPIO_NUM_0
#define WS4B_RECOVERY_HOLD_MS       8000

// ============================================================================
// 4-inch 480x480 IPS RGB LCD (ST7701 + TCA9554 3-wire SPI)
// ============================================================================
#define LCD_WIDTH                   480
#define LCD_HEIGHT                  480

#define BSP_LCD_VSYNC               GPIO_NUM_3
#define BSP_LCD_HSYNC               GPIO_NUM_46
#define BSP_LCD_DE                  GPIO_NUM_17
#define BSP_LCD_PCLK                GPIO_NUM_9
#define BSP_LCD_DISP                GPIO_NUM_NC
#define BSP_LCD_DATA0               GPIO_NUM_40
#define BSP_LCD_DATA1               GPIO_NUM_41
#define BSP_LCD_DATA2               GPIO_NUM_42
#define BSP_LCD_DATA3               GPIO_NUM_2
#define BSP_LCD_DATA4               GPIO_NUM_1
#define BSP_LCD_DATA5               GPIO_NUM_21
#define BSP_LCD_DATA6               GPIO_NUM_8
#define BSP_LCD_DATA7               GPIO_NUM_18
#define BSP_LCD_DATA8               GPIO_NUM_45
#define BSP_LCD_DATA9               GPIO_NUM_38
#define BSP_LCD_DATA10              GPIO_NUM_39
#define BSP_LCD_DATA11              GPIO_NUM_10
#define BSP_LCD_DATA12              GPIO_NUM_11
#define BSP_LCD_DATA13              GPIO_NUM_12
#define BSP_LCD_DATA14              GPIO_NUM_13
#define BSP_LCD_DATA15              GPIO_NUM_14

#define BSP_LCD_IO_SPI_CS           IO_EXPANDER_PIN_NUM_0
#define BSP_LCD_IO_SPI_SDA          IO_EXPANDER_PIN_NUM_1
#define BSP_LCD_IO_SPI_SCL          IO_EXPANDER_PIN_NUM_2

#define DISPLAY_BACKLIGHT_PIN       GPIO_NUM_4
#define DISPLAY_BACKLIGHT_INVERT    true

// ============================================================================
// Full-Duplex Audio: ES8311 DAC (Speaker) + ES7210 4-ch ADC (Mic + AEC Ref)
// Sample rate 16kHz matches ESP-SR WakeNet9/AFE and Xiaozhi Opus natively.
// ============================================================================
#define AUDIO_I2S_PORT              I2S_NUM_0
#define AUDIO_SAMPLE_RATE_HZ        16000
#define AUDIO_DEFAULT_VOLUME        80
#define AUDIO_I2S_GPIO_MCLK         GPIO_NUM_5
#define AUDIO_I2S_GPIO_WS           GPIO_NUM_7
#define AUDIO_I2S_GPIO_BCLK         GPIO_NUM_16
#define AUDIO_I2S_GPIO_DIN          GPIO_NUM_15
#define AUDIO_I2S_GPIO_DOUT         GPIO_NUM_6
#define AUDIO_CODEC_PA_PIN          GPIO_NUM_NC

// Relay default (disabled / NUC Hub primary)
#define RELAY_DEFAULT_GPIO          -1
#define RELAY_DEFAULT_ACTIVE_LVL    1
