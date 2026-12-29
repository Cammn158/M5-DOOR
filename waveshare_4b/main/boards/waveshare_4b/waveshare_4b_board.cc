#include "board_hal.h"

#include <algorithm>
#include <atomic>
#include <cstring>

#include "axp2101_pmic.h"
#include "board_config.h"
#include "box_audio_codec.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_io_expander_tca9554.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_io_additions.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lcd_st7701.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "pcf85063_rtc.h"

namespace {

constexpr const char* TAG = "ws4b_board";
constexpr ledc_mode_t kBlMode = LEDC_LOW_SPEED_MODE;
constexpr ledc_timer_t kBlTimer = LEDC_TIMER_0;
constexpr ledc_channel_t kBlChannel = LEDC_CHANNEL_0;
constexpr uint32_t kBlDutyMax = 1023;  // 10-bit PWM

i2c_master_bus_handle_t s_i2c_bus = nullptr;
esp_io_expander_handle_t s_io_exp = nullptr;
esp_lcd_panel_handle_t s_lcd_panel = nullptr;
esp_lcd_touch_handle_t s_touch = nullptr;
esp_timer_handle_t s_lvgl_tick_timer = nullptr;

bool s_hal_initialized = false;
bool s_lvgl_registered = false;
int s_relay_gpio = -1;
uint8_t s_relay_active_level = 1;
bool s_relay_initialized = false;

static lv_disp_draw_buf_t s_lvgl_draw_buf;
static lv_disp_drv_t s_lvgl_disp_drv;
static lv_indev_drv_t s_lvgl_indev_drv;
static lv_color_t* s_lvgl_buf1 = nullptr;

// Verified ST7701S init sequence for Waveshare ESP32-S3-Touch-LCD-4B (480x480 IPS RGB)
static const st7701_lcd_init_cmd_t kSt7701InitCmds[] = {
    {0x11, (uint8_t[]){0x00}, 0, 120},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x10}, 5, 0},
    {0xC0, (uint8_t[]){0x3B, 0x00}, 2, 0},
    {0xC1, (uint8_t[]){0x0D, 0x02}, 2, 0},
    {0xC2, (uint8_t[]){0x21, 0x08}, 2, 0},
    {0xCD, (uint8_t[]){0x08}, 1, 0},
    {0xB0, (uint8_t[]){0x00, 0x11, 0x18, 0x0E, 0x11, 0x06, 0x07, 0x08, 0x07, 0x22, 0x04, 0x12, 0x0F, 0xAA, 0x31, 0x18}, 16, 0},
    {0xB1, (uint8_t[]){0x00, 0x11, 0x19, 0x0E, 0x12, 0x07, 0x08, 0x08, 0x08, 0x22, 0x04, 0x11, 0x11, 0xA9, 0x32, 0x18}, 16, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x11}, 5, 0},
    {0xB0, (uint8_t[]){0x60}, 1, 0},
    {0xB1, (uint8_t[]){0x30}, 1, 0},
    {0xB2, (uint8_t[]){0x87}, 1, 0},
    {0xB3, (uint8_t[]){0x80}, 1, 0},
    {0xB5, (uint8_t[]){0x49}, 1, 0},
    {0xB7, (uint8_t[]){0x85}, 1, 0},
    {0xB8, (uint8_t[]){0x21}, 1, 0},
    {0xC1, (uint8_t[]){0x78}, 1, 0},
    {0xC2, (uint8_t[]){0x78}, 1, 20},
    {0xE0, (uint8_t[]){0x00, 0x1B, 0x02}, 3, 0},
    {0xE1, (uint8_t[]){0x08, 0xA0, 0x00, 0x00, 0x07, 0xA0, 0x00, 0x00, 0x00, 0x44, 0x44}, 11, 0},
    {0xE2, (uint8_t[]){0x11, 0x11, 0x44, 0x44, 0xED, 0xA0, 0x00, 0x00, 0xEC, 0xA0, 0x00, 0x00}, 12, 0},
    {0xE3, (uint8_t[]){0x00, 0x00, 0x11, 0x11}, 4, 0},
    {0xE4, (uint8_t[]){0x44, 0x44}, 2, 0},
    {0xE5, (uint8_t[]){0x0A, 0xE9, 0xD8, 0xA0, 0x0C, 0xEB, 0xD8, 0xA0, 0x0E, 0xED, 0xD8, 0xA0, 0x10, 0xEF, 0xD8, 0xA0}, 16, 0},
    {0xE6, (uint8_t[]){0x00, 0x00, 0x11, 0x11}, 4, 0},
    {0xE7, (uint8_t[]){0x44, 0x44}, 2, 0},
    {0xE8, (uint8_t[]){0x09, 0xE8, 0xD8, 0xA0, 0x0B, 0xEA, 0xD8, 0xA0, 0x0D, 0xEC, 0xD8, 0xA0, 0x0F, 0xEE, 0xD8, 0xA0}, 16, 0},
    {0xEB, (uint8_t[]){0x02, 0x00, 0xE4, 0xE4, 0x88, 0x00, 0x40}, 7, 0},
    {0xEC, (uint8_t[]){0x3C, 0x00}, 2, 0},
    {0xED, (uint8_t[]){0xAB, 0x89, 0x76, 0x54, 0x02, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x20, 0x45, 0x67, 0x98, 0xBA}, 16, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x00}, 5, 0},
    {0x36, (uint8_t[]){0x00}, 1, 0},
    {0x3A, (uint8_t[]){0x66}, 1, 0},
    {0x21, (uint8_t[]){0x00}, 0, 120},
    {0x29, (uint8_t[]){0x00}, 0, 0},
};

