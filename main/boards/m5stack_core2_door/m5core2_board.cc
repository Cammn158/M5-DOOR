#include "m5core2_board.h"

#include <algorithm>
#include <cstring>

#include "axp192_pmic.h"
#include "bm8563_rtc.h"
#include "board_config.h"
#include "core2_audio_codec.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"

namespace {

constexpr char kTag[] = "m5core2_board";
constexpr int kI2cTimeoutMs = 50;

// Shared I2C0 bus handle
i2c_master_bus_handle_t s_i2c_bus = nullptr;

// Touch (FT6336U)
i2c_master_dev_handle_t s_touch_dev = nullptr;
bool s_touch_initialized = false;
bool s_touch_was_pressed = false;
int64_t s_touch_press_start_ms = 0;

// Display (ILI9342C on SPI3)
spi_device_handle_t s_lcd_spi = nullptr;
bool s_lcd_initialized = false;

// LVGL 8.x registration
bool s_lvgl_registered = false;
lv_disp_draw_buf_t s_lvgl_draw_buf;
lv_disp_drv_t s_lvgl_disp_drv;
lv_indev_drv_t s_lvgl_indev_drv;
esp_timer_handle_t s_lvgl_tick_timer = nullptr;

// Relay state
int s_relay_gpio = RELAY_DEFAULT_GPIO;
uint8_t s_relay_active_level = RELAY_DEFAULT_ACTIVE_LVL;
bool s_relay_initialized = false;

// Grove Port C UART2
bool s_uart_initialized = false;
SemaphoreHandle_t s_uart_tx_mutex = nullptr;
SemaphoreHandle_t s_uart_rx_mutex = nullptr;
char s_uart_rx_acc[CAM_UART_RX_BUF_SIZE] = {};
size_t s_uart_rx_pos = 0;
bool s_uart_rx_overflow = false;

// ----------------------------------------------------------------------------
// ILI9342C SPI3 Helpers
// ----------------------------------------------------------------------------
void IRAM_ATTR lcd_spi_pre_transfer_cb(spi_transaction_t* t) {
    int dc = static_cast<int>(reinterpret_cast<intptr_t>(t->user));
    gpio_set_level(LCD_SPI_DC_GPIO, dc);
}

esp_err_t lcd_send_cmd(uint8_t cmd) {
    spi_transaction_t t = {};
    t.length = 8;
    t.tx_buffer = &cmd;
    t.user = reinterpret_cast<void*>(static_cast<intptr_t>(0));  // DC = 0 (command)
    return spi_device_polling_transmit(s_lcd_spi, &t);
}

esp_err_t lcd_send_data(const uint8_t* data, size_t len) {
    if (len == 0) return ESP_OK;
    spi_transaction_t t = {};
    t.length = len * 8;
    t.tx_buffer = data;
    t.user = reinterpret_cast<void*>(static_cast<intptr_t>(1));  // DC = 1 (data)
    return spi_device_polling_transmit(s_lcd_spi, &t);
}

esp_err_t lcd_send_cmd_data(uint8_t cmd, const uint8_t* data, size_t len) {
    esp_err_t err = lcd_send_cmd(cmd);
    if (err == ESP_OK && len > 0) {
        err = lcd_send_data(data, len);
    }
    return err;
}

esp_err_t lcd_set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1) {
    uint8_t caset[4] = {
        static_cast<uint8_t>(x0 >> 8),
        static_cast<uint8_t>(x0 & 0xFF),
        static_cast<uint8_t>(x1 >> 8),
        static_cast<uint8_t>(x1 & 0xFF),
    };
    uint8_t raset[4] = {
        static_cast<uint8_t>(y0 >> 8),
        static_cast<uint8_t>(y0 & 0xFF),
        static_cast<uint8_t>(y1 >> 8),
        static_cast<uint8_t>(y1 & 0xFF),
    };
    esp_err_t err = lcd_send_cmd_data(0x2A, caset, sizeof(caset));
    if (err == ESP_OK) err = lcd_send_cmd_data(0x2B, raset, sizeof(raset));
    if (err == ESP_OK) err = lcd_send_cmd(0x2C);
    return err;
}

