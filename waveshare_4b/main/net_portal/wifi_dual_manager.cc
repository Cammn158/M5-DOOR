#include "wifi_dual_manager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "board_hal.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lab_now.h"
#include "lwip/ip4_addr.h"

namespace {

constexpr const char* TAG = "wifi_dual";
constexpr uint8_t AP_MAX_CONN = 4;
constexpr uint8_t AP_CHANNEL = LAB_NOW_CHANNEL;  // ESP-NOW devices stay reachable without the router
constexpr int STA_FALLBACK_RETRIES = 3;
// 18.0 dBm (72 * 0.25 dBm): improves 2.4 GHz uplink margin while staying below 20 dBm USB peak droop
constexpr int8_t STA_MAX_TX_POWER_QDBM = 72;

SemaphoreHandle_t s_mutex = nullptr;
SemaphoreHandle_t s_sntp_sem = nullptr;
esp_netif_t* s_ap_netif = nullptr;
esp_netif_t* s_sta_netif = nullptr;
esp_timer_handle_t s_reconnect_timer = nullptr;

WifiConfig s_cfg = {};
bool s_initialized = false;
bool s_sta_connected = false;
bool s_ap_active = false;
bool s_sntp_started = false;
int s_sta_retry_count = 0;
int s_auth_threshold_fails = 0;
bool s_open_fallback_active = false;

char s_sta_ip[16] = "";
char s_ap_ip[16] = "192.168.4.1";

void copy_str(char* dst, size_t dst_size, const char* src) {
    if (!dst || dst_size == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strnlen(src, dst_size - 1);
    if (len > 0) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
}

void sntp_sync_cb(struct timeval* tv) {
    if (tv != nullptr) {
        time_t now = tv->tv_sec;
        struct tm tm_local = {};
        localtime_r(&now, &tm_local);
        esp_err_t err = board_rtc_set(&tm_local);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "SNTP synced -> BM8563 RTC updated (%04d-%02d-%02d %02d:%02d:%02d)",
                     tm_local.tm_year + 1900, tm_local.tm_mon + 1, tm_local.tm_mday,
                     tm_local.tm_hour, tm_local.tm_min, tm_local.tm_sec);
        } else {
            ESP_LOGW(TAG, "SNTP synced but board_rtc_set failed: %s", esp_err_to_name(err));
        }
    }
    if (s_sntp_sem != nullptr) {
        xSemaphoreGive(s_sntp_sem);
    }
}

void start_sntp_locked(void) {
    setenv("TZ", "ICT-7", 1);
    tzset();
    if (!s_sntp_started) {
        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, "time.google.com");
        esp_sntp_setservername(1, "time.cloudflare.com");
        esp_sntp_setservername(2, "pool.ntp.org");
        esp_sntp_set_time_sync_notification_cb(sntp_sync_cb);
        esp_sntp_init();
        s_sntp_started = true;
    } else if (!esp_sntp_restart()) {
        esp_sntp_init();
    }
}

void ensure_sta_backup_dns(void) {
    if (!s_sta_netif) {
        return;
    }
    esp_netif_dns_info_t google_dns = {};
    google_dns.ip.type = ESP_IPADDR_TYPE_V4;
    IP4_ADDR(&google_dns.ip.u_addr.ip4, 8, 8, 8, 8);

    esp_netif_dns_info_t main_dns = {};
    if (esp_netif_get_dns_info(s_sta_netif, ESP_NETIF_DNS_MAIN, &main_dns) != ESP_OK ||
        main_dns.ip.u_addr.ip4.addr == 0) {
        esp_netif_set_dns_info(s_sta_netif, ESP_NETIF_DNS_MAIN, &google_dns);
    }

    esp_netif_dns_info_t backup = {};
    if (esp_netif_get_dns_info(s_sta_netif, ESP_NETIF_DNS_BACKUP, &backup) != ESP_OK ||
        backup.ip.u_addr.ip4.addr == 0) {
        esp_netif_set_dns_info(s_sta_netif, ESP_NETIF_DNS_BACKUP, &google_dns);
    }
}

void reconnect_timer_cb(void* /*arg*/) {
    if (!s_initialized) {
        return;
    }
    if (s_cfg.sta_enabled && s_cfg.sta_ssid[0] != '\0' && !s_sta_connected) {
        ESP_LOGI(TAG, "Attempting STA reconnect to '%s'", s_cfg.sta_ssid);
        esp_wifi_connect();
    }
}