esp_err_t init_backlight_pwm(void) {
    ledc_timer_config_t tcfg = {};
    tcfg.speed_mode = kBlMode;
    tcfg.duty_resolution = LEDC_TIMER_10_BIT;
    tcfg.timer_num = kBlTimer;
    tcfg.freq_hz = 20000;
    tcfg.clk_cfg = LEDC_AUTO_CLK;
    ESP_ERROR_CHECK(ledc_timer_config(&tcfg));

    ledc_channel_config_t ccfg = {};
    ccfg.gpio_num = DISPLAY_BACKLIGHT_PIN;
    ccfg.speed_mode = kBlMode;
    ccfg.channel = kBlChannel;
    ccfg.timer_sel = kBlTimer;
    ccfg.duty = DISPLAY_BACKLIGHT_INVERT ? kBlDutyMax : 0;  // Start dark until LCD init finishes
    ccfg.hpoint = 0;
    ESP_ERROR_CHECK(ledc_channel_config(&ccfg));
    return ESP_OK;
}

esp_err_t init_tca9554(void) {
    esp_err_t err = esp_io_expander_new_i2c_tca9554(s_i2c_bus, WS4B_TCA9554_ADDR, &s_io_exp);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "TCA9554 init failed: %s", esp_err_to_name(err));
        return err;
    }
    // Exact Waveshare 4B reset sequence for LCD + GT911 touch (selects 0x5D address)
    esp_io_expander_set_dir(s_io_exp,
                            IO_EXPANDER_PIN_NUM_3 | IO_EXPANDER_PIN_NUM_5 | IO_EXPANDER_PIN_NUM_6,
                            IO_EXPANDER_OUTPUT);
    esp_io_expander_set_level(s_io_exp, IO_EXPANDER_PIN_NUM_3, 1);
    esp_io_expander_set_level(s_io_exp, IO_EXPANDER_PIN_NUM_6, 0);
    vTaskDelay(pdMS_TO_TICKS(150));
    esp_io_expander_set_level(s_io_exp, IO_EXPANDER_PIN_NUM_5, 0);
    vTaskDelay(pdMS_TO_TICKS(150));
    esp_io_expander_set_level(s_io_exp, IO_EXPANDER_PIN_NUM_5, 1);
    vTaskDelay(pdMS_TO_TICKS(150));
    esp_io_expander_set_dir(s_io_exp, IO_EXPANDER_PIN_NUM_4 | IO_EXPANDER_PIN_NUM_6, IO_EXPANDER_INPUT);
    ESP_LOGI(TAG, "TCA9554 initialized & GT911 reset complete");
    return ESP_OK;
}

