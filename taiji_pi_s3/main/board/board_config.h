#pragma once

#include <driver/gpio.h>
#include <driver/spi_master.h>

// Taiji Pi S3 (JC3636W518 / ST77916 360x360 round QSPI LCD + CST816S touch)
// Set to 1 if your board batch uses a PDM mic instead of standard I2S mic.
#ifndef TAIJI_MIC_PDM
#define TAIJI_MIC_PDM 0
#endif

// 1 = desk assistant: wake word + screen for a Raspberry Pi over USB (app_assistant.cc).
// 0 = standalone: this board talks to Xiaozhi by itself over Wi-Fi (main.cc).
#ifndef TAIJI_HOST_LINK
#define TAIJI_HOST_LINK 1
#endif

// WakeNet model to prefer: wn9_jarvis_tts | wn9_hiesp | wn9_nihaoxiaozhi_tts
#ifndef TAIJI_WAKE_MODEL
#define TAIJI_WAKE_MODEL "wn9_jarvis_tts"
#endif
// Second wake word listened for at the same time.
#ifndef TAIJI_WAKE_MODEL_2
#define TAIJI_WAKE_MODEL_2 "wn9_hiesp"
#endif

// Speaker amp mute (LOW = muted; kept muted because this node has no speaker output)
#define AUDIO_MUTE_PIN          GPIO_NUM_48

// Microphone (16kHz for ESP-SR WakeNet9)
#define AUDIO_MIC_SAMPLE_RATE   16000
#define AUDIO_MIC_SCK_PIN       GPIO_NUM_42
#define AUDIO_MIC_WS_PIN        GPIO_NUM_45
#define AUDIO_MIC_SD_PIN        GPIO_NUM_46

// Display (ST77916 QSPI 360x360 round)
#define DISPLAY_WIDTH           360
#define DISPLAY_HEIGHT          360
#define DISPLAY_MIRROR_X        true
#define DISPLAY_MIRROR_Y        true
#define DISPLAY_SWAP_XY         false

#define QSPI_LCD_HOST           SPI2_HOST
#define QSPI_LCD_PCLK           GPIO_NUM_9
#define QSPI_LCD_CS             GPIO_NUM_10
#define QSPI_LCD_DATA0          GPIO_NUM_11
#define QSPI_LCD_DATA1          GPIO_NUM_12
#define QSPI_LCD_DATA2          GPIO_NUM_13
#define QSPI_LCD_DATA3          GPIO_NUM_14
#define QSPI_LCD_RST            GPIO_NUM_47
#define QSPI_LCD_BL             GPIO_NUM_15
#define QSPI_LCD_PCLK_HZ        (40 * 1000 * 1000)

// Touch (CST816S on I2C1, addr 0x15)
#define TP_I2C_PORT             I2C_NUM_1
#define TP_I2C_SDA              GPIO_NUM_7
#define TP_I2C_SCL              GPIO_NUM_8
#define TP_RST_PIN              GPIO_NUM_40
#define TP_INT_PIN              GPIO_NUM_41
#define TP_CST816S_ADDR         0x15

// Compile-time defaults (can be overridden by NVS namespace "taiji_cfg" via Serial CLI)
#ifndef TAIJI_DEFAULT_WIFI_SSID
#define TAIJI_DEFAULT_WIFI_SSID "RD-SEAI_2.4G"
#endif
#ifndef TAIJI_DEFAULT_WIFI_PASS
#define TAIJI_DEFAULT_WIFI_PASS ""
#endif
#ifndef TAIJI_DEFAULT_TARGET_URL
#define TAIJI_DEFAULT_TARGET_URL ""
#endif
#ifndef TAIJI_DEFAULT_OTA_URL
#define TAIJI_DEFAULT_OTA_URL "https://aclab-3.tail700392.ts.net/xiaozhi/ota/"
#endif