esp_err_t lcd_clear_black(void) {
    constexpr size_t kLinePixels = LCD_WIDTH * 16;
    uint16_t* line_buf = static_cast<uint16_t*>(
        heap_caps_calloc(kLinePixels, sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
    if (line_buf == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = lcd_set_window(0, 0, LCD_WIDTH - 1, LCD_HEIGHT - 1);
    if (err == ESP_OK) {
        for (int y = 0; y < LCD_HEIGHT; y += 16) {
            int rows = std::min(16, LCD_HEIGHT - y);
            err = lcd_send_data(reinterpret_cast<const uint8_t*>(line_buf),
                                static_cast<size_t>(rows) * LCD_WIDTH * sizeof(uint16_t));
            if (err != ESP_OK) break;
        }
    }
    heap_caps_free(line_buf);
    return err;
}

esp_err_t ili9342c_init(void) {
    if (s_lcd_initialized) return ESP_OK;

    gpio_config_t dc_cfg = {};
    dc_cfg.pin_bit_mask = (1ULL << LCD_SPI_DC_GPIO);
    dc_cfg.mode = GPIO_MODE_OUTPUT;
    dc_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    dc_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    dc_cfg.intr_type = GPIO_INTR_DISABLE;
    esp_err_t err = gpio_config(&dc_cfg);
    if (err != ESP_OK) return err;

    spi_bus_config_t bus_cfg = {};
    bus_cfg.mosi_io_num = LCD_SPI_MOSI_GPIO;
    bus_cfg.miso_io_num = -1;
    bus_cfg.sclk_io_num = LCD_SPI_SCK_GPIO;
    bus_cfg.quadwp_io_num = -1;
    bus_cfg.quadhd_io_num = -1;
    bus_cfg.max_transfer_sz = LCD_WIDTH * 40 * sizeof(uint16_t) + 8;

    err = spi_bus_initialize(LCD_SPI_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(kTag, "SPI3 bus init failed: %s", esp_err_to_name(err));
        return err;
    }

    spi_device_interface_config_t dev_cfg = {};
    dev_cfg.clock_speed_hz = LCD_SPI_CLOCK_HZ;
    dev_cfg.mode = 0;
    dev_cfg.spics_io_num = LCD_SPI_CS_GPIO;
    dev_cfg.queue_size = 7;
    dev_cfg.pre_cb = lcd_spi_pre_transfer_cb;

    err = spi_bus_add_device(LCD_SPI_HOST, &dev_cfg, &s_lcd_spi);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "ILI9342C SPI device add failed: %s", esp_err_to_name(err));
        return err;
    }

    // M5Stack Core2 ILI9342C initialization sequence
    static const uint8_t cmd_c8[] = {0xFF, 0x93, 0x42};
    static const uint8_t cmd_c0[] = {0x12, 0x12};
    static const uint8_t cmd_c1[] = {0x03};
    static const uint8_t cmd_b0[] = {0xE0};
    static const uint8_t cmd_f6[] = {0x01, 0x00, 0x00};
    static const uint8_t cmd_3a[] = {0x55};  // RGB565 16-bit
    static const uint8_t cmd_36[] = {0x08};  // Landscape BGR (Core2 native)
    static const uint8_t cmd_e0[] = {
        0x00, 0x0C, 0x11, 0x04, 0x11, 0x08, 0x37, 0x89,
        0x4C, 0x06, 0x0C, 0x0A, 0x2E, 0x34, 0x0F};
    static const uint8_t cmd_e1[] = {
        0x00, 0x0B, 0x11, 0x05, 0x13, 0x09, 0x33, 0x67,
        0x48, 0x07, 0x0E, 0x0B, 0x2E, 0x33, 0x0F};

    lcd_send_cmd(0x01);  // SWRESET
    vTaskDelay(pdMS_TO_TICKS(120));

    lcd_send_cmd_data(0xC8, cmd_c8, sizeof(cmd_c8));
    lcd_send_cmd_data(0xC0, cmd_c0, sizeof(cmd_c0));
    lcd_send_cmd_data(0xC1, cmd_c1, sizeof(cmd_c1));
    lcd_send_cmd_data(0xB0, cmd_b0, sizeof(cmd_b0));
    lcd_send_cmd_data(0xF6, cmd_f6, sizeof(cmd_f6));
    lcd_send_cmd_data(0x3A, cmd_3a, sizeof(cmd_3a));
    lcd_send_cmd_data(0x36, cmd_36, sizeof(cmd_36));
    lcd_send_cmd(0x21);  // Display Inversion ON (required by Core2 IPS panel)
    lcd_send_cmd_data(0xE0, cmd_e0, sizeof(cmd_e0));
    lcd_send_cmd_data(0xE1, cmd_e1, sizeof(cmd_e1));

    lcd_send_cmd(0x11);  // SLPOUT
    vTaskDelay(pdMS_TO_TICKS(120));
    lcd_clear_black();
    lcd_send_cmd(0x29);  // DISPON
    vTaskDelay(pdMS_TO_TICKS(20));

    s_lcd_initialized = true;
    ESP_LOGI(kTag, "ILI9342C display initialized (320x240 RGB565)");
    return ESP_OK;
}

// ----------------------------------------------------------------------------
// FT6336U Touch Helpers
// ----------------------------------------------------------------------------
esp_err_t ft6336u_init(i2c_master_bus_handle_t i2c_bus) {
    if (s_touch_initialized) return ESP_OK;
    if (i2c_bus == nullptr) return ESP_ERR_INVALID_ARG;

    gpio_config_t int_cfg = {};
    int_cfg.pin_bit_mask = (1ULL << TOUCH_INT_GPIO);
    int_cfg.mode = GPIO_MODE_INPUT;
    int_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    int_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    int_cfg.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&int_cfg);

    i2c_device_config_t dev_cfg = {};
    dev_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dev_cfg.device_address = FT6336U_I2C_ADDR;
    dev_cfg.scl_speed_hz = CORE2_I2C_FREQ_HZ;
    esp_err_t err = i2c_master_bus_add_device(i2c_bus, &dev_cfg, &s_touch_dev);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to add FT6336U I2C device: %s", esp_err_to_name(err));
        return err;
    }

    // Set interrupt polling mode (0xA4 = 0x00) and touch threshold (0x80 = 22)
    uint8_t mode_cmd[2] = {0xA4, 0x00};
    uint8_t thresh_cmd[2] = {0x80, 22};
    i2c_master_transmit(s_touch_dev, mode_cmd, sizeof(mode_cmd), kI2cTimeoutMs);
    i2c_master_transmit(s_touch_dev, thresh_cmd, sizeof(thresh_cmd), kI2cTimeoutMs);

    s_touch_initialized = true;
    ESP_LOGI(kTag, "FT6336U capacitive touch initialized");
    return ESP_OK;
}

