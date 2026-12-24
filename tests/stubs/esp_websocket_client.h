#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef const char* esp_event_base_t;
typedef void (*esp_event_handler_t)(void* handler_args, esp_event_base_t base, int32_t event_id, void* event_data);

enum {
    WEBSOCKET_EVENT_ANY = -1,
    WEBSOCKET_EVENT_ERROR = 0,
    WEBSOCKET_EVENT_CONNECTED = 1,
    WEBSOCKET_EVENT_DISCONNECTED = 2,
    WEBSOCKET_EVENT_DATA = 3,
    WEBSOCKET_EVENT_CLOSED = 4,
};

typedef struct {
    const char* data_ptr;
    int data_len;
    uint8_t op_code;
    int payload_offset;
    int payload_len;
    bool fin;
} esp_websocket_event_data_t;

typedef struct {
    const char* uri;
    const char* headers;
    int task_stack;
    int reconnect_timeout_ms;
    int network_timeout_ms;
    esp_err_t (*crt_bundle_attach)(void* conf);
} esp_websocket_client_config_t;

typedef struct esp_websocket_client* esp_websocket_client_handle_t;

esp_websocket_client_handle_t esp_websocket_client_init(const esp_websocket_client_config_t* config);
esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t client,
                                        int32_t event,
                                        esp_event_handler_t event_handler,
                                        void* event_handler_arg);
esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t client);
esp_err_t esp_websocket_client_stop(esp_websocket_client_handle_t client);
esp_err_t esp_websocket_client_destroy(esp_websocket_client_handle_t client);
bool esp_websocket_client_is_connected(esp_websocket_client_handle_t client);
int esp_websocket_client_send_text(esp_websocket_client_handle_t client, const char* data, int len, TickType_t timeout);
int esp_websocket_client_send_bin(esp_websocket_client_handle_t client, const char* data, int len, TickType_t timeout);

#ifdef __cplusplus
}
#endif
