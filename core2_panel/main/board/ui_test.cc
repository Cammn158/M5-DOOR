#include "ui_test.h"

#if CORE2_UI_TEST

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include "assist_bridge.h"
#include "core2_audio.h"
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "lab_door/nuc_hub_client.h"
#include "net_portal/wifi_dual_manager.h"
#include "ui_lcd_bridge.h"
#include "xiaozhi_bridge.h"

namespace {

constexpr int W = 320, H = 240;
uint16_t* s_copy = nullptr;  // what is on the screen

struct Move {
    int x0, y0, x1, y1;
    int64_t from_ms, until_ms;
};
Move s_move = {};
std::atomic<bool> s_moving{false};

int64_t now_ms() { return esp_timer_get_time() / 1000; }

// "SHOT", then lines of runs (count and color in hex), then "END"
void send_screen() {
    printf("\nSHOT %d %d\n", W, H);
    char line[256];
    size_t n = 0;
    int lines = 0;
    for (int at = 0; at < W * H;) {
        const uint16_t color = s_copy[at];
        int run = 1;
        while (at + run < W * H && run < 0xFFFF && s_copy[at + run] == color) ++run;
        n += std::snprintf(line + n, sizeof(line) - n, "%x:%x ", run, color);
        at += run;
        if (n > 200 || at == W * H) {
            puts(line);
            n = 0;
            if (++lines % 20 == 0) vTaskDelay(1);  // printing keeps the core busy: let the idle task run, or its watchdog complains
        }
    }
    puts("END");
}

void print_memory() {
    printf("\nMEM internal=%u largest=%u lowest=%u psram=%u\n", static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
           static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
           static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    BatteryStatus b = {};
    board_pmic_get_battery(&b);
    printf("BATTERY %.2f V %u %% usb=%d charging=%d\n", b.voltage_v, b.percent, b.usb_powered, b.charging);
}

#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
void print_tasks() {
    static TaskStatus_t before[48], after[48];
    const UBaseType_t n0 = uxTaskGetSystemState(before, 48, nullptr);
    vTaskDelay(pdMS_TO_TICKS(2000));
    const UBaseType_t n1 = uxTaskGetSystemState(after, 48, nullptr);
    printf("\nTASKS\n");
    for (UBaseType_t i = 0; i < n1; ++i) {
        for (UBaseType_t k = 0; k < n0; ++k) {
            if (before[k].xHandle != after[i].xHandle) continue;
            const uint32_t us = after[i].ulRunTimeCounter - before[k].ulRunTimeCounter;
            printf("%-16s core %2d prio %2u cpu %4.1f%% stack left %u\n", after[i].pcTaskName,
                   after[i].xCoreID > 1 ? -1 : static_cast<int>(after[i].xCoreID), static_cast<unsigned>(after[i].uxCurrentPriority),
                   us / 20000.0, static_cast<unsigned>(after[i].usStackHighWaterMark));
        }
    }
    puts("END");
}
#endif

void run(const char* line) {
    int a, b, c, d, ms;
    char word[160];
    if (std::sscanf(line, "tap %d %d", &a, &b) == 2) {
        s_move = {a, b, a, b, now_ms(), now_ms() + 90};
        s_moving.store(true);
    } else if (std::sscanf(line, "hold %d %d %d", &a, &b, &ms) == 3) {
        s_move = {a, b, a, b, now_ms(), now_ms() + ms};
        s_moving.store(true);
    } else if (std::sscanf(line, "drag %d %d %d %d %d", &a, &b, &c, &d, &ms) == 5) {
        s_move = {a, b, c, d, now_ms(), now_ms() + ms};
        s_moving.store(true);
    } else if (std::strcmp(line, "shot") == 0) {
        send_screen();
    } else if (std::strcmp(line, "mem") == 0) {
        print_memory();
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    } else if (std::strcmp(line, "tasks") == 0) {
        print_tasks();
#endif
    } else if (std::sscanf(line, "say %159[^\n]", word) == 1) {  // as if it had been heard
        const AssistKind kind = assist_understand(word);
        AssistResult result = {};
        if (kind == AssistKind::Command) assist_execute(&result);
        printf("\nSAY kind=%d ok=%d text=%s\n", static_cast<int>(kind), result.ok, result.text);
    } else if (std::sscanf(line, "ask %31s %d", word, &a) >= 1) {
        const char* json = std::strchr(line, '{');
        assist_ask(word, json ? json : "{}");
    } else if (std::sscanf(line, "tone %d %d", &a, &ms) == 2) {
        core2_audio_tone(static_cast<uint16_t>(a), static_cast<uint32_t>(ms));
    } else if (std::sscanf(line, "volume %d", &a) == 1) {
        core2_audio_set_volume(static_cast<uint8_t>(a));
    } else if (std::sscanf(line, "state %d %159[^\n]", &a, word) >= 1) {
        ui_lcd_set_xiaozhi_state(static_cast<XiaozhiState>(a), std::strlen(line) > 8 ? word : "");
    } else if (std::sscanf(line, "mood %d", &a) == 1) {
        ui_lcd_set_emotion(static_cast<XiaozhiEmotion>(a));
    } else if (std::sscanf(line, "alert %d", &a) == 1) {
        ui_lcd_show_door_alert(static_cast<DoorUiEvent>(a), "Minh", "Thử màn hình thông báo", 6000);
    } else if (std::strcmp(line, "chat") == 0) {
        xiaozhi_toggle_chat();
    } else if (std::strcmp(line, "scan") == 0) {
        static WifiScanEntry s_found[20];
        size_t n = 0;
        wifi_dual_scan(s_found, 20, &n);
        for (size_t i = 0; i < n; ++i) printf("NETWORK %d dBm security %u  %s\n", s_found[i].rssi, s_found[i].authmode, s_found[i].ssid);
    } else if (std::strncmp(line, "wifi ", 5) == 0) {  // name, then a tab and the password if there is one
        WifiConfig wifi = {};
        door_get_wifi_config(&wifi);
        wifi.sta_ssid[0] = wifi.sta_pass[0] = 0;
        std::sscanf(line + 5, "%32[^\t]\t%64[^\n]", wifi.sta_ssid, wifi.sta_pass);
        wifi.sta_enabled = true;
        if (door_set_wifi_config(&wifi) == ESP_OK) wifi_dual_apply_config(&wifi);
    } else if (std::strncmp(line, "hub ", 4) == 0) {  // address of the NUC Hub; the token stays as it is
        HubConfig hub = {};
        hub.enabled = true;
        strlcpy(hub.url, line + 4, sizeof(hub.url));
        printf("\nHUB saved: %s\n", esp_err_to_name(door_set_hub_config(&hub)));
    } else if (std::sscanf(line, "get %d %159s", &a, word) == 2) {  // reads a page of the hub so many times, with the time taken
        std::string answer;
        for (int i = 0; i < a; ++i) {
            const int64_t from = now_ms();
            const int status = nuc_hub_request(word, nullptr, 8000, &answer, 200000);
            printf("\nGET %d: http %d, %u bytes, %d ms\n", i, status, static_cast<unsigned>(answer.size()), static_cast<int>(now_ms() - from));
        }
    } else if (std::sscanf(line, "phone %d", &a) == 1) {
        ui_lcd_set_phone_mode(a != 0);
    } else {
        printf("\n? %s\n", line);
        return;
    }
    printf("\nOK %s\n", line);
}

void task(void*) {
    static char line[256];
    size_t n = 0;
    while (true) {
        uint8_t c;
        if (uart_read_bytes(UART_NUM_0, &c, 1, portMAX_DELAY) != 1) continue;
        if (c == '\r') continue;
        if (c != '\n') {
            if (n + 1 < sizeof(line)) line[n++] = static_cast<char>(c);
            continue;
        }
        line[n] = 0;
        n = 0;
        run(line);
    }
}

}  // namespace

void ui_test_start(void) {
    s_copy = static_cast<uint16_t*>(heap_caps_calloc(W * H, 2, MALLOC_CAP_SPIRAM));
    if (!s_copy || uart_driver_install(UART_NUM_0, 512, 0, 0, nullptr, 0) != ESP_OK) return;
    xTaskCreatePinnedToCoreWithCaps(task, "ui_test", 8192, nullptr, 2, nullptr, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void ui_test_on_flush(const lv_area_t* area, const lv_color_t* pixels) {
    if (!s_copy) return;
    for (int y = area->y1; y <= area->y2; ++y) {
        const int w = area->x2 - area->x1 + 1;
        std::memcpy(s_copy + y * W + area->x1, pixels, w * 2);
        pixels += w;
    }
}

bool ui_test_touch(TouchPoint* out) {
    if (!s_moving.load()) return false;
    const int64_t t = now_ms();
    if (t >= s_move.until_ms) {
        s_moving.store(false);
        return false;
    }
    const float part = static_cast<float>(t - s_move.from_ms) / static_cast<float>(s_move.until_ms - s_move.from_ms);
    *out = {true, static_cast<uint16_t>(s_move.x0 + (s_move.x1 - s_move.x0) * part),
            static_cast<uint16_t>(s_move.y0 + (s_move.y1 - s_move.y0) * part), static_cast<uint32_t>(t - s_move.from_ms)};
    return true;
}

#endif