// ----------------------------------------------------------------------------
// LVGL 8.x Callbacks
// ----------------------------------------------------------------------------
void lvgl_tick_cb(void* /*arg*/) {
    lv_tick_inc(2);
}

void lvgl_flush_cb(lv_disp_drv_t* drv, const lv_area_t* area, lv_color_t* color_p) {
    if (!s_lcd_initialized || area == nullptr || color_p == nullptr) {
        lv_disp_flush_ready(drv);
        return;
    }
    uint16_t x0 = static_cast<uint16_t>(std::max<lv_coord_t>(0, area->x1));
    uint16_t y0 = static_cast<uint16_t>(std::max<lv_coord_t>(0, area->y1));
    uint16_t x1 = static_cast<uint16_t>(std::min<lv_coord_t>(LCD_WIDTH - 1, area->x2));
    uint16_t y1 = static_cast<uint16_t>(std::min<lv_coord_t>(LCD_HEIGHT - 1, area->y2));
    size_t pixel_count = static_cast<size_t>(x1 - x0 + 1) * static_cast<size_t>(y1 - y0 + 1);

#if !defined(LV_COLOR_16_SWAP) || (LV_COLOR_16_SWAP == 0)
    // ILI9342C SPI expects big-endian RGB565 bytes
    uint16_t* px = reinterpret_cast<uint16_t*>(color_p);
    for (size_t i = 0; i < pixel_count; ++i) {
        uint16_t v = px[i];
        px[i] = static_cast<uint16_t>((v >> 8) | (v << 8));
    }
#endif

    if (lcd_set_window(x0, y0, x1, y1) == ESP_OK) {
        lcd_send_data(reinterpret_cast<const uint8_t*>(color_p), pixel_count * sizeof(uint16_t));
    }
    lv_disp_flush_ready(drv);
}

