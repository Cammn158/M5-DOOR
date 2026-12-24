#include "axp192_pmic.h"

#include <algorithm>
#include <cmath>

#include "board_config.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace {

constexpr char kTag[] = "core2_pmic";
constexpr int kI2cTimeoutMs = 100;

// Shared IC Type / Chip ID Register (0x03)
// AXP2101 returns 0x4A (masked with 0xCF == 0x4A); AXP192 returns 0x03.
constexpr uint8_t kRegChipId = 0x03;

// AXP192 Register Map (M5Stack Core2 v1.0)
constexpr uint8_t kRegPowerStatus = 0x00;
constexpr uint8_t kRegChargeStatus = 0x01;
constexpr uint8_t kRegPowerCtrl = 0x12;
constexpr uint8_t kRegDcdc1Volt = 0x26;
constexpr uint8_t kRegDcdc3Volt = 0x27;
constexpr uint8_t kRegLdo23Volt = 0x28;
constexpr uint8_t kRegVbusIpsout = 0x30;
constexpr uint8_t kRegVoffSet = 0x31;
constexpr uint8_t kRegChargeCtrl1 = 0x33;
constexpr uint8_t kRegPekSet = 0x36;
constexpr uint8_t kRegIrqEnable3 = 0x42;
constexpr uint8_t kRegIrqEnable4 = 0x43;
constexpr uint8_t kRegIrqStatus3 = 0x46;
constexpr uint8_t kRegIrqStatus4 = 0x47;
constexpr uint8_t kRegBatVoltH = 0x78;
constexpr uint8_t kRegBatVoltL = 0x79;
constexpr uint8_t kRegAdcEn1 = 0x82;
constexpr uint8_t kRegGpio0Ctrl = 0x90;
constexpr uint8_t kRegGpio0LdoV = 0x91;
constexpr uint8_t kRegGpio1Ctrl = 0x92;
constexpr uint8_t kRegGpio2Ctrl = 0x93;
constexpr uint8_t kRegGpio02Out = 0x94;
constexpr uint8_t kRegGpio34Ctrl = 0x95;
constexpr uint8_t kRegGpio34Out = 0x96;

// AXP192 Power Control (0x12) bits
constexpr uint8_t kBitDcdc1 = (1U << 0);
constexpr uint8_t kBitDcdc3 = (1U << 1);
constexpr uint8_t kBitLdo2 = (1U << 2);
constexpr uint8_t kBitLdo3 = (1U << 3);
constexpr uint8_t kBitExten = (1U << 6);

// AXP2101 Register Map (M5Stack Core2 v1.1)
constexpr uint8_t kAxp2101RegStatus1 = 0x00;
constexpr uint8_t kAxp2101RegStatus2 = 0x01;
constexpr uint8_t kAxp2101RegVbusCurrLim = 0x16;
constexpr uint8_t kAxp2101RegPekKey = 0x27;
constexpr uint8_t kAxp2101RegAdcEn = 0x30;
constexpr uint8_t kAxp2101RegBatVoltH = 0x34;
constexpr uint8_t kAxp2101RegIntEn2 = 0x41;
constexpr uint8_t kAxp2101RegIntSts2 = 0x49;
constexpr uint8_t kAxp2101RegChgVolt = 0x64;
constexpr uint8_t kAxp2101RegChgLed = 0x69;
constexpr uint8_t kAxp2101RegLdoOnOff0 = 0x90;
constexpr uint8_t kAxp2101RegAldo2Volt = 0x93;  // LCD & Touch Reset
constexpr uint8_t kAxp2101RegAldo3Volt = 0x94;  // Speaker Enable (SPK_EN)
constexpr uint8_t kAxp2101RegAldo4Volt = 0x95;  // LCD + Touch + TF 3.3V
constexpr uint8_t kAxp2101RegBldo1Volt = 0x96;  // LCD Backlight
constexpr uint8_t kAxp2101RegBldo2Volt = 0x97;  // 5V Boost / Bus Power Enable
constexpr uint8_t kAxp2101RegDldo1Volt = 0x99;  // Vibration Motor

// AXP2101 LDO_ONOFF_CTRL0 (0x90) bits
constexpr uint8_t kAxp2101BitAldo2 = (1U << 1);
constexpr uint8_t kAxp2101BitAldo3 = (1U << 2);
constexpr uint8_t kAxp2101BitAldo4 = (1U << 3);
constexpr uint8_t kAxp2101BitBldo1 = (1U << 4);
constexpr uint8_t kAxp2101BitBldo2 = (1U << 5);