void configure_ap_netif_ip(void) {
    if (!s_ap_netif) {
        return;
    }
    esp_netif_ip_info_t ip_info = {};
    IP4_ADDR(&ip_info.ip, 192, 168, 4, 1);
    IP4_ADDR(&ip_info.gw, 192, 168, 4, 1);
    IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);
    esp_netif_dhcps_stop(s_ap_netif);
    esp_netif_set_ip_info(s_ap_netif, &ip_info);

    // Ensure SoftAP advertises itself (192.168.4.1) as DNS and RFC 8910 Captive Portal URI
    // so iOS 14+ and Android 11+ pop up the door portal immediately even when 4G/5G is on.
    esp_netif_dns_info_t ap_dns = {};
    ap_dns.ip.type = ESP_IPADDR_TYPE_V4;
    ap_dns.ip.u_addr.ip4 = ip_info.ip;
    esp_netif_set_dns_info(s_ap_netif, ESP_NETIF_DNS_MAIN, &ap_dns);

    uint8_t offer_dns = 1;  // OFFER_DNS
    esp_err_t opt_dns = esp_netif_dhcps_option(
        s_ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer_dns, sizeof(offer_dns));

    // Do NOT advertise an http:// RFC 8910 Option 114 URI: iOS 14+ & Android 11+ require https://
    // for Option 114 and reject http:// URIs. Standard DNS hijack + HTTP probe endpoints work cleanly.
    esp_err_t st_err = esp_netif_dhcps_start(s_ap_netif);
    ESP_LOGI(TAG, "SoftAP DHCP configured: dns=%s start=%s",
             esp_err_to_name(opt_dns), esp_err_to_name(st_err));
    copy_str(s_ap_ip, sizeof(s_ap_ip), "192.168.4.1");
}

esp_err_t apply_wifi_config_locked(const WifiConfig* cfg) {
    if (cfg) {
        memcpy(&s_cfg, cfg, sizeof(WifiConfig));
    }

    if (s_cfg.ap_ssid[0] == '\0') {
        copy_str(s_cfg.ap_ssid, sizeof(s_cfg.ap_ssid), DEFAULT_AP_SETUP_SSID);
        if (s_cfg.ap_pass[0] == '\0') {  // the saved hotspot password, never an open hotspot
            WifiConfig saved = {};
            door_get_wifi_config(&saved);
            copy_str(s_cfg.ap_pass, sizeof(s_cfg.ap_pass), saved.ap_pass);
        }
    }

    bool want_sta = (s_cfg.sta_enabled && s_cfg.sta_ssid[0] != '\0');
    bool want_ap = true;
    if (s_cfg.ap_mode == 1 && want_sta && s_sta_connected) {
        want_ap = false;
    } else if (s_cfg.ap_mode == 2 && want_sta && s_sta_connected) {
        want_ap = false;
    }

    wifi_mode_t mode = WIFI_MODE_APSTA;
    if (want_ap && want_sta) {
        mode = WIFI_MODE_APSTA;
    } else if (want_ap && !want_sta) {
        // Keep APSTA so wifi_dual_scan() works seamlessly without mode switching
        mode = WIFI_MODE_APSTA;
    } else if (!want_ap && want_sta) {
        mode = WIFI_MODE_STA;
    }

    esp_err_t err = esp_wifi_set_mode(mode);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_mode failed: %s", esp_err_to_name(err));
        return err;
    }

    s_ap_active = want_ap;
    if (want_ap) {
        wifi_config_t ap_cfg = {};
        size_t ssid_len = strnlen(s_cfg.ap_ssid, sizeof(ap_cfg.ap.ssid));
        memcpy(ap_cfg.ap.ssid, s_cfg.ap_ssid, ssid_len);
        ap_cfg.ap.ssid_len = static_cast<uint8_t>(ssid_len);
        ap_cfg.ap.channel = AP_CHANNEL;
        ap_cfg.ap.max_connection = AP_MAX_CONN;

        size_t pass_len = strnlen(s_cfg.ap_pass, sizeof(ap_cfg.ap.password));
        if (pass_len >= 8) {
            memcpy(ap_cfg.ap.password, s_cfg.ap_pass, pass_len);
            ap_cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
        } else {
            ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
        }
        err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_set_config(AP) failed: %s", esp_err_to_name(err));
            return err;
        }
        configure_ap_netif_ip();
    }

    if (want_sta) {
        wifi_config_t sta_cfg = {};
        size_t sta_ssid_len = strnlen(s_cfg.sta_ssid, sizeof(sta_cfg.sta.ssid));
        memcpy(sta_cfg.sta.ssid, s_cfg.sta_ssid, sta_ssid_len);
        const bool use_pass = (s_cfg.sta_pass[0] != '\0') && !s_open_fallback_active;
        if (use_pass) {
            size_t sta_pass_len = strnlen(s_cfg.sta_pass, sizeof(sta_cfg.sta.password));
            memcpy(sta_cfg.sta.password, s_cfg.sta_pass, sta_pass_len);
            // WIFI_AUTH_WPA_PSK accepts WPA, WPA2, WPA/WPA2, WPA2/WPA3, and WPA3 routers
            sta_cfg.sta.threshold.authmode = WIFI_AUTH_WPA_PSK;
        } else {
            sta_cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
        }
        sta_cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        sta_cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
        sta_cfg.sta.pmf_cfg.capable = true;
        sta_cfg.sta.pmf_cfg.required = false;

        err = esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_set_config(STA) failed: %s", esp_err_to_name(err));
            return err;
        }
    } else {
        s_sta_connected = false;
        s_sta_ip[0] = '\0';
        esp_wifi_disconnect();
    }

    return ESP_OK;
}