void lvgl_touch_read_cb(lv_indev_drv_t* /*drv*/, lv_indev_data_t* data) {
    TouchPoint tp = {};
    if (board_touch_read(&tp) && tp.pressed) {
        data->state = LV_INDEV_STATE_PRESSED;
        data->point.x = static_cast<lv_coord_t>(std::min<uint16_t>(tp.x, LCD_WIDTH - 1));
        data->point.y = static_cast<lv_coord_t>(std::min<uint16_t>(tp.y, LCD_HEIGHT - 1));
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

bool is_recovery_touch_corner(const TouchPoint& tp) {
    if (!tp.pressed) return false;
    // Top-left corner (0..79, 0..79) OR bottom-left Core2 capacitive button (0..99, >=240)
    bool top_left = (tp.x < 80 && tp.y < 80);
    bool bottom_left_btn = (tp.x < 100 && tp.y >= LCD_HEIGHT);
    return top_left || bottom_left_btn;
}

}  // namespace

// ============================================================================
// Public Board HAL Implementation (main/include/contracts/board_hal.h)
// ============================================================================

esp_err_t board_hal_init(int initial_relay_gpio, uint8_t initial_relay_active_level) {
    ESP_LOGI(kTag, "Starting M5Stack Core2 HAL init (relay_gpio=%d, active=%u)",
             initial_relay_gpio, static_cast<unsigned>(initial_relay_active_level));

    // 0. Create shared I2C0 Master Bus
    if (s_i2c_bus == nullptr) {
        i2c_master_bus_config_t bus_cfg = {};
        bus_cfg.i2c_port = CORE2_I2C_PORT;
        bus_cfg.sda_io_num = CORE2_I2C_SDA_GPIO;
        bus_cfg.scl_io_num = CORE2_I2C_SCL_GPIO;
        bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
        bus_cfg.glitch_ignore_cnt = 7;
        bus_cfg.flags.enable_internal_pullup = true;
        esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_i2c_bus);
        if (err != ESP_OK) {
            ESP_LOGE(kTag, "I2C0 master bus init failed: %s", esp_err_to_name(err));
            return err;
        }
    }

    // 1. AXP192 PMIC (MUST be first to power LCD LDO2, backlight, EXTEN 5V, LCD reset)
    esp_err_t err = axp192_init(s_i2c_bus);
    if (err != ESP_OK) return err;

    // 2. BM8563 Hardware RTC
    err = bm8563_init(s_i2c_bus);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "BM8563 init warning: %s", esp_err_to_name(err));
    }

    // 3. Safe Relay Init BEFORE display/audio/network
    err = board_relay_safe_init(initial_relay_gpio, initial_relay_active_level);
    if (err != ESP_OK) return err;

    // 4. ILI9342C SPI3 Display & FT6336U Touch
    err = ili9342c_init();
    if (err != ESP_OK) return err;
    err = ft6336u_init(s_i2c_bus);
    if (err != ESP_OK) return err;

    // 5. Half-Duplex Audio Codec (starts Idle, GPIO 0 protected by mutex)
    err = core2_audio_init();
    if (err != ESP_OK) return err;

    // 6. ExtPort Port C UART2 (Core2 <-> AtomS3R-Cam)
    err = board_cam_uart_init();
    if (err != ESP_OK) return err;

    ESP_LOGI(kTag, "M5Stack Core2 HAL initialization complete");
    return ESP_OK;
}

