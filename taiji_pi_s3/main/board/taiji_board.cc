#include "taiji_board.h"

#include <algorithm>
#include <cstring>

#include "board_config.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#if TAIJI_MIC_PDM
#include "driver/i2s_pdm.h"
#endif
#include "driver/ledc.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_st77916.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "st77916_init.h"

namespace {

constexpr const char* TAG = "taiji_board";
constexpr ledc_channel_t BL_CH = LEDC_CHANNEL_0;
constexpr ledc_timer_t BL_TIMER = LEDC_TIMER_0;
constexpr uint32_t LV_BUF_LINES = 20;

i2c_master_bus_handle_t s_i2c_bus = nullptr;
i2c_master_dev_handle_t s_tp_dev = nullptr;
i2s_chan_handle_t s_mic_chan = nullptr;
esp_lcd_panel_io_handle_t s_panel_io = nullptr;
esp_lcd_panel_handle_t s_panel = nullptr;
lv_disp_t* s_disp = nullptr;
lv_disp_drv_t s_disp_drv;
lv_disp_draw_buf_t s_draw_buf;
lv_indev_drv_t s_indev_drv;
SemaphoreHandle_t s_lv_mtx = nullptr;
esp_timer_handle_t s_lv_tick_timer = nullptr;
uint8_t s_backlight = 80;
bool s_touch_ok = false;

bool lcd_flush_ready_cb(esp_lcd_panel_io_handle_t, esp_lcd_panel_io_event_data_t*, void* user_ctx) {
    lv_disp_drv_t* drv = static_cast<lv_disp_drv_t*>(user_ctx);
    lv_disp_flush_ready(drv);
    return false;
}

void lvgl_flush_cb(lv_disp_drv_t* drv, const lv_area_t* area, lv_color_t* color_map) {
    esp_lcd_panel_handle_t panel = static_cast<esp_lcd_panel_handle_t>(drv->user_data);
    esp_lcd_panel_draw_bitmap(panel, area->x1, area->y1, area->x2 + 1, area->y2 + 1, color_map);
}

void lvgl_touch_read_cb(lv_indev_drv_t*, lv_indev_data_t* data) {
    if (!s_tp_dev) {
        data->state = LV_INDEV_STATE_REL;
        return;
    }
    static int64_t s_last_err_ms = 0;
    uint8_t reg = 0x02;
    uint8_t buf[6] = {};
    esp_err_t err = i2c_master_transmit_receive(s_tp_dev, &reg, 1, buf, sizeof(buf), 15);
    if (err != ESP_OK) {
        int64_t now = esp_timer_get_time() / 1000;
        if (now - s_last_err_ms > 2000) {
            s_last_err_ms = now;
            ESP_LOGW(TAG, "TP I2C read err: %s", esp_err_to_name(err));
        }
        data->state = LV_INDEV_STATE_REL;
        return;
    }
    uint8_t num = buf[0] & 0x0F;
    if (num > 0) {
        int raw_x = ((buf[1] & 0x0F) << 8) | buf[2];
        int raw_y = ((buf[3] & 0x0F) << 8) | buf[4];
        int x = DISPLAY_MIRROR_X ? (DISPLAY_WIDTH - 1 - raw_x) : raw_x;
        int y = DISPLAY_MIRROR_Y ? (DISPLAY_HEIGHT - 1 - raw_y) : raw_y;
        if (x >= 0 && x < DISPLAY_WIDTH && y >= 0 && y < DISPLAY_HEIGHT) {
            data->point.x = x;
            data->point.y = y;
            data->state = LV_INDEV_STATE_PR;
            return;
        }
    }
    data->state = LV_INDEV_STATE_REL;
}

void lvgl_tick_cb(void*) {
    lv_tick_inc(2);
}

void lvgl_task(void*) {
    while (true) {
        uint32_t delay_ms = 10;
        if (taiji_ui_lock(50)) {
            delay_ms = lv_timer_handler();
            taiji_ui_unlock();
        }
        if (delay_ms < 5) delay_ms = 5;
        if (delay_ms > 50) delay_ms = 50;
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

void init_mute_pin() {
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << AUDIO_MUTE_PIN;
    io.mode = GPIO_MODE_OUTPUT;
    gpio_config(&io);
    // LOW = muted (speaker intentionally unused on this node)
    gpio_set_level(AUDIO_MUTE_PIN, 0);
}

void init_backlight() {
    ledc_timer_config_t tcfg = {};
    tcfg.speed_mode = LEDC_LOW_SPEED_MODE;
    tcfg.duty_resolution = LEDC_TIMER_10_BIT;
    tcfg.timer_num = BL_TIMER;
    tcfg.freq_hz = 5000;
    tcfg.clk_cfg = LEDC_AUTO_CLK;
    ESP_ERROR_CHECK(ledc_timer_config(&tcfg));

    ledc_channel_config_t ccfg = {};
    ccfg.gpio_num = QSPI_LCD_BL;
    ccfg.speed_mode = LEDC_LOW_SPEED_MODE;
    ccfg.channel = BL_CH;
    ccfg.timer_sel = BL_TIMER;
    ccfg.duty = 0;
    ESP_ERROR_CHECK(ledc_channel_config(&ccfg));
}

esp_err_t init_touch() {
    // Hardware reset CST816S cleanly (helps avoid stuck chip_id=0x00)
    gpio_config_t rst = {};
    rst.pin_bit_mask = 1ULL << TP_RST_PIN;
    rst.mode = GPIO_MODE_OUTPUT;
    gpio_config(&rst);
    gpio_set_level(TP_RST_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(TP_RST_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(60));

    i2c_master_bus_config_t bcfg = {};
    bcfg.i2c_port = TP_I2C_PORT;
    bcfg.sda_io_num = TP_I2C_SDA;
    bcfg.scl_io_num = TP_I2C_SCL;
    bcfg.clk_source = I2C_CLK_SRC_DEFAULT;
    bcfg.glitch_ignore_cnt = 7;
    bcfg.flags.enable_internal_pullup = 1;
    esp_err_t err = i2c_new_master_bus(&bcfg, &s_i2c_bus);
    if (err != ESP_OK) return err;

    i2c_device_config_t dcfg = {};
    dcfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dcfg.device_address = TP_CST816S_ADDR;
    dcfg.scl_speed_hz = 400000;
    err = i2c_master_bus_add_device(s_i2c_bus, &dcfg, &s_tp_dev);
    if (err != ESP_OK) return err;

    uint8_t reg = 0xA3;
    uint8_t chip_id = 0xFF;
    if (i2c_master_transmit_receive(s_tp_dev, &reg, 1, &chip_id, 1, 50) == ESP_OK) {
        s_touch_ok = (chip_id != 0xFF);
        ESP_LOGI(TAG, "CST816S ready (chip_id=0x%02X)", chip_id);
    } else {
        ESP_LOGW(TAG, "CST816S no ACK on 0x%02X (continuing without touch)", TP_CST816S_ADDR);
        s_touch_ok = false;
    }
    return ESP_OK;
}

esp_err_t init_lcd() {
    spi_bus_config_t bus = {};
    bus.data0_io_num = QSPI_LCD_DATA0;
    bus.data1_io_num = QSPI_LCD_DATA1;
    bus.sclk_io_num = QSPI_LCD_PCLK;
    bus.data2_io_num = QSPI_LCD_DATA2;
    bus.data3_io_num = QSPI_LCD_DATA3;
    bus.max_transfer_sz = DISPLAY_WIDTH * LV_BUF_LINES * sizeof(uint16_t);
    ESP_ERROR_CHECK(spi_bus_initialize(QSPI_LCD_HOST, &bus, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_spi_config_t io_cfg = {};
    io_cfg.cs_gpio_num = QSPI_LCD_CS;
    io_cfg.dc_gpio_num = GPIO_NUM_NC;
    io_cfg.spi_mode = 0;
    io_cfg.pclk_hz = QSPI_LCD_PCLK_HZ;
    io_cfg.trans_queue_depth = 10;
    io_cfg.on_color_trans_done = lcd_flush_ready_cb;
    io_cfg.user_ctx = &s_disp_drv;
    io_cfg.lcd_cmd_bits = 32;
    io_cfg.lcd_param_bits = 8;
    io_cfg.flags.quad_mode = true;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)QSPI_LCD_HOST, &io_cfg, &s_panel_io));

    st77916_vendor_config_t vendor = {};
    vendor.init_cmds = lcd_init_cmds;
    vendor.init_cmds_size = sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]);
    vendor.flags.use_qspi_interface = 1;

    esp_lcd_panel_dev_config_t pcfg = {};
    pcfg.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
    pcfg.bits_per_pixel = 16;
    pcfg.reset_gpio_num = QSPI_LCD_RST;
    pcfg.vendor_config = &vendor;
    ESP_ERROR_CHECK(esp_lcd_new_panel_st77916(s_panel_io, &pcfg, &s_panel));

    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(s_panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y));
    ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(s_panel, DISPLAY_SWAP_XY));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));
    return ESP_OK;
}

