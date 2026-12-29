// board_hal.h for the M5Stack Core2: ILI9342C screen, FT6336U touch, BM8563 clock, AXP192 or AXP2101 power chip,
// and the sound of core2_audio.cc. The drivers of the power chip and the clock are those of the Core2 door controller.
#include "core2_board.h"

#include <algorithm>
#include <atomic>
#include <cstring>

#include "axp192_pmic.h"
#include "bm8563_rtc.h"
#include "board_config.h"
#include "board_hal.h"
#include "core2_audio.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "ui_test.h"

namespace {

constexpr const char* TAG = "core2_board";
constexpr int I2C_TIMEOUT_MS = 50;
constexpr int BUFFER_ROWS = 20;
constexpr int LV_TICK_MS = 5;

i2c_master_bus_handle_t s_i2c = nullptr;
i2c_master_dev_handle_t s_touch = nullptr;
int64_t s_touched_at_ms = 0;  // 0 = not touched
std::atomic<int> s_button{-1};

spi_device_handle_t s_lcd = nullptr;
spi_transaction_t s_pixels = {};
bool s_pixels_sent = false;
bool s_lvgl_ready = false;
lv_disp_draw_buf_t s_draw_buf;
lv_disp_drv_t s_disp;
lv_indev_drv_t s_indev;

int64_t now_ms() { return esp_timer_get_time() / 1000; }

// ---- Screen ----
constexpr intptr_t DATA = 1, PIXELS = 2;

void IRAM_ATTR before_transfer(spi_transaction_t* t) {
    gpio_set_level(LCD_SPI_DC_GPIO, reinterpret_cast<intptr_t>(t->user) != 0);
}

void IRAM_ATTR after_transfer(spi_transaction_t* t) {
    if (reinterpret_cast<intptr_t>(t->user) == PIXELS) s_disp.draw_buf->flushing = 0;  // = lv_disp_flush_ready
}

void lcd(uint8_t command, const void* data = nullptr, size_t len = 0) {
    spi_transaction_t t = {};
    t.length = 8;
    t.flags = SPI_TRANS_USE_TXDATA;
    t.tx_data[0] = command;
    spi_device_polling_transmit(s_lcd, &t);
    if (!len) return;
    t = {};
    t.length = len * 8;
    t.user = reinterpret_cast<void*>(DATA);
    if (len <= sizeof(t.tx_data)) {
        t.flags = SPI_TRANS_USE_TXDATA;
        std::memcpy(t.tx_data, data, len);
    } else {
        t.tx_buffer = data;
    }
    spi_device_polling_transmit(s_lcd, &t);
}

void lcd_window(int x0, int y0, int x1, int y1) {
    const uint8_t columns[] = {static_cast<uint8_t>(x0 >> 8), static_cast<uint8_t>(x0), static_cast<uint8_t>(x1 >> 8), static_cast<uint8_t>(x1)};
    const uint8_t rows[] = {static_cast<uint8_t>(y0 >> 8), static_cast<uint8_t>(y0), static_cast<uint8_t>(y1 >> 8), static_cast<uint8_t>(y1)};
    lcd(0x2A, columns, 4);
    lcd(0x2B, rows, 4);
    lcd(0x2C);
}

esp_err_t lcd_init() {
    gpio_config_t dc = {};
    dc.pin_bit_mask = 1ULL << LCD_SPI_DC_GPIO;
    dc.mode = GPIO_MODE_OUTPUT;
    ESP_RETURN_ON_ERROR(gpio_config(&dc), TAG, "DC pin");
    spi_bus_config_t bus = {};
    bus.mosi_io_num = LCD_SPI_MOSI_GPIO;
    bus.miso_io_num = -1;
    bus.sclk_io_num = LCD_SPI_SCK_GPIO;
    bus.quadwp_io_num = -1;
    bus.quadhd_io_num = -1;
    bus.max_transfer_sz = LCD_WIDTH * BUFFER_ROWS * 2;
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_SPI_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "SPI bus");
    spi_device_interface_config_t dev = {};
    dev.clock_speed_hz = LCD_SPI_CLOCK_HZ;
    dev.spics_io_num = LCD_SPI_CS_GPIO;
    dev.queue_size = 1;
    dev.pre_cb = before_transfer;
    dev.post_cb = after_transfer;
    ESP_RETURN_ON_ERROR(spi_bus_add_device(LCD_SPI_HOST, &dev, &s_lcd), TAG, "SPI device");