bool board_is_recovery_hold_8s(void) {
    TouchPoint tp = {};
    board_touch_read(&tp);
    bool corner_held = is_recovery_touch_corner(tp);

    uint8_t irq3 = 0;
    uint8_t irq4 = 0;
    axp192_poll_pek_events(&irq3, &irq4);
    // PEK held at boot: long-press bit (0x01) or falling-edge (0x01) without rising-edge release (0x02)
    bool pek_held = ((irq3 & 0x01U) != 0) || (((irq4 & 0x01U) != 0) && ((irq4 & 0x02U) == 0));

    if (!corner_held && !pek_held) {
        return false;
    }

    ESP_LOGW(kTag, "Recovery hold detected at boot — keep holding for %d ms to reset Admin/Wi-Fi",
             CORE2_RECOVERY_HOLD_MS);
    core2_audio_play_tone(880, 60);

    const int64_t start_ms = esp_timer_get_time() / 1000LL;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(50));
        int64_t elapsed_ms = (esp_timer_get_time() / 1000LL) - start_ms;

        if (elapsed_ms >= CORE2_RECOVERY_HOLD_MS) {
            ESP_LOGW(kTag, "8000ms recovery hold confirmed!");
            core2_audio_play_tone(1320, 220);
            axp192_clear_pek_irq();
            return true;
        }

        if (corner_held) {
            board_touch_read(&tp);
            if (!is_recovery_touch_corner(tp)) {
                ESP_LOGI(kTag, "Recovery corner touch released early at %lld ms",
                         static_cast<long long>(elapsed_ms));
                return false;
            }
        }
        if (pek_held) {
            axp192_poll_pek_events(&irq3, &irq4);
            // Rising edge (0x02 in irq4) or short-press release (0x02 in irq3) means PEK was released
            if ((irq4 & 0x02U) != 0 || (irq3 & 0x02U) != 0) {
                ESP_LOGI(kTag, "Recovery PEK power button released early at %lld ms",
                         static_cast<long long>(elapsed_ms));
                return false;
            }
        }
    }
}

esp_err_t board_rtc_get(struct tm* out_tm) {
    return bm8563_get_time(out_tm);
}

esp_err_t board_rtc_set(const struct tm* in_tm) {
    return bm8563_set_time(in_tm);
}

esp_err_t board_pmic_get_battery(BatteryStatus* out) {
    return axp192_get_battery(out);
}

esp_err_t board_lcd_set_brightness(uint8_t percent) {
    return axp192_set_lcd_backlight(percent);
}

bool board_touch_read(TouchPoint* out) {
    if (out == nullptr) return false;
    std::memset(out, 0, sizeof(*out));

    if (!s_touch_initialized || s_touch_dev == nullptr) {
        return false;
    }

    uint8_t reg = 0x02;
    uint8_t data[5] = {};
    esp_err_t err = i2c_master_transmit_receive(s_touch_dev, &reg, 1, data, sizeof(data), kI2cTimeoutMs);
    if (err != ESP_OK) {
        return false;
    }

    uint8_t points = data[0] & 0x0FU;
    if (points == 0 || points > 2) {
        s_touch_was_pressed = false;
        s_touch_press_start_ms = 0;
        return false;
    }

    uint16_t x = static_cast<uint16_t>(((data[1] & 0x0FU) << 8) | data[2]);
    uint16_t y = static_cast<uint16_t>(((data[3] & 0x0FU) << 8) | data[4]);
    int64_t now_ms = esp_timer_get_time() / 1000LL;

    if (!s_touch_was_pressed) {
        s_touch_was_pressed = true;
        s_touch_press_start_ms = now_ms;
    }

    out->pressed = true;
    out->x = x;
    out->y = y;
    out->hold_ms = static_cast<uint32_t>(std::max<int64_t>(0, now_ms - s_touch_press_start_ms));
    return true;
}

