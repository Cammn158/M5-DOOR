#pragma once
#include <string>

#include "contracts/door_service.h"
bool nuc_hub_is_enabled();
bool nuc_hub_intercom_is_active();
int nuc_hub_request(const char* path, const char* json_body, int timeout_ms, std::string* resp, size_t resp_limit);