void wifi_event_handler(void* /*arg*/, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    if (event_base == WIFI_EVENT) {
        switch (event_id) {
            case WIFI_EVENT_STA_START:
                esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
                esp_wifi_set_max_tx_power(STA_MAX_TX_POWER_QDBM);
                if (s_cfg.sta_enabled && s_cfg.sta_ssid[0] != '\0') {
                    esp_wifi_connect();
                }
                break;

            case WIFI_EVENT_STA_DISCONNECTED: {
                auto* dis = static_cast<wifi_event_sta_disconnected_t*>(event_data);
                const unsigned reason = dis ? static_cast<unsigned>(dis->reason) : 0u;
                s_sta_connected = false;
                s_sta_ip[0] = '\0';
                s_sta_retry_count++;
                ESP_LOGW(TAG, "STA disconnected (reason=%u, retry=%d)", reason, s_sta_retry_count);

                // Reason 210 (WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD):
                // AP with matching SSID exists but is OPEN while a stale password was saved in NVS.
                if (reason == 210u && s_cfg.sta_pass[0] != '\0' && !s_open_fallback_active) {
                    s_auth_threshold_fails++;
                    if (s_auth_threshold_fails >= 2) {
                        ESP_LOGW(TAG,
                                 "AP '%s' failed authmode threshold %d times (likely Open Wi-Fi with stale password) -> retrying as OPEN",
                                 s_cfg.sta_ssid, s_auth_threshold_fails);
                        if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
                            s_open_fallback_active = true;
                            apply_wifi_config_locked(nullptr);
                            xSemaphoreGive(s_mutex);
                        }
                    }
                } else if (reason != 210u) {
                    s_auth_threshold_fails = 0;
                }

                if (s_cfg.ap_mode == 2 && !s_ap_active && s_sta_retry_count >= STA_FALLBACK_RETRIES) {
                    ESP_LOGW(TAG, "STA disconnected %d times -> enabling OfflineFallback AP", s_sta_retry_count);
                    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
                        esp_wifi_set_mode(WIFI_MODE_APSTA);
                        s_ap_active = true;
                        configure_ap_netif_ip();
                        xSemaphoreGive(s_mutex);
                    }
                }

                if (s_cfg.sta_enabled && s_cfg.sta_ssid[0] != '\0' && s_reconnect_timer != nullptr) {
                    uint64_t delay_us = (s_sta_retry_count < 5) ? 5000000ULL : 15000000ULL;
                    esp_timer_stop(s_reconnect_timer);
                    esp_timer_start_once(s_reconnect_timer, delay_us);
                }
                break;
            }

            case WIFI_EVENT_AP_START:
                s_ap_active = true;
                // Disable modem power-save while SoftAP is running so phones never miss DHCP/DNS/HTTP
                esp_wifi_set_ps(WIFI_PS_NONE);
                // Keep SoftAP on HT20 to prevent ap:<ch,2> 40 MHz vs sta:<ch,0> 20 MHz interference
                esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);
                ESP_LOGI(TAG, "SoftAP started: SSID='%s' IP=%s (PS=NONE, BW20)", s_cfg.ap_ssid, s_ap_ip);
                break;

            case WIFI_EVENT_AP_STOP:
                s_ap_active = false;
                ESP_LOGI(TAG, "SoftAP stopped");
                break;

            case WIFI_EVENT_AP_STACONNECTED:
                ESP_LOGI(TAG, "SoftAP client connected");
                break;

            case WIFI_EVENT_AP_STADISCONNECTED:
                ESP_LOGI(TAG, "SoftAP client disconnected");
                break;

            default:
                break;
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_AP_STAIPASSIGNED) {
        auto* event = static_cast<ip_event_ap_staipassigned_t*>(event_data);
        ESP_LOGI(TAG, "SoftAP assigned client IP: " IPSTR, IP2STR(&event->ip));
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        auto* event = static_cast<ip_event_got_ip_t*>(event_data);
        snprintf(s_sta_ip, sizeof(s_sta_ip), IPSTR, IP2STR(&event->ip_info.ip));
        s_sta_connected = true;
        s_sta_retry_count = 0;
        s_auth_threshold_fails = 0;
        ensure_sta_backup_dns();
        esp_netif_dns_info_t dns0 = {};
        esp_netif_dns_info_t dns1 = {};
        if (s_sta_netif) {
            esp_netif_get_dns_info(s_sta_netif, ESP_NETIF_DNS_MAIN, &dns0);
            esp_netif_get_dns_info(s_sta_netif, ESP_NETIF_DNS_BACKUP, &dns1);
        }
        ESP_LOGI(TAG, "STA got IP: %s gw=" IPSTR " mask=" IPSTR " dns=" IPSTR "," IPSTR,
                 s_sta_ip,
                 IP2STR(&event->ip_info.gw),
                 IP2STR(&event->ip_info.netmask),
                 IP2STR(&dns0.ip.u_addr.ip4),
                 IP2STR(&dns1.ip.u_addr.ip4));
        start_sntp_locked();
        // Always disable modem power-save in STA mode for low-latency NUC Hub & Xiaozhi audio
        esp_wifi_set_ps(WIFI_PS_NONE);
        esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
        esp_wifi_set_max_tx_power(STA_MAX_TX_POWER_QDBM);

        if ((s_cfg.ap_mode == 1 || s_cfg.ap_mode == 2) && s_ap_active) {
            ESP_LOGI(TAG, "ap_mode=%u and STA connected -> disabling SoftAP", s_cfg.ap_mode);
            if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
                esp_wifi_set_mode(WIFI_MODE_STA);
                esp_wifi_set_ps(WIFI_PS_NONE);
                esp_wifi_set_max_tx_power(STA_MAX_TX_POWER_QDBM);
                s_ap_active = false;
                xSemaphoreGive(s_mutex);
            }
        }

        wifi_ap_record_t ap = {};
        wifi_mode_t cur_mode = WIFI_MODE_NULL;
        int8_t tx_pwr = 0;
        esp_wifi_get_mode(&cur_mode);
        esp_wifi_get_max_tx_power(&tx_pwr);
        int rssi = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? static_cast<int>(ap.rssi) : 0;
        ESP_LOGI(TAG, "STA RF state: mode=%d ap_mode=%u ch=%u rssi=%d tx_pwr=%.2fdBm",
                 static_cast<int>(cur_mode), s_cfg.ap_mode,
                 static_cast<unsigned>(ap.primary), rssi, tx_pwr * 0.25f);
    }
}

}  // namespace