// One refill of a bounce buffer must finish within the time its lines take on screen, or the picture
// breaks. A refill takes about 490 us, and up to 800 us more while the UI reads pictures from the same
// PSRAM: 16 lines (829 us) were too few. 480 / lines must stay an even number.
constexpr int kBounceLines = 30;
constexpr int64_t kLineNs = (480 + 8 + 10 + 20) * 100;  // 10 MHz pixel clock
constexpr int64_t kFrameNs = kLineNs * (480 + 8 + 20 + 10);
constexpr uint32_t kRefillSlackUs = kBounceLines * kLineNs / 1000 - 500;
DRAM_ATTR int64_t s_vsync_due_ns = 0;
DRAM_ATTR int64_t s_fill_phase_ns = 0;  // earliest moment of the last refill, relative to the vsync
DRAM_ATTR std::atomic<uint32_t> s_fill_worst_us{0};
DRAM_ATTR std::atomic<uint32_t> s_fill_late{0};

IRAM_ATTR bool on_lcd_vsync(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t*, void*) {
    const int64_t now = esp_timer_get_time() * 1000;
    s_vsync_due_ns += kFrameNs;
    const int64_t late = now - s_vsync_due_ns;
    if (late < 0 || late > 20 * kFrameNs) {
        s_vsync_due_ns = now;
    } else if (late > kFrameNs) {
        s_vsync_due_ns += (late / kFrameNs) * kFrameNs;  // whole frames without an interrupt
    }
    return false;
}

IRAM_ATTR bool on_lcd_frame_filled(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t*, void*) {
    if (s_vsync_due_ns == 0) return false;
    const int64_t phase = esp_timer_get_time() * 1000 - s_vsync_due_ns;
    if (s_fill_phase_ns == 0 || phase < s_fill_phase_ns) {
        s_fill_phase_ns = phase;
        return false;
    }
    const uint32_t late_us = static_cast<uint32_t>((phase - s_fill_phase_ns) / 1000);
    if (late_us > s_fill_worst_us.load(std::memory_order_relaxed)) s_fill_worst_us.store(late_us, std::memory_order_relaxed);
    if (late_us > kRefillSlackUs) s_fill_late.fetch_add(1, std::memory_order_relaxed);
    return false;
}

void lcd_health_cb(void* /*arg*/) {
    static uint32_t s_reported_us = 0;
    const uint32_t late = s_fill_late.exchange(0);
    const uint32_t worst = s_fill_worst_us.exchange(0);
    if (late == 0 && worst <= s_reported_us) return;
    s_reported_us = std::max(s_reported_us, worst);
    ESP_LOGI(TAG, "LCD refill: up to %luus slower than usual (limit %lu), over the limit %lu times",
             static_cast<unsigned long>(worst), static_cast<unsigned long>(kRefillSlackUs), static_cast<unsigned long>(late));
}

