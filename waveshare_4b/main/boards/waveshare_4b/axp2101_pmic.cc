#include "axp2101_pmic.h"

#include "board_config.h"
#include "esp_log.h"

namespace {

constexpr const char* TAG = "axp2101";
i2c_master_dev_handle_t s_dev = nullptr;

esp_err_t write_reg(uint8_t reg, uint8_t val) {
    if (!s_dev) return ESP_ERR_INVALID_STATE;
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(s_dev, buf, sizeof(buf), 100);
}

esp_err_t read_reg(uint8_t reg, uint8_t* out) {
    if (!s_dev || !out) return ESP_ERR_INVALID_STATE;
    return i2c_master_transmit_receive(s_dev, &reg, 1, out, 1, 100);
}

}  // namespace

esp_err_t axp2101_init(i2c_master_bus_handle_t i2c_bus) {
    if (!i2c_bus) return ESP_ERR_INVALID_ARG;
    if (s_dev) return ESP_OK;

    i2c_device_config_t cfg = {};
    cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    cfg.device_address = WS4B_AXP2101_ADDR;
    cfg.scl_speed_hz = WS4B_I2C_FREQ_HZ;
    esp_err_t err = i2c_master_bus_add_device(i2c_bus, &cfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_master_bus_add_device failed: %s", esp_err_to_name(err));
        return err;
    }

    // Verified Waveshare ESP32-S3-Touch-LCD-4B power rail initialization:
    write_reg(0x22, 0b110);                 // PWRON > OFFLEVEL as POWEROFF source
    write_reg(0x27, 0x10);                  // Hold 4s to power off
    write_reg(0x80, 0x01);                  // Enable DC1 only
    write_reg(0x90, 0x00);                  // Reset LDOs
    write_reg(0x91, 0x00);
    write_reg(0x82, (3300 - 1500) / 100);   // DC1 = 3.3V
    write_reg(0x92, (3300 - 500) / 100);    // ALDO1 = 3.3V (Audio Codec / Mic)
    write_reg(0x90, 0x01);                  // Enable ALDO1
    write_reg(0x64, 0x02);                  // CV charger voltage 4.1V
    write_reg(0x61, 0x02);                  // Precharge current 50mA
    write_reg(0x62, 0x08);                  // Charger current 200mA
    write_reg(0x63, 0x01);                  // Term current 25mA

    // Enable battery voltage ADC
    uint8_t adc = 0;
    if (read_reg(0x30, &adc) == ESP_OK) {
        write_reg(0x30, static_cast<uint8_t>(adc | 0x01));
    }

    ESP_LOGI(TAG, "AXP2101 initialized (DC1=3.3V, ALDO1=3.3V)");
    return ESP_OK;
}

esp_err_t axp2101_get_battery(BatteryStatus* out) {
    if (!out) return ESP_ERR_INVALID_ARG;
    out->voltage_v = 5.0f;
    out->percent = 100;
    out->usb_powered = true;
    out->charging = false;

    if (!s_dev) return ESP_ERR_INVALID_STATE;

    uint8_t pmu_st0 = 0;
    uint8_t pmu_st1 = 0;
    uint8_t soc = 100;
    uint8_t vbat_h = 0, vbat_l = 0;

    if (read_reg(0x00, &pmu_st0) != ESP_OK || read_reg(0x01, &pmu_st1) != ESP_OK) {
        return ESP_FAIL;
    }
    bool vbus_good = (pmu_st0 & (1U << 5)) != 0;
    bool batt_present = (pmu_st0 & (1U << 3)) != 0;
    uint8_t dir = (pmu_st1 & 0x60U) >> 5;  // 1=charging, 2=discharging

    out->usb_powered = vbus_good;
    out->charging = (dir == 1);

    if (batt_present && read_reg(0xA4, &soc) == ESP_OK && soc <= 100) {
        out->percent = soc;
    } else if (vbus_good) {
        out->percent = 100;
    }

    if (batt_present && read_reg(0x34, &vbat_h) == ESP_OK && read_reg(0x35, &vbat_l) == ESP_OK) {
        uint16_t mv = static_cast<uint16_t>(((vbat_h & 0x3FU) << 8) | vbat_l);
        if (mv > 2000 && mv < 5000) {
            out->voltage_v = static_cast<float>(mv) / 1000.0f;
        }
    }
    return ESP_OK;
}

void axp2101_power_off(void) {
    uint8_t val = 0;
    if (read_reg(0x10, &val) == ESP_OK) {
        write_reg(0x10, static_cast<uint8_t>(val | 0x01));
    }
}
