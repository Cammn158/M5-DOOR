#include "pcf85063_rtc.h"

#include <cstring>

#include "board_config.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

namespace {

constexpr const char* TAG = "pcf85063";
i2c_master_dev_handle_t s_dev = nullptr;
SemaphoreHandle_t s_mtx = nullptr;

uint8_t bcd_to_dec(uint8_t v) { return static_cast<uint8_t>(((v >> 4) * 10) + (v & 0x0F)); }
uint8_t dec_to_bcd(uint8_t v) { return static_cast<uint8_t>(((v / 10) << 4) | (v % 10)); }

}  // namespace

esp_err_t pcf85063_init(i2c_master_bus_handle_t i2c_bus) {
    if (!i2c_bus) return ESP_ERR_INVALID_ARG;
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
    if (s_dev) return ESP_OK;

    i2c_device_config_t cfg = {};
    cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    cfg.device_address = WS4B_PCF85063_ADDR;
    cfg.scl_speed_hz = WS4B_I2C_FREQ_HZ;
    esp_err_t err = i2c_master_bus_add_device(i2c_bus, &cfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PCF85063 add device failed: %s", esp_err_to_name(err));
        return err;
    }

    // Ensure oscillator is running (Control_1 reg 0x00, clear STOP bit 5)
    uint8_t reg = 0x00;
    uint8_t ctrl1 = 0;
    if (i2c_master_transmit_receive(s_dev, &reg, 1, &ctrl1, 1, 100) == ESP_OK) {
        if (ctrl1 & 0x20) {
            uint8_t buf[2] = {0x00, static_cast<uint8_t>(ctrl1 & ~0x20)};
            i2c_master_transmit(s_dev, buf, sizeof(buf), 100);
        }
        ESP_LOGI(TAG, "PCF85063 RTC initialized");
    } else {
        ESP_LOGW(TAG, "PCF85063 not responding on I2C (will fall back to SNTP system time)");
    }
    return ESP_OK;
}

esp_err_t pcf85063_get_time(struct tm* out_tm) {
    if (!out_tm) return ESP_ERR_INVALID_ARG;
    if (!s_dev || !s_mtx) {
        time_t now = time(nullptr);
        localtime_r(&now, out_tm);
        return ESP_OK;
    }

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    uint8_t reg = 0x04;
    uint8_t data[7] = {};
    esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, data, sizeof(data), 100);
    xSemaphoreGive(s_mtx);

    if (err != ESP_OK || (data[0] & 0x80)) {
        // Fallback to system time if I2C glitch or oscillator stop flag set
        time_t now = time(nullptr);
        localtime_r(&now, out_tm);
        return (out_tm->tm_year + 1900 >= 2020) ? ESP_OK : ESP_FAIL;
    }

    std::memset(out_tm, 0, sizeof(*out_tm));
    out_tm->tm_sec = bcd_to_dec(data[0] & 0x7F);
    out_tm->tm_min = bcd_to_dec(data[1] & 0x7F);
    out_tm->tm_hour = bcd_to_dec(data[2] & 0x3F);
    out_tm->tm_mday = bcd_to_dec(data[3] & 0x3F);
    out_tm->tm_wday = bcd_to_dec(data[4] & 0x07);
    int mon = bcd_to_dec(data[5] & 0x1F);
    out_tm->tm_mon = (mon > 0) ? (mon - 1) : 0;
    out_tm->tm_year = 100 + bcd_to_dec(data[6]);  // 2000 + YY -> years since 1900

    if (out_tm->tm_year + 1900 < 2020) {
        time_t now = time(nullptr);
        struct tm sys_tm = {};
        localtime_r(&now, &sys_tm);
        if (sys_tm.tm_year + 1900 >= 2020) {
            *out_tm = sys_tm;
        }
    }
    return ESP_OK;
}

esp_err_t pcf85063_set_time(const struct tm* in_tm) {
    if (!in_tm || !s_dev || !s_mtx) return ESP_ERR_INVALID_ARG;
    int yr = (in_tm->tm_year + 1900) - 2000;
    if (yr < 0) yr = 0;
    if (yr > 99) yr = 99;

    uint8_t buf[8] = {
        0x04,
        dec_to_bcd(static_cast<uint8_t>(in_tm->tm_sec % 60)),
        dec_to_bcd(static_cast<uint8_t>(in_tm->tm_min % 60)),
        dec_to_bcd(static_cast<uint8_t>(in_tm->tm_hour % 24)),
        dec_to_bcd(static_cast<uint8_t>(in_tm->tm_mday)),
        dec_to_bcd(static_cast<uint8_t>(in_tm->tm_wday % 7)),
        dec_to_bcd(static_cast<uint8_t>(in_tm->tm_mon + 1)),
        dec_to_bcd(static_cast<uint8_t>(yr)),
    };

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    esp_err_t err = i2c_master_transmit(s_dev, buf, sizeof(buf), 100);
    xSemaphoreGive(s_mtx);
    return err;
}