esp_err_t init_st7701_rgb(void) {
    esp_lcd_panel_io_handle_t panel_io = nullptr;
    spi_line_config_t line_cfg = {};
    line_cfg.cs_io_type = IO_TYPE_EXPANDER;
    line_cfg.cs_expander_pin = BSP_LCD_IO_SPI_CS;
    line_cfg.scl_io_type = IO_TYPE_EXPANDER;
    line_cfg.scl_expander_pin = BSP_LCD_IO_SPI_SCL;
    line_cfg.sda_io_type = IO_TYPE_EXPANDER;
    line_cfg.sda_expander_pin = BSP_LCD_IO_SPI_SDA;
    line_cfg.io_expander = s_io_exp;

    esp_lcd_panel_io_3wire_spi_config_t io_cfg = ST7701_PANEL_IO_3WIRE_SPI_CONFIG(line_cfg, 0);
    esp_err_t err = esp_lcd_new_panel_io_3wire_spi(&io_cfg, &panel_io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ST7701 3-wire SPI IO init failed: %s", esp_err_to_name(err));
        return err;
    }

    esp_lcd_rgb_panel_config_t rgb_cfg = {};
    rgb_cfg.clk_src = LCD_CLK_SRC_DEFAULT;
    rgb_cfg.timings.pclk_hz = 10 * 1000 * 1000;
    rgb_cfg.timings.h_res = LCD_WIDTH;
    rgb_cfg.timings.v_res = LCD_HEIGHT;
    rgb_cfg.timings.hsync_pulse_width = 8;
    rgb_cfg.timings.hsync_back_porch = 10;
    rgb_cfg.timings.hsync_front_porch = 20;
    rgb_cfg.timings.vsync_pulse_width = 8;
    rgb_cfg.timings.vsync_back_porch = 20;
    rgb_cfg.timings.vsync_front_porch = 10;
    rgb_cfg.timings.flags.pclk_active_neg = false;
    rgb_cfg.data_width = 16;
    rgb_cfg.bits_per_pixel = 16;
    rgb_cfg.num_fbs = 1;
    rgb_cfg.bounce_buffer_size_px = kBounceLines * LCD_WIDTH;
    rgb_cfg.dma_burst_size = 64;
    rgb_cfg.hsync_gpio_num = BSP_LCD_HSYNC;
    rgb_cfg.vsync_gpio_num = BSP_LCD_VSYNC;
    rgb_cfg.de_gpio_num = BSP_LCD_DE;
    rgb_cfg.pclk_gpio_num = BSP_LCD_PCLK;
    rgb_cfg.disp_gpio_num = BSP_LCD_DISP;
    rgb_cfg.data_gpio_nums[0] = BSP_LCD_DATA0;
    rgb_cfg.data_gpio_nums[1] = BSP_LCD_DATA1;
    rgb_cfg.data_gpio_nums[2] = BSP_LCD_DATA2;
    rgb_cfg.data_gpio_nums[3] = BSP_LCD_DATA3;
    rgb_cfg.data_gpio_nums[4] = BSP_LCD_DATA4;
    rgb_cfg.data_gpio_nums[5] = BSP_LCD_DATA5;
    rgb_cfg.data_gpio_nums[6] = BSP_LCD_DATA6;
    rgb_cfg.data_gpio_nums[7] = BSP_LCD_DATA7;
    rgb_cfg.data_gpio_nums[8] = BSP_LCD_DATA8;
    rgb_cfg.data_gpio_nums[9] = BSP_LCD_DATA9;
    rgb_cfg.data_gpio_nums[10] = BSP_LCD_DATA10;
    rgb_cfg.data_gpio_nums[11] = BSP_LCD_DATA11;
    rgb_cfg.data_gpio_nums[12] = BSP_LCD_DATA12;
    rgb_cfg.data_gpio_nums[13] = BSP_LCD_DATA13;
    rgb_cfg.data_gpio_nums[14] = BSP_LCD_DATA14;
    rgb_cfg.data_gpio_nums[15] = BSP_LCD_DATA15;
    rgb_cfg.flags.fb_in_psram = 1;

    st7701_vendor_config_t vendor_cfg = {};
    vendor_cfg.init_cmds = kSt7701InitCmds;
    vendor_cfg.init_cmds_size = sizeof(kSt7701InitCmds) / sizeof(kSt7701InitCmds[0]);
    vendor_cfg.rgb_config = &rgb_cfg;
    vendor_cfg.flags.mirror_by_cmd = 0;
    vendor_cfg.flags.auto_del_panel_io = 1;

    esp_lcd_panel_dev_config_t panel_cfg = {};
    panel_cfg.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
    panel_cfg.bits_per_pixel = 18;
    panel_cfg.reset_gpio_num = GPIO_NUM_NC;
    panel_cfg.vendor_config = &vendor_cfg;

    err = esp_lcd_new_panel_st7701(panel_io, &panel_cfg, &s_lcd_panel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_st7701 failed: %s", esp_err_to_name(err));
        return err;
    }
    esp_lcd_rgb_panel_event_callbacks_t lcd_cbs = {};
    lcd_cbs.on_vsync = on_lcd_vsync;
    lcd_cbs.on_frame_buf_complete = on_lcd_frame_filled;
    ESP_ERROR_CHECK(esp_lcd_rgb_panel_register_event_callbacks(s_lcd_panel, &lcd_cbs, nullptr));
    err = esp_lcd_panel_init(s_lcd_panel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_panel_init failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "ST7701 480x480 RGB LCD initialized on Core %d (bb=%dpx)",
             xPortGetCoreID(), kBounceLines * LCD_WIDTH);
    return ESP_OK;
}

struct St7701InitCtx {
    SemaphoreHandle_t done = nullptr;
    esp_err_t result = ESP_FAIL;
};

void st7701_init_task(void* arg) {
    auto* ctx = static_cast<St7701InitCtx*>(arg);
    ctx->result = init_st7701_rgb();
    xSemaphoreGive(ctx->done);
    vTaskDelete(nullptr);
}