esp_err_t init_lvgl() {
    lv_init();
    size_t px = DISPLAY_WIDTH * LV_BUF_LINES;
    lv_color_t* buf1 = static_cast<lv_color_t*>(heap_caps_malloc(px * sizeof(lv_color_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    lv_color_t* buf2 = static_cast<lv_color_t*>(heap_caps_malloc(px * sizeof(lv_color_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!buf1 || !buf2) {
        if (buf1) heap_caps_free(buf1);
        if (buf2) heap_caps_free(buf2);
        buf1 = static_cast<lv_color_t*>(heap_caps_malloc(px * sizeof(lv_color_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        buf2 = nullptr;
    }
    if (!buf1) return ESP_ERR_NO_MEM;

    lv_disp_draw_buf_init(&s_draw_buf, buf1, buf2, px);
    lv_disp_drv_init(&s_disp_drv);
    s_disp_drv.hor_res = DISPLAY_WIDTH;
    s_disp_drv.ver_res = DISPLAY_HEIGHT;
    s_disp_drv.flush_cb = lvgl_flush_cb;
    s_disp_drv.draw_buf = &s_draw_buf;
    s_disp_drv.user_data = s_panel;
    s_disp = lv_disp_drv_register(&s_disp_drv);

    lv_indev_drv_init(&s_indev_drv);
    s_indev_drv.type = LV_INDEV_TYPE_POINTER;
    s_indev_drv.read_cb = lvgl_touch_read_cb;
    lv_indev_drv_register(&s_indev_drv);

    s_lv_mtx = xSemaphoreCreateRecursiveMutex();
    const esp_timer_create_args_t tick_args = {
        .callback = lvgl_tick_cb,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "lv_tick",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&tick_args, &s_lv_tick_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_lv_tick_timer, 2000));
    xTaskCreatePinnedToCore(lvgl_task, "lvgl", 6144, nullptr, 4, nullptr, 0);
    return ESP_OK;
}

esp_err_t init_mic() {
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, nullptr, &s_mic_chan));

#if TAIJI_MIC_PDM
    i2s_pdm_rx_config_t pdm_cfg = {
        .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(AUDIO_MIC_SAMPLE_RATE),
        .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .clk = AUDIO_MIC_WS_PIN,
            .din = AUDIO_MIC_SD_PIN,
            .invert_flags = {.clk_inv = false},
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_pdm_rx_mode(s_mic_chan, &pdm_cfg));
#else
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_MIC_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = AUDIO_MIC_SCK_PIN,
            .ws = AUDIO_MIC_WS_PIN,
            .dout = I2S_GPIO_UNUSED,
            .din = AUDIO_MIC_SD_PIN,
            .invert_flags = {.mclk_inv = false, .bclk_inv = false, .ws_inv = false},
        },
    };
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_mic_chan, &std_cfg));
#endif
    ESP_ERROR_CHECK(i2s_channel_enable(s_mic_chan));
    ESP_LOGI(TAG, "Mic ready (%s, %d Hz)", TAIJI_MIC_PDM ? "PDM" : "I2S-STD", AUDIO_MIC_SAMPLE_RATE);
    return ESP_OK;
}

}  // namespace