i2c_master_dev_handle_t s_dev = nullptr;
SemaphoreHandle_t s_mutex = nullptr;
bool s_initialized = false;
bool s_is_axp2101 = false;

esp_err_t write_reg_locked(uint8_t reg, uint8_t val) {
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(s_dev, buf, sizeof(buf), kI2cTimeoutMs);
}

esp_err_t read_reg_locked(uint8_t reg, uint8_t* out) {
    return i2c_master_transmit_receive(s_dev, &reg, 1, out, 1, kI2cTimeoutMs);
}

esp_err_t read_regs_locked(uint8_t start_reg, uint8_t* out, size_t len) {
    return i2c_master_transmit_receive(s_dev, &start_reg, 1, out, len, kI2cTimeoutMs);
}

esp_err_t update_bits_locked(uint8_t reg, uint8_t mask, uint8_t val) {
    uint8_t cur = 0;
    esp_err_t err = read_reg_locked(reg, &cur);
    if (err != ESP_OK) {
        return err;
    }
    uint8_t next = static_cast<uint8_t>((cur & ~mask) | (val & mask));
    if (next == cur) {
        return ESP_OK;
    }
    return write_reg_locked(reg, next);
}

uint8_t voltage_to_percent(float v) {
    // LiPo 1S discharge curve approximation (3.20V = 0%, 4.18V = 100%)
    if (v <= 3.20f) return 0;
    if (v >= 4.18f) return 100;
    if (v < 3.55f) {
        return static_cast<uint8_t>((v - 3.20f) / (3.55f - 3.20f) * 15.0f);
    }
    if (v < 3.75f) {
        return static_cast<uint8_t>(15.0f + (v - 3.55f) / (3.75f - 3.55f) * 35.0f);
    }
    if (v < 3.98f) {
        return static_cast<uint8_t>(50.0f + (v - 3.75f) / (3.98f - 3.75f) * 35.0f);
    }
    return static_cast<uint8_t>(85.0f + (v - 3.98f) / (4.18f - 3.98f) * 15.0f);
}

}  // namespace