esp_err_t init_st7701_rgb_on_core1(void) {
    St7701InitCtx ctx = {};
    ctx.done = xSemaphoreCreateBinary();
    if (!ctx.done) {
        return ESP_ERR_NO_MEM;
    }
    BaseType_t ok = xTaskCreatePinnedToCore(
        st7701_init_task, "lcd_init_c1", 8192, &ctx, 5, nullptr, 1);
    if (ok != pdPASS) {
        vSemaphoreDelete(ctx.done);
        ESP_LOGE(TAG, "Failed to create ST7701 init task on Core 1");
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(ctx.done, portMAX_DELAY);
    vSemaphoreDelete(ctx.done);
    return ctx.result;
}

esp_err_t init_gt911_touch(void) {
    esp_lcd_panel_io_handle_t tp_io = nullptr;
    esp_lcd_panel_io_i2c_config_t tp_io_cfg = {};
    tp_io_cfg.dev_addr = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS;
    tp_io_cfg.control_phase_bytes = 1;
    tp_io_cfg.dc_bit_offset = 0;
    tp_io_cfg.lcd_cmd_bits = 16;
    tp_io_cfg.scl_speed_hz = WS4B_I2C_FREQ_HZ;
    tp_io_cfg.flags.disable_control_phase = 1;

    esp_err_t err = esp_lcd_new_panel_io_i2c(s_i2c_bus, &tp_io_cfg, &tp_io);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "GT911 I2C IO init failed: %s", esp_err_to_name(err));
        return err;
    }

    esp_lcd_touch_config_t tp_cfg = {};
    tp_cfg.x_max = LCD_WIDTH - 1;
    tp_cfg.y_max = LCD_HEIGHT - 1;
    tp_cfg.rst_gpio_num = GPIO_NUM_NC;
    tp_cfg.int_gpio_num = GPIO_NUM_NC;

    err = esp_lcd_touch_new_i2c_gt911(tp_io, &tp_cfg, &s_touch);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "GT911 touch init failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "GT911 capacitive touch initialized");
    return ESP_OK;
}

void lvgl_tick_cb(void* /*arg*/) {
    lv_tick_inc(2);
}

void lvgl_flush_cb(lv_disp_drv_t* drv, const lv_area_t* area, lv_color_t* color_p) {
    if (s_lcd_panel && area && color_p) {
        esp_lcd_panel_draw_bitmap(s_lcd_panel, area->x1, area->y1, area->x2 + 1, area->y2 + 1, color_p);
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

}  // namespace

esp_err_t board_hal_init(int initial_relay_gpio, uint8_t initial_relay_active_level) {
    if (s_hal_initialized) return ESP_OK;

    // 1. Configure BOOT button (GPIO 0) input
    gpio_config_t btn_cfg = {};
    btn_cfg.pin_bit_mask = (1ULL << WS4B_BOOT_BTN_GPIO);
    btn_cfg.mode = GPIO_MODE_INPUT;
    btn_cfg.pull_up_en = GPIO_PULLUP_ENABLE;
    gpio_config(&btn_cfg);

    // 2. Initialize shared I2C0 bus (SDA=47, SCL=48)
    i2c_master_bus_config_t i2c_cfg = {};
    i2c_cfg.i2c_port = WS4B_I2C_PORT;
    i2c_cfg.sda_io_num = WS4B_I2C_SDA_GPIO;
    i2c_cfg.scl_io_num = WS4B_I2C_SCL_GPIO;
    i2c_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    i2c_cfg.glitch_ignore_cnt = 7;
    i2c_cfg.flags.enable_internal_pullup = true;
    ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_cfg, &s_i2c_bus));

    // 3. Backlight PWM (starts OFF), TCA9554 IO Expander, AXP2101 PMIC, PCF85063 RTC
    init_backlight_pwm();
    ESP_ERROR_CHECK(init_tca9554());
    ESP_ERROR_CHECK(axp2101_init(s_i2c_bus));
    pcf85063_init(s_i2c_bus);

    // 4. Optional local relay safe-off if user explicitly assigned a valid free GPIO
    if (initial_relay_gpio >= 0) {
        board_relay_safe_init(initial_relay_gpio, initial_relay_active_level);
    }

    // 5. ST7701 480x480 RGB LCD & GT911 Touch (init on Core 1 to isolate GDMA/VSYNC ISR)
    ESP_ERROR_CHECK(init_st7701_rgb_on_core1());
    init_gt911_touch();
    board_lcd_set_brightness(90);

    // 6. Full-Duplex BoxAudioCodec (ES8311 + ES7210 @ 16kHz w/ AEC ref)
    esp_err_t aud_err = ws4b_audio_init(s_i2c_bus);
    if (aud_err != ESP_OK) {
        ESP_LOGE(TAG, "ws4b_audio_init failed: %s", esp_err_to_name(aud_err));
    }

    s_hal_initialized = true;
    ESP_LOGI(TAG, "Waveshare ESP32-S3-Touch-LCD-4B HAL ready");
    return ESP_OK;
}