    // Same settings as the door controller (main/boards/m5stack_core2_door)
    static const uint8_t PLUS[] = {0x00, 0x0C, 0x11, 0x04, 0x11, 0x08, 0x37, 0x89, 0x4C, 0x06, 0x0C, 0x0A, 0x2E, 0x34, 0x0F};
    static const uint8_t MINUS[] = {0x00, 0x0B, 0x11, 0x05, 0x13, 0x09, 0x33, 0x67, 0x48, 0x07, 0x0E, 0x0B, 0x2E, 0x33, 0x0F};
    DMA_ATTR static uint8_t s_curve[16];
    lcd(0x01);
    vTaskDelay(pdMS_TO_TICKS(120));
    lcd(0xC8, "\xFF\x93\x42", 3);
    lcd(0xC0, "\x12\x12", 2);
    lcd(0xC1, "\x03", 1);
    lcd(0xB0, "\xE0", 1);
    lcd(0xF6, "\x01\x00\x00", 3);
    lcd(0x3A, "\x55", 1);
    lcd(0x36, "\x08", 1);
    lcd(0x21);
    std::memcpy(s_curve, PLUS, sizeof(PLUS));
    lcd(0xE0, s_curve, sizeof(PLUS));
    std::memcpy(s_curve, MINUS, sizeof(MINUS));
    lcd(0xE1, s_curve, sizeof(MINUS));
    lcd(0x11);
    vTaskDelay(pdMS_TO_TICKS(120));

    auto* black = static_cast<uint8_t*>(heap_caps_calloc(LCD_WIDTH * 2, 8, MALLOC_CAP_DMA));
    if (!black) return ESP_ERR_NO_MEM;
    lcd_window(0, 0, LCD_WIDTH - 1, LCD_HEIGHT - 1);
    for (int y = 0; y < LCD_HEIGHT; y += 8) {
        spi_transaction_t t = {};
        t.length = LCD_WIDTH * 8 * 16;
        t.tx_buffer = black;
        t.user = reinterpret_cast<void*>(DATA);
        spi_device_polling_transmit(s_lcd, &t);
    }
    heap_caps_free(black);
    lcd(0x29);
    return ESP_OK;
}

void flush(lv_disp_drv_t*, const lv_area_t* area, lv_color_t* pixels) {
    if (s_pixels_sent) {
        spi_transaction_t* done = nullptr;
        spi_device_get_trans_result(s_lcd, &done, portMAX_DELAY);
    }
    const size_t bytes = lv_area_get_size(area) * sizeof(lv_color_t);
    ui_test_on_flush(area, pixels);
    lcd_window(area->x1, area->y1, area->x2, area->y2);
    s_pixels = {};
    s_pixels.length = bytes * 8;
    s_pixels.tx_buffer = pixels;
    s_pixels.user = reinterpret_cast<void*>(PIXELS);
    s_pixels_sent = spi_device_queue_trans(s_lcd, &s_pixels, portMAX_DELAY) == ESP_OK;
}

// ---- Touch ----
esp_err_t touch_init() {
    i2c_device_config_t dev = {};
    dev.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dev.device_address = FT6336U_I2C_ADDR;
    dev.scl_speed_hz = CORE2_I2C_FREQ_HZ;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c, &dev, &s_touch), TAG, "touch");
    const uint8_t polling[] = {0xA4, 0x00}, threshold[] = {0x80, 22};
    i2c_master_transmit(s_touch, polling, 2, I2C_TIMEOUT_MS);
    return i2c_master_transmit(s_touch, threshold, 2, I2C_TIMEOUT_MS);
}

void read_pointer(lv_indev_drv_t*, lv_indev_data_t* data) {
    static int s_on_button = -1;
    TouchPoint p;
    const bool touched = ui_test_touch(&p) || board_touch_read(&p);
    data->state = LV_INDEV_STATE_RELEASED;
    if (touched && p.y >= LCD_HEIGHT) {
        // A swipe that ends down there is not a tap on a circle.
        if (s_on_button < 0 && p.hold_ms < 40) s_on_button = std::min(2, p.x * 3 / LCD_WIDTH);
        return;
    }
    if (touched) {
        s_on_button = -1;
        data->state = LV_INDEV_STATE_PRESSED;
        data->point.x = static_cast<lv_coord_t>(std::min<int>(p.x, LCD_WIDTH - 1));
        data->point.y = static_cast<lv_coord_t>(p.y);
    } else if (s_on_button >= 0) {
        s_button.store(s_on_button);
        s_on_button = -1;
    }
}

}  // namespace

