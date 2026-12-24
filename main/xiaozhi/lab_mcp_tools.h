#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "xiaozhi_bridge.h"

#ifdef __cplusplus
extern "C" {
#endif

void lab_mcp_set_callbacks(const XiaozhiReadOnlyCallbacks* cbs);
size_t lab_mcp_tool_count(void);
const char* lab_mcp_tool_name(size_t index);

// Processes a JSON-RPC 2.0 MCP request payload and writes the JSON-RPC 2.0
// response into out_json. Returns true if a response should be sent back
// (false for notifications such as notifications/initialized).
bool lab_mcp_handle_rpc(const char* rpc_json, char* out_json, size_t out_len);

#ifdef __cplusplus
}
#endif