esp_err_t axp192_init(i2c_master_bus_handle_t i2c_bus) {
    if (i2c_bus == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_initialized) {
        return ESP_OK;
    }
    if (s_mutex == nullptr) {
        s_mutex = xSemaphoreCreateMutex();
        if (s_mutex == nullptr) {
            return ESP_ERR_NO_MEM;
        }
    }

    i2c_device_config_t dev_cfg = {};
    dev_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dev_cfg.device_address = AXP192_I2C_ADDR;
    dev_cfg.scl_speed_hz = CORE2_I2C_FREQ_HZ;
    esp_err_t err = i2c_master_bus_add_device(i2c_bus, &dev_cfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to add AXP192 I2C device: %s", esp_err_to_name(err));
        return err;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    uint8_t chip_id = 0;
    err = read_reg_locked(kRegChipId, &chip_id);
    if (err == ESP_OK && ((chip_id & 0xCFU) == 0x4AU)) {
        s_is_axp2101 = true;

        // M5Stack Core2 v1.1 (AXP2101)
        // 1. VBUS current limit 2000mA, charging target 4.2V
        err = write_reg_locked(kAxp2101RegVbusCurrLim, 0x05);
        if (err == ESP_OK) err = write_reg_locked(kAxp2101RegChgVolt, 0x03);
        // 2. Configure LDO voltages (500mV + step*100mV -> 0x1C = 3.3V, 0x17 = 2.8V)
        if (err == ESP_OK) err = write_reg_locked(kAxp2101RegAldo2Volt, 0x1C);  // LCD_RST 3.3V
        if (err == ESP_OK) err = write_reg_locked(kAxp2101RegAldo3Volt, 0x1C);  // SPK_EN 3.3V
        if (err == ESP_OK) err = write_reg_locked(kAxp2101RegAldo4Volt, 0x1C);  // LCD/Touch/TF 3.3V
        if (err == ESP_OK) err = write_reg_locked(kAxp2101RegBldo1Volt, 0x17);  // Backlight 2.8V (~80%)
        if (err == ESP_OK) err = write_reg_locked(kAxp2101RegBldo2Volt, 0x1C);  // 5V Bus Boost EN
        if (err == ESP_OK) err = write_reg_locked(kAxp2101RegDldo1Volt, 0x00);  // Motor OFF
        // 3. Enable ALDO4 + BLDO1 + BLDO2 with ALDO2 (LCD_RST) LOW for 15ms, then HIGH
        const uint8_t base_ldos = kAxp2101BitAldo4 | kAxp2101BitBldo1 | kAxp2101BitBldo2;
        if (err == ESP_OK) err = write_reg_locked(kAxp2101RegLdoOnOff0, base_ldos);
        vTaskDelay(pdMS_TO_TICKS(15));
        if (err == ESP_OK) err = write_reg_locked(kAxp2101RegLdoOnOff0, base_ldos | kAxp2101BitAldo2);
        vTaskDelay(pdMS_TO_TICKS(50));
        // 4. Enable battery/VBUS/VSYS ADCs, green LED ON (manual), PEK 10s off / 1.5s long press, PEK IRQs
        if (err == ESP_OK) err = write_reg_locked(kAxp2101RegAdcEn, 0x0F);
        if (err == ESP_OK) err = write_reg_locked(kAxp2101RegChgLed, 0x35);
        if (err == ESP_OK) err = write_reg_locked(kAxp2101RegPekKey, 0x29);
        if (err == ESP_OK) err = update_bits_locked(kAxp2101RegIntEn2, 0x0F, 0x0F);
    } else if (err == ESP_OK) {
        s_is_axp2101 = false;

        // M5Stack Core2 v1.0 (AXP192)
        // 1. VBUS-IPSOUT: VHOLD disabled / no current limit so 5V Grove & ExtPort work reliably
        err = write_reg_locked(kRegVbusIpsout, 0x83);
        // 2. Keep DCDC1 (ESP32 3.3V) firmly at 3.3V
        if (err == ESP_OK) err = write_reg_locked(kRegDcdc1Volt, 0x68);
        // 3. LDO2 = 3.3V (LCD + SD logic), LDO3 = 2.0V (motor kept off)
        if (err == ESP_OK) err = write_reg_locked(kRegLdo23Volt, 0xF2);
        // 4. DCDC3 = 2.8V initial backlight (~80%)
        if (err == ESP_OK) err = write_reg_locked(kRegDcdc3Volt, 0x54);
        // 5. Enable DCDC1 + DCDC3 (Backlight) + LDO2 (LCD 3.3V) + EXTEN (5V ExtPort/Grove); LDO3 OFF
        if (err == ESP_OK) {
            err = write_reg_locked(kRegPowerCtrl, kBitDcdc1 | kBitDcdc3 | kBitLdo2 | kBitExten);
        }
        // 6. GPIO0 = LDOio 3.3V (bus / touch / mic rail)
        if (err == ESP_OK) err = write_reg_locked(kRegGpio0LdoV, 0xF0);
        if (err == ESP_OK) err = write_reg_locked(kRegGpio0Ctrl, 0x02);
        // 7. GPIO1 = Green LED (open-drain), GPIO2 = SPK_EN (open-drain, initially OFF = 0)
        if (err == ESP_OK) err = write_reg_locked(kRegGpio1Ctrl, 0x00);
        if (err == ESP_OK) err = write_reg_locked(kRegGpio2Ctrl, 0x00);
        if (err == ESP_OK) err = update_bits_locked(kRegGpio02Out, 0x06, 0x00);  // LED ON, SPK OFF
        // 8. GPIO4 = LCD_RST open-drain output ([3:2]=01 -> 0x84); hold LOW 15ms then HIGH
        if (err == ESP_OK) err = update_bits_locked(kRegGpio34Ctrl, 0x8C, 0x84);
        if (err == ESP_OK) err = update_bits_locked(kRegGpio34Out, 0x02, 0x00);
        vTaskDelay(pdMS_TO_TICKS(15));
        if (err == ESP_OK) err = update_bits_locked(kRegGpio34Out, 0x02, 0x02);
        vTaskDelay(pdMS_TO_TICKS(50));
        // 9. Charging 4.2V @ 100mA, Voff 3.0V, PEK long-press 1.5s / power-off 10s (safe for 8s hold), enable ADCs & PEK IRQs
        if (err == ESP_OK) err = write_reg_locked(kRegChargeCtrl1, 0xC0);
        if (err == ESP_OK) err = write_reg_locked(kRegVoffSet, 0x04);
        if (err == ESP_OK) err = write_reg_locked(kRegPekSet, 0x4F);
        if (err == ESP_OK) err = write_reg_locked(kRegAdcEn1, 0xFF);
        if (err == ESP_OK) err = update_bits_locked(kRegIrqEnable3, 0x03, 0x03);
        if (err == ESP_OK) err = update_bits_locked(kRegIrqEnable4, 0x03, 0x03);
    }

    xSemaphoreGive(s_mutex);

    if (err == ESP_OK) {
        s_initialized = true;
        ESP_LOGI(kTag, "PMIC initialized: %s (chip_id=0x%02X, LCD=3.3V, 5V_BUS=ON, SPK=OFF)",
                 s_is_axp2101 ? "AXP2101 (Core2 v1.1)" : "AXP192 (Core2 v1.0)", chip_id);
    } else {
        ESP_LOGE(kTag, "PMIC init failed (chip_id=0x%02X): %s", chip_id, esp_err_to_name(err));
    }
    return err;
}

esp_err_t axp192_set_lcd_backlight(uint8_t percent) {
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    if (percent > 100) percent = 100;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (s_is_axp2101) {
        if (percent == 0) {
            err = update_bits_locked(kAxp2101RegLdoOnOff0, kAxp2101BitBldo1, 0);
        } else {
            // Map 1..100% -> 2.5V (20) .. 3.3V (28) on BLDO1
            uint8_t step = static_cast<uint8_t>(20 + (static_cast<uint32_t>(percent) * (28 - 20)) / 100);
            err = write_reg_locked(kAxp2101RegBldo1Volt, step);
            if (err == ESP_OK) {
                err = update_bits_locked(kAxp2101RegLdoOnOff0, kAxp2101BitBldo1, kAxp2101BitBldo1);
            }
        }
    } else {
        if (percent == 0) {
            err = update_bits_locked(kRegPowerCtrl, kBitDcdc3, 0);
        } else {
            // Map 1..100% -> 2.50V (0x48=72) .. 3.30V (0x68=104)
            uint8_t step = static_cast<uint8_t>(72 + (static_cast<uint32_t>(percent) * (104 - 72)) / 100);
            err = write_reg_locked(kRegDcdc3Volt, step);
            if (err == ESP_OK) {
                err = update_bits_locked(kRegPowerCtrl, kBitDcdc3, kBitDcdc3);
            }
        }
    }
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t axp192_set_lcd_reset(bool high) {
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = s_is_axp2101
                        ? update_bits_locked(kAxp2101RegLdoOnOff0, kAxp2101BitAldo2, high ? kAxp2101BitAldo2 : 0)
                        : update_bits_locked(kRegGpio34Out, 0x02, high ? 0x02 : 0x00);
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t axp192_set_spk_enable(bool enable) {
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = s_is_axp2101
                        ? update_bits_locked(kAxp2101RegLdoOnOff0, kAxp2101BitAldo3, enable ? kAxp2101BitAldo3 : 0)
                        : update_bits_locked(kRegGpio02Out, 0x04, enable ? 0x04 : 0x00);
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t axp192_set_bus_power_5v(bool enable) {
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = s_is_axp2101
                        ? update_bits_locked(kAxp2101RegLdoOnOff0, kAxp2101BitBldo2, enable ? kAxp2101BitBldo2 : 0)
                        : update_bits_locked(kRegPowerCtrl, kBitExten, enable ? kBitExten : 0);
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t axp192_set_green_led(bool on) {
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = s_is_axp2101
                        ? write_reg_locked(kAxp2101RegChgLed, on ? 0x35 : 0x05)
                        : update_bits_locked(kRegGpio02Out, 0x02, on ? 0x00 : 0x02);
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t axp192_get_battery(BatteryStatus* out) {
    if (out == nullptr) return ESP_ERR_INVALID_ARG;
    if (!s_initialized) return ESP_ERR_INVALID_STATE;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_is_axp2101) {
        uint8_t st1 = 0;
        uint8_t st2 = 0;
        uint8_t bat_adc[2] = {0, 0};
        esp_err_t err = read_reg_locked(kAxp2101RegStatus1, &st1);
        if (err == ESP_OK) err = read_reg_locked(kAxp2101RegStatus2, &st2);
        if (err == ESP_OK) err = read_regs_locked(kAxp2101RegBatVoltH, bat_adc, sizeof(bat_adc));
        xSemaphoreGive(s_mutex);
        if (err != ESP_OK) {
            return err;
        }
        uint16_t mv = static_cast<uint16_t>((static_cast<uint16_t>(bat_adc[0] & 0x3FU) << 8) | bat_adc[1]);
        float voltage_v = static_cast<float>(mv) / 1000.0f;
        out->voltage_v = voltage_v;
        out->percent = voltage_to_percent(voltage_v);
        out->usb_powered = (st1 & (1U << 5)) != 0;
        out->charging = ((st2 & 0x60U) == 0x20U);
        return ESP_OK;
    }

    uint8_t pwr_status = 0;
    uint8_t chg_status = 0;
    uint8_t bat_adc[2] = {0, 0};

    esp_err_t err = read_reg_locked(kRegPowerStatus, &pwr_status);
    if (err == ESP_OK) err = read_reg_locked(kRegChargeStatus, &chg_status);
    if (err == ESP_OK) err = read_regs_locked(kRegBatVoltH, bat_adc, sizeof(bat_adc));
    xSemaphoreGive(s_mutex);

    if (err != ESP_OK) {
        return err;
    }

    uint16_t raw = static_cast<uint16_t>((static_cast<uint16_t>(bat_adc[0]) << 4) | (bat_adc[1] & 0x0F));
    float voltage_v = static_cast<float>(raw) * 1.1f / 1000.0f;
    out->voltage_v = voltage_v;
    out->percent = voltage_to_percent(voltage_v);
    out->usb_powered = ((pwr_status & (1U << 5)) != 0) || ((pwr_status & (1U << 7)) != 0);
    out->charging = (chg_status & (1U << 6)) != 0;
    return ESP_OK;
}

bool axp192_is_pek_long_pressed(void) {
    if (!s_initialized) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_is_axp2101) {
        uint8_t sts2 = 0;
        esp_err_t err = read_reg_locked(kAxp2101RegIntSts2, &sts2);
        xSemaphoreGive(s_mutex);
        return (err == ESP_OK) && ((sts2 & (1U << 2)) != 0);
    }
    uint8_t irq3 = 0;
    esp_err_t err = read_reg_locked(kRegIrqStatus3, &irq3);
    xSemaphoreGive(s_mutex);
    if (err != ESP_OK) return false;
    return (irq3 & 0x01) != 0;
}

void axp192_poll_pek_events(uint8_t* out_irq3, uint8_t* out_irq4) {
    uint8_t irq3 = 0;
    uint8_t irq4 = 0;
    if (s_initialized) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        if (s_is_axp2101) {
            uint8_t sts2 = 0;
            if (read_reg_locked(kAxp2101RegIntSts2, &sts2) == ESP_OK && (sts2 & 0x0FU) != 0) {
                write_reg_locked(kAxp2101RegIntSts2, sts2 & 0x0FU);
                if (sts2 & (1U << 2)) irq3 |= 0x01U;  // long press
                if (sts2 & (1U << 3)) irq3 |= 0x02U;  // short press
                if (sts2 & (1U << 0)) irq4 |= 0x01U;  // negative edge (press)
                if (sts2 & (1U << 1)) irq4 |= 0x02U;  // positive edge (release)
            }
        } else {
            if (read_reg_locked(kRegIrqStatus3, &irq3) == ESP_OK && (irq3 & 0x03U) != 0) {
                write_reg_locked(kRegIrqStatus3, irq3 & 0x03U);
            }
            if (read_reg_locked(kRegIrqStatus4, &irq4) == ESP_OK && (irq4 & 0x03U) != 0) {
                write_reg_locked(kRegIrqStatus4, irq4 & 0x03U);
            }
        }
        xSemaphoreGive(s_mutex);
    }
    if (out_irq3 != nullptr) *out_irq3 = irq3;
    if (out_irq4 != nullptr) *out_irq4 = irq4;
}

void axp192_clear_pek_irq(void) {
    if (!s_initialized) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_is_axp2101) {
        write_reg_locked(kAxp2101RegIntSts2, 0x0F);
    } else {
        write_reg_locked(kRegIrqStatus3, 0x03);
        write_reg_locked(kRegIrqStatus4, 0x03);
    }
    xSemaphoreGive(s_mutex);
}
