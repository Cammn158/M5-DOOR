#pragma once

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "driver/uart.h"
#include "sdkconfig.h"

// ============================================================================
// M5Stack Core2 Internal I2C0 Bus (AXP192, BM8563, FT6336U)
// ============================================================================
#define CORE2_I2C_PORT           I2C_NUM_0
#define CORE2_I2C_SDA_GPIO       GPIO_NUM_21
#define CORE2_I2C_SCL_GPIO       GPIO_NUM_22
#define CORE2_I2C_FREQ_HZ        400000

#define AXP192_I2C_ADDR          0x34
#define BM8563_I2C_ADDR          0x51
#define FT6336U_I2C_ADDR         0x38

// ============================================================================
// Display (ILI9342C on SPI3) & Capacitive Touch (FT6336U)
// ============================================================================
#define LCD_SPI_HOST             SPI3_HOST
#define LCD_SPI_SCK_GPIO         GPIO_NUM_18
#define LCD_SPI_MOSI_GPIO        GPIO_NUM_23
#define LCD_SPI_CS_GPIO          GPIO_NUM_5
#define LCD_SPI_DC_GPIO          GPIO_NUM_15
#define LCD_SPI_CLOCK_HZ         (40 * 1000 * 1000)
#define LCD_WIDTH                320
#define LCD_HEIGHT               240

#define TOUCH_INT_GPIO           GPIO_NUM_39
#define CORE2_RECOVERY_HOLD_MS   8000

// ============================================================================
// Half-Duplex Audio: SPM1423 (PDM Mic) + NS4168 (I2S Speaker) sharing GPIO 0
// ============================================================================
#define AUDIO_I2S_PORT           I2S_NUM_0
#define AUDIO_I2S_BCLK_GPIO      GPIO_NUM_12
#define AUDIO_SHARED_CLK_GPIO    GPIO_NUM_0   // Shared: I2S LRCK (TX) & PDM CLK (RX)
#define AUDIO_I2S_DOUT_GPIO      GPIO_NUM_2
#define AUDIO_PDM_DATA_GPIO      GPIO_NUM_34
#define AUDIO_SAMPLE_RATE_HZ     16000
#define AUDIO_DEFAULT_VOLUME     75

// ============================================================================
// Door Relay (Default Core2 Grove Port A Red) & ExtPort for Core2 Alternatives
// ============================================================================
#define RELAY_DEFAULT_GPIO       GPIO_NUM_32
#define RELAY_DEFAULT_ACTIVE_LVL 1

// ExtPort for Core2 GPIO Alternatives (reconfigurable via /admin)
#define EXTPORT_B_IO_GPIO        GPIO_NUM_26
#define EXTPORT_B_IN_GPIO        GPIO_NUM_36
#define EXTPORT_E_GPIO_A         GPIO_NUM_27
#define EXTPORT_E_GPIO_B         GPIO_NUM_19

// ============================================================================
// ExtPort for Core2 Port C <-> AtomS3R-Cam Grove Port A (UART_NUM_2, 115200 8N1)
// ============================================================================
#define CAM_UART_PORT            UART_NUM_2
#define CAM_UART_BAUD            115200
#define CAM_UART_BAUD_FAST       921600
#define CAM_UART_RX_BUF_SIZE     8192
#define CAM_UART_TX_BUF_SIZE     1024

#if defined(CONFIG_CAM_UART_SWAP_PINS) && CONFIG_CAM_UART_SWAP_PINS
#define CAM_UART_TX_GPIO         GPIO_NUM_13
#define CAM_UART_RX_GPIO         GPIO_NUM_14
#else
#define CAM_UART_TX_GPIO         GPIO_NUM_14
#define CAM_UART_RX_GPIO         GPIO_NUM_13
#endif
