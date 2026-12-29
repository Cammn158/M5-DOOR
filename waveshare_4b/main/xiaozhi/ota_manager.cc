#include "ota_manager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "device_identity.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "nvs.h"

#if __has_include("esp_flash.h")
#include "esp_flash.h"
#else
typedef struct esp_flash_t esp_flash_t;
extern "C" esp_err_t esp_flash_get_size(esp_flash_t* chip, uint32_t* out_size);
#endif

namespace {

constexpr const char* TAG = "ota_mgr";
constexpr const char* DEFAULT_OTA_BASE = "https://aclab-3.tail700392.ts.net";
constexpr const char* NVS_NS_OTA = "xz_ota";
constexpr const char* NVS_KEY_CLIENT_ID = "client_id";
constexpr const char* NVS_KEY_DEVICE_ID = "device_id";
constexpr size_t UUID_STR_LEN = 36;
constexpr size_t MAX_OTA_RESP_BYTES = 4096;

struct HttpRespBuf {
    char* data;
    size_t len;
    size_t cap;
};

esp_err_t http_event_cb(esp_http_client_event_t* evt) {
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->user_data != nullptr && evt->data_len > 0) {
        auto* buf = static_cast<HttpRespBuf*>(evt->user_data);
        size_t avail = (buf->cap > buf->len + 1) ? (buf->cap - buf->len - 1) : 0;
        size_t copy_len = (evt->data_len < (int)avail) ? (size_t)evt->data_len : avail;
        if (copy_len > 0) {
            memcpy(buf->data + buf->len, evt->data, copy_len);
            buf->len += copy_len;
            buf->data[buf->len] = '\0';
        }
    }
    return ESP_OK;
}

bool url_has_explicit_path(const char* url) {
    const char* scheme = strstr(url, "://");
    const char* host_start = scheme ? (scheme + 3) : url;
    const char* slash = strchr(host_start, '/');
    return slash != nullptr && slash[1] != '\0';
}

void build_ota_candidate_url(const char* raw_url, const char* suffix, char* out, size_t out_len) {
    const char* base = (raw_url && raw_url[0] != '\0') ? raw_url : DEFAULT_OTA_BASE;
    if (url_has_explicit_path(base)) {
        snprintf(out, out_len, "%s", base);
        return;
    }
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/') {
        --blen;
    }
    snprintf(out, out_len, "%.*s%s", (int)blen, base, suffix);
}

void copy_json_str(const cJSON* obj, const char* key, char* dst, size_t dst_len) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(item) && item->valuestring != nullptr) {
        snprintf(dst, dst_len, "%s", item->valuestring);
    }
}

void format_fallback_uuid(char* out, size_t len) {
    uint8_t mac[6] = {};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        snprintf(out, len, "00000000-0000-4000-8000-%02x%02x%02x%02x%02x%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        snprintf(out, len, "00000000-0000-4000-8000-000000000000");
    }
}

void generate_uuid_v4(char* out, size_t len) {
    uint8_t raw[16] = {};
    esp_fill_random(raw, sizeof(raw));
    raw[6] = static_cast<uint8_t>((raw[6] & 0x0F) | 0x40);
    raw[8] = static_cast<uint8_t>((raw[8] & 0x3F) | 0x80);
    snprintf(out, len,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             raw[0], raw[1], raw[2], raw[3],
             raw[4], raw[5],
             raw[6], raw[7],
             raw[8], raw[9],
             raw[10], raw[11], raw[12], raw[13], raw[14], raw[15]);
}

esp_err_t perform_ota_request(const char* url,
                              const char* device_id,
                              const char* client_id,
                              const char* body,
                              char* resp_buf,
                              size_t resp_cap,
                              int* out_status) {
    HttpRespBuf rx = {resp_buf, 0, resp_cap};
    resp_buf[0] = '\0';

    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = 15000;
    cfg.event_handler = http_event_cb;
    cfg.user_data = &rx;
    if (strncmp(url, "https://", 8) == 0) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        return ESP_FAIL;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Accept", "application/json");
    esp_http_client_set_header(client, "Device-Id", device_id);
    esp_http_client_set_header(client, "Client-Id", client_id);
    esp_http_client_set_header(client, "Activation-Version", "1");
    esp_http_client_set_header(client, "Accept-Language", "vi-VN");
    esp_http_client_set_header(client, "User-Agent", DEVICE_USER_AGENT);
    esp_http_client_set_post_field(client, body, (int)strlen(body));

    esp_err_t err = esp_http_client_perform(client);
    *out_status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    return err;
}

}  // namespace

