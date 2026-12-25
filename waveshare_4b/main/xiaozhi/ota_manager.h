#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char ws_url[160];
    char ws_token[128];
    char mqtt_endpoint[128];
    char mqtt_client_id[64];
    char activation_code[16];
    char activation_message[128];
    bool has_websocket;
    bool has_mqtt;
    bool has_activation;
    int64_t server_time_ms;
} XiaozhiOtaInfo;

esp_err_t ota_parse_response_json(const char* json_str, XiaozhiOtaInfo* out_info);

esp_err_t ota_fetch_metadata(const char* ota_url,
                             const char* device_id,
                             const char* client_id,
                             XiaozhiOtaInfo* out_info);

void ota_get_device_id(char* out_mac, size_t len);
void ota_get_client_id(char* out_uuid, size_t len);

#ifdef __cplusplus
}
#endif
