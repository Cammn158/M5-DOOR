#include "now_hub.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_now.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "host_link.h"
#include "lab_now.h"

namespace {

constexpr const char* TAG = "now_hub";
constexpr int ATTEMPTS = 8;
constexpr TickType_t ACK_WAIT = pdMS_TO_TICKS(60);

struct Command {
    uint8_t mac[6];
    uint32_t seq;
    char json[LAB_NOW_MAX_JSON + 1];
};

struct Received {
    uint8_t mac[6];
    int8_t rssi;
    uint8_t type;
    uint32_t seq;
    char json[LAB_NOW_MAX_JSON + 1];
};

QueueHandle_t s_commands = nullptr;
QueueHandle_t s_acks = nullptr;
QueueHandle_t s_hellos = nullptr;

void on_receive(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
    LabNowHeader head;
    if (len < static_cast<int>(sizeof(head)) || len > LAB_NOW_MAX_FRAME) return;
    std::memcpy(&head, data, sizeof(head));
    if (std::memcmp(head.magic, "LAB1", 4) != 0) return;
    Received r = {};
    std::memcpy(r.mac, info->src_addr, 6);
    r.rssi = static_cast<int8_t>(info->rx_ctrl->rssi);
    r.type = head.type;
    r.seq = head.seq;
    std::memcpy(r.json, data + sizeof(head), len - sizeof(head));
    for (char* c = r.json; *c; ++c) {
        if (*c == '\n' || *c == '\r') *c = ' ';  // must stay one line on the USB link
    }
    if (head.type == LAB_ACK) xQueueSend(s_acks, &r, 0);
    if (head.type == LAB_HELLO) xQueueSend(s_hellos, &r, 0);
}

bool deliver(const Command& cmd, Received* ack) {
    if (!esp_now_is_peer_exist(cmd.mac)) {
        esp_now_peer_info_t peer = {};
        std::memcpy(peer.peer_addr, cmd.mac, 6);
        peer.ifidx = WIFI_IF_STA;
        if (esp_now_add_peer(&peer) != ESP_OK) return false;
    }
    uint8_t frame[LAB_NOW_MAX_FRAME];
    LabNowHeader head = {{'L', 'A', 'B', '1'}, LAB_CMD, cmd.seq};
    const size_t n = std::strlen(cmd.json);
    std::memcpy(frame, &head, sizeof(head));
    std::memcpy(frame + sizeof(head), cmd.json, n);
    for (int i = 0; i < ATTEMPTS; ++i) {
        esp_now_send(cmd.mac, frame, sizeof(head) + n);
        const TickType_t start = xTaskGetTickCount();
        TickType_t waited = 0;
        while (waited < ACK_WAIT && xQueueReceive(s_acks, ack, ACK_WAIT - waited) == pdTRUE) {
            if (ack->seq == cmd.seq && std::memcmp(ack->mac, cmd.mac, 6) == 0) return true;
            waited = xTaskGetTickCount() - start;
        }
    }
    return false;
}

void command_task(void*) {
    static Command cmd;
    static Received ack;
    static char msg[LAB_NOW_MAX_FRAME + 32];
    while (true) {
        xQueueReceive(s_commands, &cmd, portMAX_DELAY);
        if (deliver(cmd, &ack)) {
            std::snprintf(msg, sizeof(msg), "%lu %s", static_cast<unsigned long>(cmd.seq), ack.json);
            host_link_send("ack", msg);
        } else {
            std::snprintf(msg, sizeof(msg), "%lu", static_cast<unsigned long>(cmd.seq));
            host_link_send("fail", msg);
        }
    }
}

void hello_task(void*) {
    static Received r;
    static char msg[LAB_NOW_MAX_FRAME + 48];
    while (true) {
        xQueueReceive(s_hellos, &r, portMAX_DELAY);
        std::snprintf(msg, sizeof(msg), "%02x:%02x:%02x:%02x:%02x:%02x %d %s", r.mac[0], r.mac[1], r.mac[2],
                      r.mac[3], r.mac[4], r.mac[5], r.rssi, r.json);
        host_link_send("dev", msg);
    }
}

}  // namespace

esp_err_t now_hub_init(void) {
    s_commands = xQueueCreate(8, sizeof(Command));
    s_acks = xQueueCreate(4, sizeof(Received));
    s_hellos = xQueueCreate(8, sizeof(Received));
    if (!s_commands || !s_acks || !s_hellos) return ESP_ERR_NO_MEM;

    // Radio only: never joins a Wi-Fi network, stays on the lab channel.
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event loop");
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.nvs_enable = 0;
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "wifi init");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "storage");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "mode");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start");
    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "ps");
    ESP_RETURN_ON_ERROR(esp_wifi_set_channel(LAB_NOW_CHANNEL, WIFI_SECOND_CHAN_NONE), TAG, "channel");
    ESP_RETURN_ON_ERROR(esp_now_init(), TAG, "esp_now");
    ESP_RETURN_ON_ERROR(esp_now_register_recv_cb(on_receive), TAG, "recv cb");

    if (xTaskCreate(command_task, "now_cmd", 4096, nullptr, 5, nullptr) != pdPASS ||
        xTaskCreate(hello_task, "now_hello", 4096, nullptr, 4, nullptr) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "ESP-NOW ready on channel %d", LAB_NOW_CHANNEL);
    return ESP_OK;
}

void now_hub_send_line(const char* args) {
    Command cmd = {};
    unsigned m[6];
    unsigned long seq = 0;
    int used = 0;
    if (std::sscanf(args, "%2x:%2x:%2x:%2x:%2x:%2x %lu %n", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5], &seq, &used) != 7 ||
        used == 0) {
        ESP_LOGW(TAG, "Bad @send line");
        return;
    }
    for (int i = 0; i < 6; ++i) cmd.mac[i] = static_cast<uint8_t>(m[i]);
    cmd.seq = seq;
    const bool fits = std::strlen(args + used) <= LAB_NOW_MAX_JSON;
    if (fits) std::strcpy(cmd.json, args + used);
    if (!s_commands || !fits || xQueueSend(s_commands, &cmd, 0) != pdTRUE) {
        char id[16];
        std::snprintf(id, sizeof(id), "%lu", seq);
        host_link_send("fail", id);
    }
}
