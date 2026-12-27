#include <ArduinoJson.h>
#include <M5Unified.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>

#include "lab_now.h"

static const uint8_t BROADCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
static const uint32_t HELLO_MS = 3000;

struct Frame {
    uint8_t mac[6];
    uint32_t seq;
    char json[LAB_NOW_MAX_JSON + 1];
};

// Always off after power-up.
static bool g_on = false;
static int g_brightness = 80;       // 1..100 %
static uint32_t g_color = 0xFFD080;  // warm white
static QueueHandle_t g_commands;
static uint8_t g_last_mac[6];
static uint32_t g_last_seq;
static bool g_have_last = false;

static void draw() {
    auto& d = M5.Display;
    const int cx = d.width() / 2, cy = d.height() / 2 - d.height() / 12, r = d.height() / 5;
    const uint16_t bg = g_on ? d.color24to16(g_color) : TFT_BLACK;
    const uint16_t fg = g_on ? TFT_BLACK : TFT_DARKGREY;
    d.setBrightness(g_on ? map(g_brightness, 1, 100, 25, 255) : 40);
    d.startWrite();
    d.fillScreen(bg);
    if (g_on) d.fillCircle(cx, cy, r, TFT_WHITE);
    for (int i = 0; i < 3; ++i) d.drawCircle(cx, cy, r - i, fg);
    d.fillRoundRect(cx - r / 2, cy + r, r, r / 2, 4, fg);
    d.setTextColor(fg, bg);
    d.setTextDatum(bottom_center);
    if (d.height() > 200) {
        d.setFont(&fonts::FreeSansBold12pt7b);
    } else {
        d.setFont(&fonts::Font2);
    }
    char text[24];
    if (g_on) {
        snprintf(text, sizeof(text), "ON  %d%%", g_brightness);
    } else {
        snprintf(text, sizeof(text), "OFF");
    }
    d.drawString(text, cx, d.height() - 6);
    d.endWrite();
}

static void put_state(JsonObject state) {
    char color[8];
    snprintf(color, sizeof(color), "#%06X", static_cast<unsigned>(g_color));
    state["on"] = g_on;
    state["brightness"] = g_brightness;
    state["color"] = color;
}

static void send_frame(const uint8_t* mac, LabNowType type, uint32_t seq, const JsonDocument& doc) {
    uint8_t buf[LAB_NOW_MAX_FRAME];
    LabNowHeader head = {{'L', 'A', 'B', '1'}, type, seq};
    memcpy(buf, &head, sizeof(head));
    const size_t n = serializeJson(doc, buf + sizeof(head), sizeof(buf) - sizeof(head));
    if (!esp_now_is_peer_exist(mac)) {
        esp_now_peer_info_t peer = {};
        memcpy(peer.peer_addr, mac, 6);
        peer.ifidx = WIFI_IF_STA;
        esp_now_add_peer(&peer);
    }
    esp_now_send(mac, buf, sizeof(head) + n);
}

static void send_hello() {
    JsonDocument doc;
    doc["name"] = DEVICE_NAME;
    doc["kind"] = "light";
    put_state(doc["state"].to<JsonObject>());
    send_frame(BROADCAST, LAB_HELLO, 0, doc);
}

static void on_receive(const uint8_t* mac, const uint8_t* data, int len) {
    LabNowHeader head;
    if (len < static_cast<int>(sizeof(head)) || len > LAB_NOW_MAX_FRAME) return;
    memcpy(&head, data, sizeof(head));
    if (memcmp(head.magic, "LAB1", 4) != 0 || head.type != LAB_CMD) return;
    Frame f = {};
    memcpy(f.mac, mac, 6);
    f.seq = head.seq;
    memcpy(f.json, data + sizeof(head), len - sizeof(head));
    xQueueSend(g_commands, &f, 0);
}

static void apply(const Frame& f) {
    const bool repeat = g_have_last && f.seq == g_last_seq && memcmp(f.mac, g_last_mac, 6) == 0;
    JsonDocument cmd;
    if (!repeat && !deserializeJson(cmd, f.json)) {
        if (cmd["on"].is<bool>()) g_on = cmd["on"];
        if (cmd["brightness"].is<int>()) g_brightness = constrain(cmd["brightness"].as<int>(), 1, 100);
        const char* color = cmd["color"];
        if (color && color[0] == '#' && strlen(color) == 7) g_color = strtoul(color + 1, nullptr, 16) & 0xFFFFFF;
        g_have_last = true;
        g_last_seq = f.seq;
        memcpy(g_last_mac, f.mac, 6);
    }
    JsonDocument state;  // acknowledge first: drawing takes tens of milliseconds
    put_state(state.to<JsonObject>());
    send_frame(f.mac, LAB_ACK, f.seq, state);
    if (!repeat && cmd.size() > 0) draw();
}

void setup() {
    M5.begin();
    Serial.begin(115200);
    if (M5.Display.width() < M5.Display.height()) M5.Display.setRotation(1);
    draw();
    g_commands = xQueueCreate(8, sizeof(Frame));

    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_set_channel(LAB_NOW_CHANNEL, WIFI_SECOND_CHAN_NONE);
    const bool ok = esp_now_init() == ESP_OK && esp_now_register_recv_cb(on_receive) == ESP_OK;
    Serial.printf("lamp ready: esp_now=%d mac=%s channel=%d\n", ok, WiFi.macAddress().c_str(), LAB_NOW_CHANNEL);
}

void loop() {
    static uint32_t last_hello = 0;
    Frame f;
    while (xQueueReceive(g_commands, &f, pdMS_TO_TICKS(5))) {
        apply(f);
        Serial.printf("cmd %u %s\n", static_cast<unsigned>(f.seq), f.json);
    }
    M5.update();
    const bool toggled = M5.Touch.getDetail().wasClicked() || M5.BtnA.wasClicked();
    if (toggled) {
        g_on = !g_on;
        draw();
    }
    if (toggled || millis() - last_hello > HELLO_MS) {
        last_hello = millis();
        send_hello();
    }
}