esp_err_t taiji_board_init(void) {
    init_mute_pin();
    init_backlight();
    ESP_ERROR_CHECK(init_touch());
    ESP_ERROR_CHECK(init_lcd());
    ESP_ERROR_CHECK(init_lvgl());
    ESP_ERROR_CHECK(init_mic());
    taiji_board_set_backlight(80);
    return ESP_OK;
}

esp_err_t taiji_board_set_backlight(uint8_t percent) {
    if (percent > 100) percent = 100;
    s_backlight = percent;
    uint32_t duty = (1023U * percent) / 100U;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, BL_CH, duty);
    return ledc_update_duty(LEDC_LOW_SPEED_MODE, BL_CH);
}

uint8_t taiji_board_get_backlight(void) {
    return s_backlight;
}

esp_err_t taiji_board_mic_read(int16_t* out, size_t max_samples, size_t* out_samples, uint32_t timeout_ms) {
    if (out_samples) *out_samples = 0;
    if (!s_mic_chan || !out || max_samples == 0) return ESP_ERR_INVALID_STATE;

#if TAIJI_MIC_PDM
    size_t bytes_read = 0;
    esp_err_t err = i2s_channel_read(s_mic_chan, out, max_samples * sizeof(int16_t), &bytes_read, timeout_ms);
    if (out_samples) *out_samples = bytes_read / sizeof(int16_t);
    return err;
#else
    static int32_t s_raw[512];
    size_t chunk = (max_samples > 512) ? 512 : max_samples;
    size_t bytes_read = 0;
    esp_err_t err = i2s_channel_read(s_mic_chan, s_raw, chunk * sizeof(int32_t), &bytes_read, timeout_ms);
    size_t n = bytes_read / sizeof(int32_t);
    for (size_t i = 0; i < n; ++i) {
        // MEMS mic speech is quiet: keep 4 extra bits (x16), same as the stock Xiaozhi firmware.
        out[i] = static_cast<int16_t>(std::clamp<int32_t>(s_raw[i] >> 12, INT16_MIN, INT16_MAX));
    }
    if (out_samples) *out_samples = n;
    return err;
#endif
}

bool taiji_ui_lock(uint32_t timeout_ms) {
    if (!s_lv_mtx) return false;
    return xSemaphoreTakeRecursive(s_lv_mtx, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void taiji_ui_unlock(void) {
    if (s_lv_mtx) xSemaphoreGiveRecursive(s_lv_mtx);
}

lv_disp_t* taiji_board_get_disp(void) {
    return s_disp;
}

bool taiji_board_touch_ok(void) {
    return s_touch_ok;
}