int core2_board_take_button(void) { return s_button.exchange(-1); }

esp_err_t board_hal_init(int relay_gpio, uint8_t relay_active_level) {
    i2c_master_bus_config_t bus = {};
    bus.i2c_port = CORE2_I2C_PORT;
    bus.sda_io_num = CORE2_I2C_SDA_GPIO;
    bus.scl_io_num = CORE2_I2C_SCL_GPIO;
    bus.clk_source = I2C_CLK_SRC_DEFAULT;
    bus.glitch_ignore_cnt = 7;
    bus.flags.enable_internal_pullup = true;
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus, &s_i2c), TAG, "I2C");
    ESP_RETURN_ON_ERROR(axp192_init(s_i2c), TAG, "power chip");  // first: it switches the others on
    if (bm8563_init(s_i2c) != ESP_OK) ESP_LOGW(TAG, "No clock chip");
    ESP_RETURN_ON_ERROR(board_relay_safe_init(relay_gpio, relay_active_level), TAG, "relay");
    ESP_RETURN_ON_ERROR(lcd_init(), TAG, "screen");
    if (touch_init() != ESP_OK) ESP_LOGE(TAG, "The touch surface does not answer");
    ESP_RETURN_ON_ERROR(core2_audio_init(), TAG, "sound");
    axp192_set_green_led(false);
    ESP_LOGI(TAG, "M5Stack Core2 ready");
    return ESP_OK;
}

// Held at power-on: the left circle under the screen
bool board_is_recovery_hold_8s(void) {
    const auto held = [] {
        TouchPoint p;
        return board_touch_read(&p) && p.y >= LCD_HEIGHT && p.x < LCD_WIDTH / 3;
    };
    if (!held()) return false;
    ESP_LOGW(TAG, "Left circle held: %d s of that reset the admin password and Wi-Fi", CORE2_RECOVERY_HOLD_MS / 1000);
    core2_audio_tone(880, 60);
    const int64_t since = now_ms();
    int missed = 0;
    while (now_ms() - since < CORE2_RECOVERY_HOLD_MS) {
        vTaskDelay(pdMS_TO_TICKS(50));
        missed = held() ? 0 : missed + 1;
        if (missed > 2) return false;
    }
    core2_audio_tone(1320, 220);
    return true;
}

esp_err_t board_rtc_get(struct tm* out) { return bm8563_get_time(out); }
esp_err_t board_rtc_set(const struct tm* in) { return bm8563_set_time(in); }
esp_err_t board_pmic_get_battery(BatteryStatus* out) {
    const esp_err_t err = axp192_get_battery(out);
    // No working battery measures 0 V. The board then runs from USB alone: "full", and nothing to warn about.
    if (err == ESP_OK && out->usb_powered && out->voltage_v < 2.5f) out->percent = 100, out->charging = false;
    return err;
}
esp_err_t board_lcd_set_brightness(uint8_t percent) { return axp192_set_lcd_backlight(percent); }

bool board_touch_read(TouchPoint* out) {
    if (!out) return false;
    *out = {};
    if (!s_touch) return false;
    const uint8_t reg = 0x02;
    uint8_t d[5] = {};
    if (i2c_master_transmit_receive(s_touch, &reg, 1, d, sizeof(d), I2C_TIMEOUT_MS) != ESP_OK) return false;
    const int points = d[0] & 0x0F;
    if (points == 0 || points > 2) {
        s_touched_at_ms = 0;
        return false;
    }
    if (s_touched_at_ms == 0) s_touched_at_ms = now_ms();
    out->pressed = true;
    out->x = static_cast<uint16_t>((d[1] & 0x0F) << 8 | d[2]);
    out->y = static_cast<uint16_t>((d[3] & 0x0F) << 8 | d[4]);
    out->hold_ms = static_cast<uint32_t>(now_ms() - s_touched_at_ms);
    return true;
}

