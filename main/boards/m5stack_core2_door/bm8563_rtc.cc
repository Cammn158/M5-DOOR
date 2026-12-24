#include "bm8563_rtc.h"

#include <cstring>

#include "board_config.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

namespace {

constexpr char kTag[] = "bm8563";
constexpr int kI2cTimeoutMs = 100;

constexpr uint8_t kRegCtrl1 = 0x00;
constexpr uint8_t kRegCtrl2 = 0x01;
constexpr uint8_t kRegVlSeconds = 0x02;

i2c_master_dev_handle_t s_dev = nullptr;
SemaphoreHandle_t s_mutex = nullptr;
bool s_initialized = false;

inline uint8_t bcd_to_bin(uint8_t bcd) {
    return static_cast<uint8_t>(((bcd >> 4) * 10U) + (bcd & 0x0FU));
}

inline uint8_t bin_to_bcd(uint8_t bin) {
    return static_cast<uint8_t>(((bin / 10U) << 4) | (bin % 10U));
}

}  // namespace

esp_err_t bm8563_init(i2c_master_bus_handle_t i2c_bus) {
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
    dev_cfg.device_address = BM8563_I2C_ADDR;
    dev_cfg.scl_speed_hz = CORE2_I2C_FREQ_HZ;
    esp_err_t err = i2c_master_bus_add_device(i2c_bus, &dev_cfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to add BM8563 I2C device: %s", esp_err_to_name(err));
        return err;
    }

    // Ensure STOP bit is cleared (RTC running) and alarms/timers disabled in Ctrl1/Ctrl2
    uint8_t init_seq[3] = {kRegCtrl1, 0x00, 0x00};
    err = i2c_master_transmit(s_dev, init_seq, sizeof(init_seq), kI2cTimeoutMs);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "BM8563 init write failed: %s", esp_err_to_name(err));
        return err;
    }

    s_initialized = true;
    ESP_LOGI(kTag, "BM8563 RTC initialized");
    return ESP_OK;
}

esp_err_t bm8563_get_time(struct tm* out_tm) {
    if (out_tm == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t regs[7] = {};
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint8_t start_reg = kRegVlSeconds;
    esp_err_t err = i2c_master_transmit_receive(s_dev, &start_reg, 1, regs, sizeof(regs), kI2cTimeoutMs);
    xSemaphoreGive(s_mutex);

    if (err != ESP_OK) {
        return err;
    }

    if ((regs[0] & 0x80U) != 0) {
        ESP_LOGW(kTag, "BM8563 VL (Voltage Low) flag set — RTC time may be uninitialized");
    }

    std::memset(out_tm, 0, sizeof(*out_tm));
    int sec = bcd_to_bin(regs[0] & 0x7FU);
    int min = bcd_to_bin(regs[1] & 0x7FU);
    int hour = bcd_to_bin(regs[2] & 0x3FU);
    int mday = bcd_to_bin(regs[3] & 0x3FU);
    int wday = regs[4] & 0x07U;
    int mon = bcd_to_bin(regs[5] & 0x1FU);
    int year_2d = bcd_to_bin(regs[6]);

    // Sanity bounds
    if (sec > 59) sec = 0;
    if (min > 59) min = 0;
    if (hour > 23) hour = 0;
    if (mday < 1 || mday > 31) mday = 1;
    if (wday > 6) wday = 0;
    if (mon < 1 || mon > 12) mon = 1;

    out_tm->tm_sec = sec;
    out_tm->tm_min = min;
    out_tm->tm_hour = hour;
    out_tm->tm_mday = mday;
    out_tm->tm_wday = wday;
    out_tm->tm_mon = mon - 1;          // struct tm month is 0..11
    out_tm->tm_year = 100 + year_2d;   // years since 1900 (2000..2099)
    out_tm->tm_isdst = -1;

    return ESP_OK;
}

esp_err_t bm8563_set_time(const struct tm* in_tm) {
    if (in_tm == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (in_tm->tm_sec < 0 || in_tm->tm_sec > 59 ||
        in_tm->tm_min < 0 || in_tm->tm_min > 59 ||
        in_tm->tm_hour < 0 || in_tm->tm_hour > 23 ||
        in_tm->tm_mday < 1 || in_tm->tm_mday > 31 ||
        in_tm->tm_mon < 0 || in_tm->tm_mon > 11 ||
        in_tm->tm_year < 100 || in_tm->tm_year > 199) {
        return ESP_ERR_INVALID_ARG;
    }

    int wday = in_tm->tm_wday;
    if (wday < 0 || wday > 6) {
        // Compute weekday via mktime on a copy if caller left tm_wday unset
        struct tm tmp = *in_tm;
        tmp.tm_isdst = -1;
        if (mktime(&tmp) != static_cast<time_t>(-1)) {
            wday = tmp.tm_wday;
        } else {
            wday = 0;
        }
    }

    uint8_t buf[8] = {
        kRegVlSeconds,
        static_cast<uint8_t>(bin_to_bcd(static_cast<uint8_t>(in_tm->tm_sec)) & 0x7FU),  // clears VL bit
        bin_to_bcd(static_cast<uint8_t>(in_tm->tm_min)),
        bin_to_bcd(static_cast<uint8_t>(in_tm->tm_hour)),
        bin_to_bcd(static_cast<uint8_t>(in_tm->tm_mday)),
        static_cast<uint8_t>(wday & 0x07U),
        static_cast<uint8_t>(bin_to_bcd(static_cast<uint8_t>(in_tm->tm_mon + 1)) & 0x1FU),
        bin_to_bcd(static_cast<uint8_t>(in_tm->tm_year - 100)),
    };

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = i2c_master_transmit(s_dev, buf, sizeof(buf), kI2cTimeoutMs);
    xSemaphoreGive(s_mutex);

    if (err == ESP_OK) {
        ESP_LOGI(kTag, "BM8563 time set: %04d-%02d-%02d %02d:%02d:%02d",
                 1900 + in_tm->tm_year, in_tm->tm_mon + 1, in_tm->tm_mday,
                 in_tm->tm_hour, in_tm->tm_min, in_tm->tm_sec);
    }
    return err;
}