bool board_is_recovery_hold_8s(void) {
    if (gpio_get_level(WS4B_BOOT_BTN_GPIO) != 0) {
        return false;
    }
    ESP_LOGW(TAG, "BOOT button held at startup — keep holding 8s for Admin/Wi-Fi recovery...");
    int64_t start_ms = esp_timer_get_time() / 1000LL;
    while ((esp_timer_get_time() / 1000LL) - start_ms < WS4B_RECOVERY_HOLD_MS) {
        if (gpio_get_level(WS4B_BOOT_BTN_GPIO) != 0) {
            ESP_LOGI(TAG, "Recovery hold released early");
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGW(TAG, "8s recovery hold confirmed!");
    return true;
}

esp_err_t board_rtc_get(struct tm* out_tm) { return pcf85063_get_time(out_tm); }
esp_err_t board_rtc_set(const struct tm* in_tm) { return pcf85063_set_time(in_tm); }
esp_err_t board_pmic_get_battery(BatteryStatus* out) { return axp2101_get_battery(out); }

esp_err_t board_lcd_set_brightness(uint8_t percent) {
    if (percent > 100) percent = 100;
    uint32_t scaled = (static_cast<uint32_t>(percent) * kBlDutyMax) / 100U;
    uint32_t duty = DISPLAY_BACKLIGHT_INVERT ? (kBlDutyMax - scaled) : scaled;
    ledc_set_duty(kBlMode, kBlChannel, duty);
    ledc_update_duty(kBlMode, kBlChannel);
    return ESP_OK;
}

bool board_touch_read(TouchPoint* out) {
    if (!out) return false;
    out->pressed = false;
    out->x = 0;
    out->y = 0;
    out->hold_ms = 0;
    if (!s_touch) return false;

    if (esp_lcd_touch_read_data(s_touch) != ESP_OK) {
        return false;
    }
    uint16_t tx[1] = {0};
    uint16_t ty[1] = {0};
    uint8_t cnt = 0;
    if (esp_lcd_touch_get_coordinates(s_touch, tx, ty, nullptr, &cnt, 1) && cnt > 0) {
        out->pressed = true;
        out->x = tx[0];
        out->y = ty[0];
        return true;
    }
    return false;
}

esp_err_t board_lvgl_register(void) {
    if (s_lvgl_registered) return ESP_OK;

    lv_init();
    constexpr size_t kInternalBufPixels = LCD_WIDTH * 10;
    constexpr size_t kPsramBufPixels = LCD_WIDTH * 40;
    size_t buf_pixels = kInternalBufPixels;
    const char* heap_name = "internal DMA SRAM";

    s_lvgl_buf1 = static_cast<lv_color_t*>(heap_caps_malloc(
        buf_pixels * sizeof(lv_color_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
    if (!s_lvgl_buf1) {
        buf_pixels = kPsramBufPixels;
        heap_name = "PSRAM";
        s_lvgl_buf1 = static_cast<lv_color_t*>(
            heap_caps_malloc(buf_pixels * sizeof(lv_color_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!s_lvgl_buf1) {
            ESP_LOGE(TAG, "Failed to allocate LVGL draw buffer (%u px)",
                     static_cast<unsigned>(buf_pixels));
            return ESP_ERR_NO_MEM;
        }
        ESP_LOGW(TAG, "Internal DMA SRAM unavailable, fell back to PSRAM draw buffer");
    }

    lv_disp_draw_buf_init(&s_lvgl_draw_buf, s_lvgl_buf1, nullptr, buf_pixels);
    lv_disp_drv_init(&s_lvgl_disp_drv);
    s_lvgl_disp_drv.hor_res = LCD_WIDTH;
    s_lvgl_disp_drv.ver_res = LCD_HEIGHT;
    s_lvgl_disp_drv.flush_cb = lvgl_flush_cb;
    s_lvgl_disp_drv.draw_buf = &s_lvgl_draw_buf;
    lv_disp_drv_register(&s_lvgl_disp_drv);

    lv_indev_drv_init(&s_lvgl_indev_drv);
    s_lvgl_indev_drv.type = LV_INDEV_TYPE_POINTER;
    s_lvgl_indev_drv.read_cb = lvgl_touch_read_cb;
    lv_indev_drv_register(&s_lvgl_indev_drv);

    esp_timer_create_args_t tick_args = {};
    tick_args.callback = &lvgl_tick_cb;
    tick_args.name = "lvgl_tick";
    ESP_ERROR_CHECK(esp_timer_create(&tick_args, &s_lvgl_tick_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_lvgl_tick_timer, 2000));

    esp_timer_create_args_t health_args = {};
    health_args.callback = &lcd_health_cb;
    health_args.name = "lcd_health";
    static esp_timer_handle_t s_health_timer = nullptr;
    if (esp_timer_create(&health_args, &s_health_timer) == ESP_OK) {
        esp_timer_start_periodic(s_health_timer, 10000000);
    }

    s_lvgl_registered = true;
    ESP_LOGI(TAG, "LVGL 8.4 registered (draw buf: %u px / %u B in %s)",
             static_cast<unsigned>(buf_pixels),
             static_cast<unsigned>(buf_pixels * sizeof(lv_color_t)),
             heap_name);
    return ESP_OK;
}

esp_err_t board_audio_set_mode(AudioMode mode) { return ws4b_audio_set_mode(mode); }
esp_err_t board_audio_set_volume(uint8_t percent) { return ws4b_audio_set_volume(percent); }
esp_err_t board_audio_read_pcm(int16_t* dst, size_t samples, size_t* out_read, uint32_t timeout_ms) {
    return ws4b_audio_read_pcm(dst, samples, out_read, timeout_ms);
}
esp_err_t board_audio_read_ref_pcm(int16_t* dst, size_t frames, size_t* out_frames, uint32_t timeout_ms) {
    return ws4b_audio_read_ref_pcm(dst, frames, out_frames, timeout_ms);
}
esp_err_t board_audio_write_pcm(const int16_t* src, size_t samples, uint32_t timeout_ms) {
    return ws4b_audio_write_pcm(src, samples, timeout_ms);
}
void board_audio_flush_playback(void) { ws4b_audio_flush_playback(); }
esp_err_t board_audio_play_chime(ChimeType chime) { return ws4b_audio_play_chime(chime); }
esp_err_t board_audio_play_tone(uint16_t freq_hz, uint32_t duration_ms) {
    return ws4b_audio_play_tone(freq_hz, duration_ms);
}
uint8_t board_audio_get_playback_level(void) { return ws4b_audio_get_playback_level(); }
bool board_audio_is_playing(void) { return ws4b_audio_is_playing(); }
size_t board_audio_queued_samples(void) { return ws4b_audio_queued_samples(); }
void board_audio_set_background(bool background) { ws4b_audio_set_background(background); }

esp_err_t board_relay_safe_init(int gpio_num, uint8_t /*active_level*/) {
    // Waveshare 4B controls door exclusively via NUC Hub; GPIO 2 is BSP_LCD_DATA3!
    if (gpio_num >= 0) {
        ESP_LOGW(TAG, "Ignoring local relay GPIO %d on Waveshare 4B (protects RGB LCD pins)", gpio_num);
    }
    s_relay_gpio = -1;
    s_relay_initialized = false;
    return ESP_OK;
}

esp_err_t board_relay_set(bool /*energized*/) {
    return ESP_OK;
}

// Unused Grove UART stubs (Waveshare 4B uses NUC Hub over Wi-Fi)
esp_err_t board_cam_uart_init(void) { return ESP_OK; }
esp_err_t board_cam_uart_set_baud(int /*baud_rate*/) { return ESP_OK; }
esp_err_t board_cam_uart_send_line(const char* /*json_line*/) { return ESP_ERR_NOT_SUPPORTED; }
int board_cam_uart_recv_line(char* /*buf*/, size_t /*max_len*/, uint32_t /*timeout_ms*/) { return -1; }
int board_cam_uart_read_bytes(uint8_t* /*dst*/, size_t /*max_len*/, uint32_t /*timeout_ms*/) { return 0; }