esp_err_t board_lvgl_register(void) {
    if (s_lvgl_ready) return ESP_OK;
    lv_init();
    constexpr size_t PIXELS_N = LCD_WIDTH * BUFFER_ROWS;
    auto* a = static_cast<lv_color_t*>(heap_caps_malloc(PIXELS_N * sizeof(lv_color_t), MALLOC_CAP_DMA));
    auto* b = static_cast<lv_color_t*>(heap_caps_malloc(PIXELS_N * sizeof(lv_color_t), MALLOC_CAP_DMA));
    if (!a) return ESP_ERR_NO_MEM;
    lv_disp_draw_buf_init(&s_draw_buf, a, b, PIXELS_N);
    lv_disp_drv_init(&s_disp);
    s_disp.hor_res = LCD_WIDTH;
    s_disp.ver_res = LCD_HEIGHT;
    s_disp.flush_cb = flush;
    s_disp.draw_buf = &s_draw_buf;
    if (!lv_disp_drv_register(&s_disp)) return ESP_FAIL;
    lv_indev_drv_init(&s_indev);
    s_indev.type = LV_INDEV_TYPE_POINTER;
    s_indev.read_cb = read_pointer;
    s_indev.gesture_limit = 36;  // a smaller surface than the panel's
    if (!lv_indev_drv_register(&s_indev)) return ESP_FAIL;

    esp_timer_create_args_t tick = {};
    tick.callback = [](void*) { lv_tick_inc(LV_TICK_MS); };
    tick.name = "lv_tick";
    esp_timer_handle_t timer = nullptr;
    ESP_RETURN_ON_ERROR(esp_timer_create(&tick, &timer), TAG, "tick");
    ESP_RETURN_ON_ERROR(esp_timer_start_periodic(timer, LV_TICK_MS * 1000), TAG, "tick");
    ui_test_start();
    s_lvgl_ready = true;
    return ESP_OK;
}

// ---- Sound ----
esp_err_t board_audio_set_mode(AudioMode) { return ESP_OK; }  // core2_audio.cc switches by itself
esp_err_t board_audio_set_volume(uint8_t percent) { return core2_audio_set_volume(percent); }
esp_err_t board_audio_read_pcm(int16_t* dst, size_t samples, size_t* out_read, uint32_t timeout_ms) {
    return core2_audio_read(dst, samples, out_read, timeout_ms);
}
esp_err_t board_audio_read_ref_pcm(int16_t*, size_t, size_t* out_frames, uint32_t) {
    if (out_frames) *out_frames = 0;
    return ESP_ERR_NOT_SUPPORTED;  // no way to record what the speaker plays
}
esp_err_t board_audio_write_pcm(const int16_t* src, size_t samples, uint32_t timeout_ms) {
    return core2_audio_write(src, samples, timeout_ms);
}
void board_audio_flush_playback(void) { core2_audio_flush(); }
esp_err_t board_audio_play_chime(ChimeType chime) { return core2_audio_chime(chime); }
esp_err_t board_audio_play_tone(uint16_t freq_hz, uint32_t duration_ms) { return core2_audio_tone(freq_hz, duration_ms); }
uint8_t board_audio_get_playback_level(void) { return core2_audio_level(); }
bool board_audio_is_playing(void) { return core2_audio_is_playing(); }
size_t board_audio_queued_samples(void) { return core2_audio_queued(); }
void board_audio_set_background(bool background) { core2_audio_set_background(background); }

// ---- Like the panel, this device has no relay of its own: the door is opened by the NUC Hub ----
esp_err_t board_relay_safe_init(int gpio_num, uint8_t) {
    if (gpio_num >= 0) ESP_LOGW(TAG, "Ignoring the relay on GPIO %d: the door is opened through the NUC Hub", gpio_num);
    return ESP_OK;
}
esp_err_t board_relay_set(bool) { return ESP_OK; }

// ---- The camera is reached through the NUC Hub, as on the panel ----
esp_err_t board_cam_uart_init(void) { return ESP_OK; }
esp_err_t board_cam_uart_set_baud(int) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t board_cam_uart_send_line(const char*) { return ESP_ERR_NOT_SUPPORTED; }
int board_cam_uart_recv_line(char*, size_t, uint32_t) { return -1; }
int board_cam_uart_read_bytes(uint8_t*, size_t, uint32_t) { return -1; }