esp_err_t board_lvgl_register(void) {
    if (s_lvgl_registered) {
        return ESP_OK;
    }
    if (!s_lcd_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    lv_init();

    constexpr size_t kBufPixels = LCD_WIDTH * 20;
    lv_color_t* buf1 = static_cast<lv_color_t*>(
        heap_caps_malloc(kBufPixels * sizeof(lv_color_t), MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
    lv_color_t* buf2 = static_cast<lv_color_t*>(
        heap_caps_malloc(kBufPixels * sizeof(lv_color_t), MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
    if (buf1 == nullptr || buf2 == nullptr) {
        if (buf1 != nullptr) heap_caps_free(buf1);
        if (buf2 != nullptr) heap_caps_free(buf2);
        return ESP_ERR_NO_MEM;
    }

    lv_disp_draw_buf_init(&s_lvgl_draw_buf, buf1, buf2, kBufPixels);

    lv_disp_drv_init(&s_lvgl_disp_drv);
    s_lvgl_disp_drv.hor_res = LCD_WIDTH;
    s_lvgl_disp_drv.ver_res = LCD_HEIGHT;
    s_lvgl_disp_drv.flush_cb = lvgl_flush_cb;
    s_lvgl_disp_drv.draw_buf = &s_lvgl_draw_buf;
    if (lv_disp_drv_register(&s_lvgl_disp_drv) == nullptr) {
        return ESP_FAIL;
    }

    lv_indev_drv_init(&s_lvgl_indev_drv);
    s_lvgl_indev_drv.type = LV_INDEV_TYPE_POINTER;
    s_lvgl_indev_drv.read_cb = lvgl_touch_read_cb;
    if (lv_indev_drv_register(&s_lvgl_indev_drv) == nullptr) {
        return ESP_FAIL;
    }

    esp_timer_create_args_t tick_args = {};
    tick_args.callback = lvgl_tick_cb;
    tick_args.name = "lvgl_tick";
    esp_err_t err = esp_timer_create(&tick_args, &s_lvgl_tick_timer);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_timer_start_periodic(s_lvgl_tick_timer, 2000);  // 2ms tick
    if (err != ESP_OK) {
        return err;
    }

    s_lvgl_registered = true;
    ESP_LOGI(kTag, "LVGL 8.x display (320x240) and FT6336U touch registered");
    return ESP_OK;
}

esp_err_t board_audio_set_mode(AudioMode mode) {
    return core2_audio_set_mode(mode);
}

esp_err_t board_audio_set_volume(uint8_t percent) {
    return core2_audio_set_volume(percent);
}

esp_err_t board_audio_read_pcm(int16_t* dst, size_t samples, size_t* out_read, uint32_t timeout_ms) {
    return core2_audio_read_pcm(dst, samples, out_read, timeout_ms);
}

esp_err_t board_audio_write_pcm(const int16_t* src, size_t samples, uint32_t timeout_ms) {
    return core2_audio_write_pcm(src, samples, timeout_ms);
}

esp_err_t board_audio_play_chime(ChimeType chime) {
    return core2_audio_play_chime(chime);
}

esp_err_t board_audio_play_tone(uint16_t freq_hz, uint32_t duration_ms) {
    return core2_audio_play_tone(freq_hz, duration_ms);
}

esp_err_t board_relay_safe_init(int gpio_num, uint8_t active_level) {
    if (!GPIO_IS_VALID_OUTPUT_GPIO(static_cast<gpio_num_t>(gpio_num))) {
        ESP_LOGE(kTag, "Invalid output GPIO for relay: %d", gpio_num);
        return ESP_ERR_INVALID_ARG;
    }

    const uint8_t norm_active = (active_level != 0) ? 1 : 0;
    const uint32_t safe_off_level = (norm_active != 0) ? 0U : 1U;
    const gpio_num_t pin = static_cast<gpio_num_t>(gpio_num);

    // Safe-OFF invariant: write !active_level BEFORE enabling OUTPUT driver
    gpio_set_level(pin, safe_off_level);

    gpio_config_t io_cfg = {};
    io_cfg.pin_bit_mask = (1ULL << gpio_num);
    io_cfg.mode = GPIO_MODE_OUTPUT;
    io_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    io_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_cfg.intr_type = GPIO_INTR_DISABLE;
    esp_err_t err = gpio_config(&io_cfg);
    if (err != ESP_OK) {
        return err;
    }

    gpio_set_level(pin, safe_off_level);

    s_relay_gpio = gpio_num;
    s_relay_active_level = norm_active;
    s_relay_initialized = true;

    ESP_LOGI(kTag, "Relay Safe-OFF initialized (GPIO=%d, active_level=%u, output=%u)",
             s_relay_gpio, static_cast<unsigned>(s_relay_active_level),
             static_cast<unsigned>(safe_off_level));
    return ESP_OK;
}

esp_err_t board_relay_set(bool energized) {
    if (!s_relay_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t level = energized ? s_relay_active_level : (s_relay_active_level ? 0U : 1U);
    return gpio_set_level(static_cast<gpio_num_t>(s_relay_gpio), level);
}

esp_err_t board_cam_uart_init(void) {
    if (s_uart_initialized) {
        return ESP_OK;
    }
    if (s_uart_tx_mutex == nullptr) {
        s_uart_tx_mutex = xSemaphoreCreateMutex();
        if (s_uart_tx_mutex == nullptr) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_uart_rx_mutex == nullptr) {
        s_uart_rx_mutex = xSemaphoreCreateMutex();
        if (s_uart_rx_mutex == nullptr) {
            return ESP_ERR_NO_MEM;
        }
    }

    uart_config_t uart_cfg = {};
    uart_cfg.baud_rate = CAM_UART_BAUD;
    uart_cfg.data_bits = UART_DATA_8_BITS;
    uart_cfg.parity = UART_PARITY_DISABLE;
    uart_cfg.stop_bits = UART_STOP_BITS_1;
    uart_cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    uart_cfg.source_clk = UART_SCLK_DEFAULT;

    esp_err_t err = uart_driver_install(CAM_UART_PORT, CAM_UART_RX_BUF_SIZE,
                                        CAM_UART_TX_BUF_SIZE, 0, nullptr, 0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(kTag, "UART2 driver install failed: %s", esp_err_to_name(err));
        return err;
    }

    err = uart_param_config(CAM_UART_PORT, &uart_cfg);
    if (err != ESP_OK) return err;

    err = uart_set_pin(CAM_UART_PORT, CAM_UART_TX_GPIO, CAM_UART_RX_GPIO,
                       UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) return err;

    uart_flush_input(CAM_UART_PORT);
    s_uart_rx_pos = 0;
    s_uart_rx_overflow = false;
    s_uart_initialized = true;
    ESP_LOGI(kTag, "Grove Port C UART2 initialized (TX=%d, RX=%d, %d 8N1)",
             static_cast<int>(CAM_UART_TX_GPIO), static_cast<int>(CAM_UART_RX_GPIO), CAM_UART_BAUD);
    return ESP_OK;
}

esp_err_t board_cam_uart_send_line(const char* json_line) {
    if (json_line == nullptr) return ESP_ERR_INVALID_ARG;
    if (!s_uart_initialized) return ESP_ERR_INVALID_STATE;

    size_t len = std::strlen(json_line);
    if (len == 0) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_uart_tx_mutex, portMAX_DELAY);
    int written = uart_write_bytes(CAM_UART_PORT, json_line, len);
    bool ok = (written == static_cast<int>(len));
    if (ok && json_line[len - 1] != '\n') {
        const char nl = '\n';
        ok = (uart_write_bytes(CAM_UART_PORT, &nl, 1) == 1);
    }
    xSemaphoreGive(s_uart_tx_mutex);

    return ok ? ESP_OK : ESP_FAIL;
}

esp_err_t board_cam_uart_set_baud(int baud_rate) {
    if (!s_uart_initialized || (baud_rate != 115200 && baud_rate != CAM_UART_BAUD_FAST)) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_uart_rx_mutex, portMAX_DELAY);
    xSemaphoreTake(s_uart_tx_mutex, portMAX_DELAY);
    uart_wait_tx_done(CAM_UART_PORT, pdMS_TO_TICKS(50));
    esp_err_t err = uart_set_baudrate(CAM_UART_PORT, static_cast<uint32_t>(baud_rate));
    uart_flush_input(CAM_UART_PORT);
    s_uart_rx_pos = 0;
    s_uart_rx_overflow = false;
    xSemaphoreGive(s_uart_tx_mutex);
    xSemaphoreGive(s_uart_rx_mutex);
    if (err == ESP_OK) {
        ESP_LOGI(kTag, "Grove Port C UART2 baud switched to %d", baud_rate);
    }
    return err;
}

int board_cam_uart_read_bytes(uint8_t* dst, size_t max_len, uint32_t timeout_ms) {
    if (dst == nullptr || max_len == 0 || !s_uart_initialized) {
        return -1;
    }
    xSemaphoreTake(s_uart_rx_mutex, portMAX_DELAY);
    int n = uart_read_bytes(CAM_UART_PORT, dst, max_len, pdMS_TO_TICKS(timeout_ms));
    xSemaphoreGive(s_uart_rx_mutex);
    return n;
}

int board_cam_uart_recv_line(char* buf, size_t max_len, uint32_t timeout_ms) {
    if (buf == nullptr || max_len < 2 || !s_uart_initialized) {
        return -1;
    }

    xSemaphoreTake(s_uart_rx_mutex, portMAX_DELAY);
    const TickType_t start_tick = xTaskGetTickCount();
    const TickType_t total_ticks = pdMS_TO_TICKS(timeout_ms);

    while (true) {
        TickType_t elapsed = xTaskGetTickCount() - start_tick;
        TickType_t remain = (elapsed < total_ticks) ? (total_ticks - elapsed) : 0;

        uint8_t ch = 0;
        int n = uart_read_bytes(CAM_UART_PORT, &ch, 1, remain);
        if (n <= 0) {
            // Preserve partial line in s_uart_rx_acc across timeout polls
            buf[0] = '\0';
            xSemaphoreGive(s_uart_rx_mutex);
            return -1;
        }

        if (ch == '\r') {
            continue;
        }
        if (ch == '\n') {
            size_t copy_len = std::min(s_uart_rx_pos, max_len - 1);
            if (copy_len > 0) {
                std::memcpy(buf, s_uart_rx_acc, copy_len);
            }
            buf[copy_len] = '\0';
            if (s_uart_rx_overflow || s_uart_rx_pos > max_len - 1) {
                ESP_LOGW(kTag, "UART2 RX line exceeded buffer; truncated to %zu bytes", copy_len);
            }
            s_uart_rx_pos = 0;
            s_uart_rx_overflow = false;
            xSemaphoreGive(s_uart_rx_mutex);
            return static_cast<int>(copy_len);
        }

        if (s_uart_rx_pos + 1 < sizeof(s_uart_rx_acc)) {
            s_uart_rx_acc[s_uart_rx_pos++] = static_cast<char>(ch);
        } else {
            s_uart_rx_overflow = true;
        }
    }
}
