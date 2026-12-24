#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "contracts/board_hal.h"
#include "driver/i2c_master.h"
#include "esp_err.h"

esp_err_t axp192_init(i2c_master_bus_handle_t i2c_bus);
esp_err_t axp192_set_lcd_backlight(uint8_t percent);
esp_err_t axp192_set_lcd_reset(bool high);
esp_err_t axp192_set_spk_enable(bool enable);
esp_err_t axp192_set_bus_power_5v(bool enable);
esp_err_t axp192_set_green_led(bool on);
esp_err_t axp192_get_battery(BatteryStatus* out);
bool axp192_is_pek_long_pressed(void);
void axp192_poll_pek_events(uint8_t* out_irq3, uint8_t* out_irq4);
void axp192_clear_pek_irq(void);
