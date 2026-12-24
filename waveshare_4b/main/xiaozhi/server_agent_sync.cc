#include "server_agent_sync.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"

namespace {

constexpr const char* TAG = "xz_agent_sync";
constexpr const char* DEFAULT_MANAGER_URL = "https://aclab-3.tail700392.ts.net";

bool has_custom_path(const char* url) {
    const char* scheme = strstr(url, "://");
    const char* host = scheme ? (scheme + 3) : url;
    const char* slash = strchr(host, '/');
    return slash != nullptr && slash[1] != '\0';
}

esp_err_t send_agent_update(const char* url,
                            esp_http_client_method_t method,
                            const char* token,
                            const char* payload,
                            int* out_status) {
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.method = method;
    cfg.timeout_ms = 8000;
    if (strncmp(url, "https://", 8) == 0) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        return ESP_FAIL;
    }

    char auth_hdr[192] = {};
    snprintf(auth_hdr, sizeof(auth_hdr), "Bearer %s", token);
    esp_http_client_set_header(client, "Authorization", auth_hdr);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Accept", "application/json");
    esp_http_client_set_post_field(client, payload, (int)strlen(payload));

    esp_err_t err = esp_http_client_perform(client);
    *out_status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    return err;
}

}  // namespace

esp_err_t server_agent_build_url(const char* manager_url,
                                 const char* agent_id,
                                 const char* path_prefix,
                                 char* out_url,
                                 size_t out_len) {
    if (agent_id == nullptr || agent_id[0] == '\0' || out_url == nullptr || out_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    const char* base = (manager_url && manager_url[0] != '\0') ? manager_url : DEFAULT_MANAGER_URL;
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/') {
        --blen;
    }

    if (has_custom_path(base)) {
        snprintf(out_url, out_len, "%.*s/%s", (int)blen, base, agent_id);
    } else {
        const char* prefix = (path_prefix && path_prefix[0] != '\0') ? path_prefix : "/xiaozhi/agent";
        snprintf(out_url, out_len, "%.*s%s/%s", (int)blen, base, prefix, agent_id);
    }
    return ESP_OK;
}

esp_err_t server_agent_build_payload(const char* voice_id,
                                     const char* system_prompt,
                                     char* out_json,
                                     size_t out_len) {
    if (out_json == nullptr || out_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON* obj = cJSON_CreateObject();
    if (obj == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    if (voice_id != nullptr && voice_id[0] != '\0') {
        cJSON_AddStringToObject(obj, "ttsVoiceId", voice_id);
        cJSON_AddStringToObject(obj, "voiceId", voice_id);
        cJSON_AddStringToObject(obj, "voice_id", voice_id);
    }
    if (system_prompt != nullptr && system_prompt[0] != '\0') {
        cJSON_AddStringToObject(obj, "systemPrompt", system_prompt);
        cJSON_AddStringToObject(obj, "system_prompt", system_prompt);
    }
    char* printed = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (printed == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    if (strlen(printed) >= out_len) {
        cJSON_free(printed);
        return ESP_ERR_INVALID_SIZE;
    }
    snprintf(out_json, out_len, "%s", printed);
    cJSON_free(printed);
    return ESP_OK;
}

esp_err_t xiaozhi_sync_agent_settings(const char* manager_url,
                                      const char* token,
                                      const char* agent_id,
                                      const char* voice_id,
                                      const char* system_prompt) {
    if (token == nullptr || token[0] == '\0' || agent_id == nullptr || agent_id[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if ((voice_id == nullptr || voice_id[0] == '\0') &&
        (system_prompt == nullptr || system_prompt[0] == '\0')) {
        return ESP_ERR_INVALID_ARG;
    }

    char payload[1024] = {};
    esp_err_t err = server_agent_build_payload(voice_id, system_prompt, payload, sizeof(payload));
    if (err != ESP_OK) {
        return err;
    }

    const char* prefixes[] = {"/xiaozhi/agent", "/agent"};
    const esp_http_client_method_t methods[] = {HTTP_METHOD_PUT, HTTP_METHOD_PATCH};

    esp_err_t last_err = ESP_FAIL;
    for (size_t p = 0; p < (has_custom_path(manager_url ? manager_url : DEFAULT_MANAGER_URL) ? 1 : 2); ++p) {
        char url[256] = {};
        if (server_agent_build_url(manager_url, agent_id, prefixes[p], url, sizeof(url)) != ESP_OK) {
            return ESP_ERR_INVALID_ARG;
        }
        for (size_t m = 0; m < 2; ++m) {
            int status = 0;
            last_err = send_agent_update(url, methods[m], token, payload, &status);
            if (last_err == ESP_OK && status >= 200 && status < 300) {
                ESP_LOGI(TAG, "Agent %s synced via %s (HTTP %d)", agent_id, url, status);
                return ESP_OK;
            }
            ESP_LOGW(TAG, "Sync %s method=%d failed (err=%d, status=%d)",
                     url, (int)methods[m], (int)last_err, status);
            if (status == 401 || status == 403) {
                return ESP_ERR_INVALID_RESPONSE;
            }
            if (status != 404 && status != 405) {
                break;
            }
        }
    }

    return (last_err != ESP_OK) ? last_err : ESP_FAIL;
}