esp_err_t wifi_dual_init(const WifiConfig* cfg) {
    if (s_initialized) {
        return wifi_dual_apply_config(cfg);
    }

    s_mutex = xSemaphoreCreateMutex();
    s_sntp_sem = xSemaphoreCreateBinary();
    if (!s_mutex || !s_sntp_sem) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    s_ap_netif = esp_netif_create_default_wifi_ap();
    s_sta_netif = esp_netif_create_default_wifi_sta();
    if (!s_ap_netif || !s_sta_netif) {
        return ESP_FAIL;
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        return err;
    }
    esp_wifi_set_storage(WIFI_STORAGE_RAM);

    err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, nullptr);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, nullptr);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_event_handler_register(IP_EVENT, IP_EVENT_AP_STAIPASSIGNED, &wifi_event_handler, nullptr);
    if (err != ESP_OK) {
        return err;
    }

    esp_timer_create_args_t timer_args = {};
    timer_args.callback = &reconnect_timer_cb;
    timer_args.name = "wifi_reconn";
    err = esp_timer_create(&timer_args, &s_reconnect_timer);
    if (err != ESP_OK) {
        return err;
    }

    setenv("TZ", "ICT-7", 1);
    tzset();

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    err = apply_wifi_config_locked(cfg);
    xSemaphoreGive(s_mutex);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_wifi_start();
    if (err != ESP_OK) {
        return err;
    }
    esp_wifi_set_max_tx_power(STA_MAX_TX_POWER_QDBM);

    s_initialized = true;
    return ESP_OK;
}

