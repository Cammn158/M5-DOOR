#include "dns_captive_server.h"

#include <stdint.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "wifi_dual_manager.h"

namespace {

constexpr const char* TAG = "dns_captive";
constexpr uint16_t DNS_PORT = 53;
constexpr size_t DNS_BUF_SIZE = 512;

TaskHandle_t s_task = nullptr;
volatile bool s_running = false;
int s_sock = -1;

// Build a minimal DNS response for the first question in buf[0..rx_len).
// Returns total response length, or 0 if packet should be ignored.
size_t build_dns_response(const uint8_t* req, size_t rx_len, uint8_t* resp, size_t resp_cap) {
    if (rx_len < 12 || resp_cap < 64) {
        return 0;
    }

    // Standard query only (QR == 0)
    if ((req[2] & 0x80) != 0) {
        return 0;
    }
    uint16_t qdcount = (static_cast<uint16_t>(req[4]) << 8) | req[5];
    if (qdcount == 0) {
        return 0;
    }

    // Walk QNAME safely
    size_t pos = 12;
    while (pos < rx_len) {
        uint8_t label_len = req[pos];
        if (label_len == 0) {
            pos += 1;
            break;
        }
        if ((label_len & 0xC0) == 0xC0) {
            // Pointer (unexpected in query, but handle safely)
            if (pos + 2 > rx_len) {
                return 0;
            }
            pos += 2;
            break;
        }
        if (label_len > 63 || pos + 1 + label_len >= rx_len) {
            return 0;
        }
        pos += 1 + label_len;
    }

    // Need 4 bytes for QTYPE + QCLASS
    if (pos + 4 > rx_len) {
        return 0;
    }
    uint16_t qtype = (static_cast<uint16_t>(req[pos]) << 8) | req[pos + 1];
    uint16_t qclass = (static_cast<uint16_t>(req[pos + 2]) << 8) | req[pos + 3];
    size_t question_end = pos + 4;

    if (question_end + 16 > resp_cap) {
        return 0;
    }

    memcpy(resp, req, question_end);
    // Header flags: QR=1, AA=1, copy RD, RA=1, RCODE=0
    resp[2] = 0x84 | (req[2] & 0x01);
    resp[3] = 0x80;
    resp[4] = 0x00;
    resp[5] = 0x01;  // QDCOUNT = 1
    resp[8] = 0x00;
    resp[9] = 0x00;  // NSCOUNT = 0
    resp[10] = 0x00;
    resp[11] = 0x00;  // ARCOUNT = 0

    // Answer A (1) or ANY (255) IN (1) queries with 192.168.4.1
    if ((qtype == 1 || qtype == 255) && qclass == 1) {
        resp[6] = 0x00;
        resp[7] = 0x01;  // ANCOUNT = 1

        size_t out = question_end;
        resp[out++] = 0xC0;
        resp[out++] = 0x0C;  // Name pointer to offset 12
        resp[out++] = 0x00;
        resp[out++] = 0x01;  // Type A
        resp[out++] = 0x00;
        resp[out++] = 0x01;  // Class IN
        resp[out++] = 0x00;
        resp[out++] = 0x00;
        resp[out++] = 0x00;
        resp[out++] = 0x3C;  // TTL = 60s
        resp[out++] = 0x00;
        resp[out++] = 0x04;  // RDLENGTH = 4
        resp[out++] = 192;
        resp[out++] = 168;
        resp[out++] = 4;
        resp[out++] = 1;
        return out;
    }

    // For AAAA / other queries, reply NOERROR with 0 answers so IPv4 A is preferred
    resp[6] = 0x00;
    resp[7] = 0x00;
    return question_end;
}

void dns_task(void* /*arg*/) {
    uint8_t rx_buf[DNS_BUF_SIZE];
    uint8_t tx_buf[DNS_BUF_SIZE];

    while (s_running) {
        struct sockaddr_in client_addr = {};
        socklen_t addr_len = sizeof(client_addr);
        int len = recvfrom(s_sock, rx_buf, sizeof(rx_buf), 0,
                           reinterpret_cast<struct sockaddr*>(&client_addr), &addr_len);
        if (len <= 0) {
            continue;
        }
        if (!wifi_dual_is_ap_active()) {
            continue;
        }

        // Only hijack queries originating from the SoftAP 192.168.4.0/24 subnet
        uint32_t src_ip = ntohl(client_addr.sin_addr.s_addr);
        if ((src_ip & 0xFFFFFF00U) != 0xC0A80400U) {
            continue;
        }

        size_t resp_len = build_dns_response(rx_buf, static_cast<size_t>(len), tx_buf, sizeof(tx_buf));
        if (resp_len > 0) {
            int sent = sendto(s_sock, tx_buf, resp_len, 0,
                              reinterpret_cast<struct sockaddr*>(&client_addr), addr_len);
            static uint32_t s_dns_hits = 0;
            const uint32_t hit = ++s_dns_hits;
            if (hit <= 25U || (hit % 10U) == 0U) {
                char qname[64] = "";
                size_t qi = 12, qo = 0;
                while (qi < static_cast<size_t>(len) && rx_buf[qi] != 0 && qo + 2 < sizeof(qname)) {
                    uint8_t ll = rx_buf[qi++];
                    if ((ll & 0xC0) != 0 || qi + ll > static_cast<size_t>(len)) break;
                    if (qo > 0 && qo + 1 < sizeof(qname)) qname[qo++] = '.';
                    for (uint8_t k = 0; k < ll && qo + 1 < sizeof(qname); ++k) {
                        qname[qo++] = static_cast<char>(rx_buf[qi++]);
                    }
                }
                qname[qo] = '\0';
                uint16_t qt = 0;
                if (qi + 3 < static_cast<size_t>(len)) {
                    qt = static_cast<uint16_t>((rx_buf[qi + 1] << 8) | rx_buf[qi + 2]);
                }
                uint16_t an = static_cast<uint16_t>((tx_buf[6] << 8) | tx_buf[7]);
                ESP_LOGI(TAG, "DNS #%lu .%u '%s' qtype=%u an=%u tx=%d/%u",
                         static_cast<unsigned long>(hit),
                         static_cast<unsigned>(src_ip & 0xFFU),
                         qname, static_cast<unsigned>(qt), static_cast<unsigned>(an),
                         sent, static_cast<unsigned>(resp_len));
            }
        }
    }

    if (s_sock >= 0) {
        close(s_sock);
        s_sock = -1;
    }
    s_task = nullptr;
    vTaskDelete(nullptr);
}

}  // namespace

esp_err_t dns_captive_start(void) {
    if (s_running) {
        return ESP_OK;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "Failed to create UDP socket");
        return ESP_FAIL;
    }

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct timeval tv = {};
    tv.tv_sec = 0;
    tv.tv_usec = 500000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in bind_addr = {};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons(DNS_PORT);

    if (bind(sock, reinterpret_cast<struct sockaddr*>(&bind_addr), sizeof(bind_addr)) < 0) {
        ESP_LOGE(TAG, "Failed to bind UDP port %u", DNS_PORT);
        close(sock);
        return ESP_FAIL;
    }

    s_sock = sock;
    s_running = true;
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        dns_task, "dns_captive", 4096, nullptr, 3, &s_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        s_running = false;
        close(s_sock);
        s_sock = -1;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Captive DNS server started on UDP/%u", DNS_PORT);
    return ESP_OK;
}

void dns_captive_stop(void) {
    if (!s_running) {
        return;
    }
    s_running = false;
    for (int i = 0; i < 20 && s_task != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (s_sock >= 0) {
        close(s_sock);
        s_sock = -1;
    }
    ESP_LOGI(TAG, "Captive DNS server stopped");
}

bool dns_captive_is_running(void) {
    return s_running;
}
