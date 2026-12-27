#include "wifi_connect.h"

#include <cstdio>
#include <cstring>

#include "board_config.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs.h"

namespace {

constexpr const char* TAG = "wifi_net";
constexpr const char* NVS_NS = "taiji_cfg";

wifi_status_cb_t s_cb = nullptr;
bool s_up = false;
bool s_wifi_inited = false;
char s_ssid[33] = TAIJI_DEFAULT_WIFI_SSID;
char s_pass[65] = TAIJI_DEFAULT_WIFI_PASS;
char s_target_url[160] = TAIJI_DEFAULT_TARGET_URL;

void load_nvs_cfg() {
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(s_ssid);
    nvs_get_str(h, "ssid", s_ssid, &len);
    len = sizeof(s_pass);
    nvs_get_str(h, "pass", s_pass, &len);
    len = sizeof(s_target_url);
    nvs_get_str(h, "target", s_target_url, &len);
    nvs_close(h);
}

void wifi_event_handler(void*, esp_event_base_t base, int32_t id, void* data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
        if (s_cb) s_cb(false, "Dang ket noi...");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_up = false;
        if (s_cb) s_cb(false, "Mat Wi-Fi");
        if (s_ssid[0] != '\0') esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        auto* evt = static_cast<ip_event_got_ip_t*>(data);
        char ip[24];
        std::snprintf(ip, sizeof(ip), IPSTR, IP2STR(&evt->ip_info.ip));
        s_up = true;
        ESP_LOGI(TAG, "Got IP: %s (SSID=%s)", ip, s_ssid);
        if (s_cb) s_cb(true, ip);
    }
}

void ensure_wifi_inited() {
    if (s_wifi_inited) return;
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, nullptr));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    s_wifi_inited = true;
}

esp_err_t apply_sta_and_connect() {
    if (s_ssid[0] == '\0') {
        if (s_cb) s_cb(false, "Chua cai Wi-Fi");
        return ESP_ERR_NOT_FOUND;
    }
    wifi_config_t wcfg = {};
    std::strncpy(reinterpret_cast<char*>(wcfg.sta.ssid), s_ssid, sizeof(wcfg.sta.ssid) - 1);
    std::strncpy(reinterpret_cast<char*>(wcfg.sta.password), s_pass, sizeof(wcfg.sta.password) - 1);
    wcfg.sta.threshold.authmode = (s_pass[0] == '\0') ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;

    esp_wifi_stop();
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wcfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "Connecting to Wi-Fi '%s' (%s)", s_ssid, s_pass[0] ? "PSK" : "OPEN");
    return ESP_OK;
}

}  // namespace

esp_err_t wifi_connect_init(wifi_status_cb_t cb) {
    s_cb = cb;
    load_nvs_cfg();
    ensure_wifi_inited();
    return apply_sta_and_connect();
}

esp_err_t wifi_connect_save_wifi(const char* ssid, const char* pass) {
    if (!ssid || !ssid[0]) return ESP_ERR_INVALID_ARG;
    std::strncpy(s_ssid, ssid, sizeof(s_ssid) - 1);
    s_ssid[sizeof(s_ssid) - 1] = '\0';
    if (pass) {
        std::strncpy(s_pass, pass, sizeof(s_pass) - 1);
        s_pass[sizeof(s_pass) - 1] = '\0';
    } else {
        s_pass[0] = '\0';
    }

    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        nvs_set_str(h, "ssid", s_ssid);
        nvs_set_str(h, "pass", s_pass);
        err = nvs_commit(h);
        nvs_close(h);
    }
    ensure_wifi_inited();
    apply_sta_and_connect();
    return err;
}

esp_err_t wifi_connect_save_target(const char* url) {
    if (!url) return ESP_ERR_INVALID_ARG;
    std::strncpy(s_target_url, url, sizeof(s_target_url) - 1);
    s_target_url[sizeof(s_target_url) - 1] = '\0';

    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        nvs_set_str(h, "target", s_target_url);
        err = nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "Saved target URL: '%s'", s_target_url);
    return err;
}

bool wifi_connect_is_up(void) {
    return s_up;
}

const char* wifi_connect_get_ssid(void) {
    return s_ssid;
}

const char* wifi_connect_get_target_url(void) {
    return s_target_url;
}

esp_err_t wifi_connect_trigger(const char* reason) {
    if (!s_up) return ESP_ERR_INVALID_STATE;
    if (s_target_url[0] == '\0') {
        ESP_LOGI(TAG, "Trigger (%s) — no target URL set yet", reason ? reason : "tap");
        return ESP_ERR_NOT_FOUND;
    }

    esp_http_client_config_t cfg = {};
    cfg.url = s_target_url;
    cfg.timeout_ms = 4000;
    cfg.method = HTTP_METHOD_GET;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ESP_ERR_NO_MEM;

    esp_err_t err = esp_http_client_perform(client);
    int code = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    ESP_LOGI(TAG, "Trigger (%s) -> %s (err=%s, http=%d)", reason ? reason : "tap", s_target_url, esp_err_to_name(err), code);
    return (err == ESP_OK && code >= 200 && code < 400) ? ESP_OK : ESP_FAIL;
}