esp_err_t wifi_dual_apply_config(const WifiConfig* cfg) {
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized) {
        return wifi_dual_init(cfg);
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_sta_retry_count = 0;
    s_auth_threshold_fails = 0;
    s_open_fallback_active = false;
    if (s_reconnect_timer) {
        esp_timer_stop(s_reconnect_timer);
    }
    // Disconnect BEFORE esp_wifi_set_config(STA) so ESP-IDF doesn't reject with ESP_ERR_WIFI_STATE ("sta is connecting")
    esp_wifi_disconnect();
    esp_err_t err = apply_wifi_config_locked(cfg);
    if (err == ESP_OK && s_cfg.sta_enabled && s_cfg.sta_ssid[0] != '\0') {
        esp_wifi_connect();
    }
    xSemaphoreGive(s_mutex);
    return err;
}

bool wifi_dual_is_sta_connected(void) {
    return s_sta_connected;
}

bool wifi_dual_is_ap_active(void) {
    return s_ap_active;
}

void wifi_dual_get_ips(char* sta_ip, size_t sta_len, char* ap_ip, size_t ap_len) {
    if (sta_ip && sta_len > 0) {
        copy_str(sta_ip, sta_len, s_sta_connected ? s_sta_ip : "");
    }
    if (ap_ip && ap_len > 0) {
        copy_str(ap_ip, ap_len, s_ap_active ? s_ap_ip : "");
    }
}

esp_err_t wifi_dual_scan(WifiScanEntry* out_list, size_t max_items, size_t* out_count) {
    if (!out_list || max_items == 0 || !out_count) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0;
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    wifi_mode_t prev_mode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&prev_mode);
    if (prev_mode == WIFI_MODE_AP) {
        esp_wifi_set_mode(WIFI_MODE_APSTA);
    }

    wifi_scan_config_t scan_cfg = {};
    scan_cfg.show_hidden = false;
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        if (prev_mode == WIFI_MODE_AP) {
            esp_wifi_set_mode(prev_mode);
        }
        xSemaphoreGive(s_mutex);
        return err;
    }

    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    uint16_t fetch_num = (ap_num > max_items) ? static_cast<uint16_t>(max_items) : ap_num;

    if (fetch_num > 0) {
        auto* records = static_cast<wifi_ap_record_t*>(calloc(fetch_num, sizeof(wifi_ap_record_t)));
        if (!records) {
            xSemaphoreGive(s_mutex);
            return ESP_ERR_NO_MEM;
        }
        err = esp_wifi_scan_get_ap_records(&fetch_num, records);
        if (err == ESP_OK) {
            for (uint16_t i = 0; i < fetch_num; ++i) {
                copy_str(out_list[i].ssid, sizeof(out_list[i].ssid),
                         reinterpret_cast<const char*>(records[i].ssid));
                out_list[i].rssi = records[i].rssi;
                out_list[i].authmode = static_cast<uint8_t>(records[i].authmode);
            }
            *out_count = fetch_num;
        }
        free(records);
    }

    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t wifi_dual_sync_sntp_now(void) {
    if (!s_initialized || !s_sta_connected) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_sntp_sem) {
        xSemaphoreTake(s_sntp_sem, 0);  // clear any stale token
    }
    ensure_sta_backup_dns();
    start_sntp_locked();
    if (s_sntp_sem && xSemaphoreTake(s_sntp_sem, pdMS_TO_TICKS(10000)) == pdTRUE) {
        return ESP_OK;
    }
    esp_netif_dns_info_t dns = {};
    if (s_sta_netif) {
        esp_netif_get_dns_info(s_sta_netif, ESP_NETIF_DNS_MAIN, &dns);
    }
    ESP_LOGW(TAG, "SNTP sync timed out (sta_ip=%s, dns=" IPSTR ")",
             s_sta_ip, IP2STR(&dns.ip.u_addr.ip4));
    return ESP_ERR_TIMEOUT;
}