extern "C" void ota_get_device_id(char* out_mac, size_t len) {
    if (out_mac == nullptr || len == 0) {
        return;
    }
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS_OTA, NVS_READONLY, &h) == ESP_OK) {
        size_t size = len;
        const esp_err_t err = nvs_get_str(h, NVS_KEY_DEVICE_ID, out_mac, &size);
        nvs_close(h);
        if (err == ESP_OK && size == sizeof("02:00:00:00:00:00")) {
            return;  // taken over from an earlier firmware, so that the server still knows the device
        }
    }
    uint8_t mac[6] = {};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        snprintf(out_mac, len, "02:00:00:00:00:00");
        return;
    }
    // Use locally-administered MAC bit for Xiaozhi Device-Id so panel gets a fresh binding
    mac[0] = static_cast<uint8_t>((mac[0] | 0x02U) & ~0x01U);
    snprintf(out_mac, len, "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

extern "C" void ota_get_client_id(char* out_uuid, size_t len) {
    if (out_uuid == nullptr || len == 0) {
        return;
    }

    nvs_handle_t h = 0;
    char buf[40] = {};
    if (nvs_open(NVS_NS_OTA, NVS_READONLY, &h) == ESP_OK) {
        size_t sz = sizeof(buf);
        esp_err_t err = nvs_get_str(h, NVS_KEY_CLIENT_ID, buf, &sz);
        nvs_close(h);
        if (err == ESP_OK && strlen(buf) == UUID_STR_LEN) {
            snprintf(out_uuid, len, "%s", buf);
            return;
        }
    }

    if (nvs_open(NVS_NS_OTA, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "NVS open '%s' failed; using fallback Client-Id", NVS_NS_OTA);
        format_fallback_uuid(out_uuid, len);
        return;
    }

    size_t sz = sizeof(buf);
    if (nvs_get_str(h, NVS_KEY_CLIENT_ID, buf, &sz) == ESP_OK && strlen(buf) == UUID_STR_LEN) {
        nvs_close(h);
        snprintf(out_uuid, len, "%s", buf);
        return;
    }

    generate_uuid_v4(buf, sizeof(buf));
    esp_err_t werr = nvs_set_str(h, NVS_KEY_CLIENT_ID, buf);
    if (werr == ESP_OK) {
        werr = nvs_commit(h);
    }
    nvs_close(h);
    if (werr != ESP_OK) {
        ESP_LOGW(TAG, "NVS save '%s' failed (%s); using fallback Client-Id",
                 NVS_KEY_CLIENT_ID, esp_err_to_name(werr));
        format_fallback_uuid(out_uuid, len);
        return;
    }

    ESP_LOGI(TAG, "Generated and persisted Client-Id: %s", buf);
    snprintf(out_uuid, len, "%s", buf);
}

extern "C" esp_err_t ota_parse_response_json(const char* json_str, XiaozhiOtaInfo* out_info) {
    if (json_str == nullptr || out_info == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out_info, 0, sizeof(*out_info));

    cJSON* root = cJSON_Parse(json_str);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }

    const cJSON* ws = cJSON_GetObjectItemCaseSensitive(root, "websocket");
    if (cJSON_IsObject(ws)) {
        copy_json_str(ws, "url", out_info->ws_url, sizeof(out_info->ws_url));
        copy_json_str(ws, "token", out_info->ws_token, sizeof(out_info->ws_token));
        out_info->has_websocket = (out_info->ws_url[0] != '\0');
    }

    const cJSON* mqtt = cJSON_GetObjectItemCaseSensitive(root, "mqtt");
    if (cJSON_IsObject(mqtt)) {
        copy_json_str(mqtt, "endpoint", out_info->mqtt_endpoint, sizeof(out_info->mqtt_endpoint));
        copy_json_str(mqtt, "client_id", out_info->mqtt_client_id, sizeof(out_info->mqtt_client_id));
        out_info->has_mqtt = (out_info->mqtt_endpoint[0] != '\0');
    }

    const cJSON* act = cJSON_GetObjectItemCaseSensitive(root, "activation");
    if (cJSON_IsObject(act)) {
        const cJSON* code = cJSON_GetObjectItemCaseSensitive(act, "code");
        if (cJSON_IsString(code) && code->valuestring != nullptr) {
            snprintf(out_info->activation_code, sizeof(out_info->activation_code), "%s", code->valuestring);
        } else if (cJSON_IsNumber(code)) {
            snprintf(out_info->activation_code, sizeof(out_info->activation_code), "%lld",
                     (long long)code->valuedouble);
        }
        copy_json_str(act, "message", out_info->activation_message, sizeof(out_info->activation_message));
        out_info->has_activation = (out_info->activation_code[0] != '\0');
    }

    const cJSON* st = cJSON_GetObjectItemCaseSensitive(root, "server_time");
    if (cJSON_IsObject(st)) {
        const cJSON* ts = cJSON_GetObjectItemCaseSensitive(st, "timestamp");
        if (cJSON_IsNumber(ts)) {
            out_info->server_time_ms = (int64_t)ts->valuedouble;
        }
    }

    cJSON_Delete(root);
    return (out_info->has_websocket || out_info->has_mqtt || out_info->has_activation)
               ? ESP_OK
               : ESP_ERR_NOT_FOUND;
}

