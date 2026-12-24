#pragma once

#include <stddef.h>

#include "esp_err.h"
#include "xiaozhi_bridge.h"

esp_err_t server_agent_build_url(const char* manager_url,
                                 const char* agent_id,
                                 const char* path_prefix,
                                 char* out_url,
                                 size_t out_len);

esp_err_t server_agent_build_payload(const char* voice_id,
                                     const char* system_prompt,
                                     char* out_json,
                                     size_t out_len);