extern "C" esp_err_t ota_fetch_metadata(const char* ota_url,
                                        const char* device_id,
                                        const char* client_id,
                                        XiaozhiOtaInfo* out_info) {
    if (out_info == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out_info, 0, sizeof(*out_info));

    char mac_buf[24] = {};
    if (device_id == nullptr || device_id[0] == '\0') {
        ota_get_device_id(mac_buf, sizeof(mac_buf));
        device_id = mac_buf;
    }

    char uuid_buf[40] = {};
    if (client_id == nullptr || client_id[0] == '\0') {
        ota_get_client_id(uuid_buf, sizeof(uuid_buf));
        client_id = uuid_buf;
    }

    uint32_t flash_size = 0;
    if (esp_flash_get_size(nullptr, &flash_size) != ESP_OK) {
        flash_size = 0;
    }

    cJSON* req = cJSON_CreateObject();
    cJSON_AddNumberToObject(req, "version", 2);
    cJSON_AddStringToObject(req, "language", "vi-VN");
    cJSON_AddNumberToObject(req, "flash_size", flash_size);
    cJSON_AddStringToObject(req, "chip_model_name", DEVICE_CHIP);
    cJSON_AddStringToObject(req, "mac_address", device_id);
    cJSON_AddStringToObject(req, "uuid", client_id);
    cJSON* app = cJSON_CreateObject();
    cJSON_AddStringToObject(app, "name", DEVICE_APP);
    cJSON_AddStringToObject(app, "version", "2.0.0");
    cJSON_AddItemToObject(req, "application", app);
    cJSON* board = cJSON_CreateObject();
    cJSON_AddStringToObject(board, "type", DEVICE_BOARD);
    cJSON_AddStringToObject(board, "name", DEVICE_BOARD);
    cJSON_AddStringToObject(board, "mac", device_id);
    cJSON_AddItemToObject(req, "board", board);
    char* body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (body == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    char* resp_buf = static_cast<char*>(calloc(1, MAX_OTA_RESP_BYTES));
    if (resp_buf == nullptr) {
        cJSON_free(body);
        return ESP_ERR_NO_MEM;
    }

    const char* suffixes[] = {"/xiaozhi/ota/", "/ota"};
    esp_err_t final_err = ESP_FAIL;
    for (size_t i = 0; i < (url_has_explicit_path(ota_url ? ota_url : DEFAULT_OTA_BASE) ? 1 : 2); ++i) {
        char url_buf[224] = {};
        build_ota_candidate_url(ota_url, suffixes[i], url_buf, sizeof(url_buf));
        int status = 0;
        esp_err_t err = perform_ota_request(url_buf, device_id, client_id, body, resp_buf, MAX_OTA_RESP_BYTES, &status);
        if (err == ESP_OK && status >= 200 && status < 300) {
            final_err = ota_parse_response_json(resp_buf, out_info);
            ESP_LOGI(TAG, "OTA fetch %s -> HTTP %d, ws=%d, act=%d",
                     url_buf, status, out_info->has_websocket ? 1 : 0, out_info->has_activation ? 1 : 0);
            break;
        }
        ESP_LOGW(TAG, "OTA attempt %s failed (err=%d, status=%d)", url_buf, (int)err, status);
        final_err = (err != ESP_OK) ? err : ESP_FAIL;
    }

    free(resp_buf);
    cJSON_free(body);
    return final_err;
}
