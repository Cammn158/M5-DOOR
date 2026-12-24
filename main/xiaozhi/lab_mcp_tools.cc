#include "lab_mcp_tools.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"

namespace {

XiaozhiReadOnlyCallbacks g_cbs = {};

struct ToolMeta {
    const char* name;
    const char* description;
};

constexpr ToolMeta kReadOnlyTools[] = {
    {
        "lab.get_door_schedule",
        "Read-only: get today's lab hours, Mon-Sun schedule, and lockdown state.",
    },
    {
        "lab.get_system_status",
        "Read-only: get RTC time, schedule allowance, network state, and camera status.",
    },
    {
        "lab.ring_doorbell",
        "Notify-only: ring the lab doorbell chime and show an LCD visitor alert.",
    },
};

constexpr size_t kToolCount = sizeof(kReadOnlyTools) / sizeof(kReadOnlyTools[0]);
static_assert(kToolCount == 3, "Strictly 3 read-only/notify MCP tools must be registered");

const char* day_label(int idx) {
    static const char* kDays[7] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
    return (idx >= 0 && idx < 7) ? kDays[idx] : "Day";
}

void format_hhmm(uint16_t hhmm, char* out, size_t len) {
    snprintf(out, len, "%02u:%02u", (unsigned)(hhmm / 100), (unsigned)(hhmm % 100));
}

cJSON* make_rpc_base(const cJSON* id_item) {
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "jsonrpc", "2.0");
    if (id_item != nullptr) {
        cJSON_AddItemToObject(resp, "id", cJSON_Duplicate(id_item, 1));
    } else {
        cJSON_AddNullToObject(resp, "id");
    }
    return resp;
}

cJSON* make_rpc_error(const cJSON* id_item, int code, const char* msg) {
    cJSON* resp = make_rpc_base(id_item);
    cJSON* err = cJSON_CreateObject();
    cJSON_AddNumberToObject(err, "code", code);
    cJSON_AddStringToObject(err, "message", msg ? msg : "Error");
    cJSON_AddItemToObject(resp, "error", err);
    return resp;
}

cJSON* make_tool_text_result(const cJSON* id_item, const char* text, bool is_error) {
    cJSON* resp = make_rpc_base(id_item);
    cJSON* result = cJSON_CreateObject();
    cJSON* content = cJSON_CreateArray();
    cJSON* entry = cJSON_CreateObject();
    cJSON_AddStringToObject(entry, "type", "text");
    cJSON_AddStringToObject(entry, "text", text ? text : "");
    cJSON_AddItemToArray(content, entry);
    cJSON_AddItemToObject(result, "content", content);
    cJSON_AddBoolToObject(result, "isError", is_error ? 1 : 0);
    cJSON_AddItemToObject(resp, "result", result);
    return resp;
}

cJSON* build_tools_list_result(const cJSON* id_item) {
    cJSON* resp = make_rpc_base(id_item);
    cJSON* result = cJSON_CreateObject();
    cJSON* tools = cJSON_CreateArray();

    for (size_t i = 0; i < kToolCount; ++i) {
        cJSON* t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "name", kReadOnlyTools[i].name);
        cJSON_AddStringToObject(t, "description", kReadOnlyTools[i].description);

        cJSON* schema = cJSON_CreateObject();
        cJSON_AddStringToObject(schema, "type", "object");
        cJSON* props = cJSON_CreateObject();
        if (strcmp(kReadOnlyTools[i].name, "lab.ring_doorbell") == 0) {
            cJSON* msg_prop = cJSON_CreateObject();
            cJSON_AddStringToObject(msg_prop, "type", "string");
            cJSON_AddStringToObject(msg_prop, "description", "Optional visitor message");
            cJSON_AddNumberToObject(msg_prop, "maxLength", 96);
            cJSON_AddItemToObject(props, "message", msg_prop);
        }
        cJSON_AddItemToObject(schema, "properties", props);
        cJSON_AddBoolToObject(schema, "additionalProperties", 0);
        cJSON_AddItemToObject(t, "inputSchema", schema);
        cJSON_AddItemToArray(tools, t);
    }

    cJSON_AddItemToObject(result, "tools", tools);
    cJSON_AddItemToObject(resp, "result", result);
    return resp;
}

cJSON* handle_tool_call(const cJSON* id_item, const cJSON* params) {
    if (!cJSON_IsObject(params)) {
        return make_rpc_error(id_item, -32602, "Invalid params");
    }
    const cJSON* name_item = cJSON_GetObjectItemCaseSensitive(params, "name");
    if (!cJSON_IsString(name_item) || name_item->valuestring == nullptr) {
        return make_rpc_error(id_item, -32602, "Missing tool name");
    }
    const char* name = name_item->valuestring;
    const cJSON* args = cJSON_GetObjectItemCaseSensitive(params, "arguments");

    if (strcmp(name, "lab.get_door_schedule") == 0) {
        if (g_cbs.get_week_schedule == nullptr) {
            return make_tool_text_result(id_item, "{\"error\":\"schedule unavailable\"}", true);
        }
        DaySchedule days[7] = {};
        bool lockdown = false;
        g_cbs.get_week_schedule(days, &lockdown);

        DoorStatus st = {};
        if (g_cbs.get_status != nullptr) {
            st = g_cbs.get_status();
        }

        cJSON* payload = cJSON_CreateObject();
        cJSON_AddBoolToObject(payload, "lockdown", lockdown ? 1 : 0);
        cJSON_AddBoolToObject(payload, "allowed_now", st.allowed_now ? 1 : 0);
        char open_buf[8];
        char close_buf[8];
        format_hhmm(st.today.open_hhmm, open_buf, sizeof(open_buf));
        format_hhmm(st.today.close_hhmm, close_buf, sizeof(close_buf));
        cJSON* today_obj = cJSON_CreateObject();
        cJSON_AddBoolToObject(today_obj, "enabled", st.today.enabled ? 1 : 0);
        cJSON_AddStringToObject(today_obj, "open", open_buf);
        cJSON_AddStringToObject(today_obj, "close", close_buf);
        cJSON_AddItemToObject(payload, "today", today_obj);

        cJSON* week = cJSON_CreateArray();
        for (int i = 0; i < 7; ++i) {
            format_hhmm(days[i].open_hhmm, open_buf, sizeof(open_buf));
            format_hhmm(days[i].close_hhmm, close_buf, sizeof(close_buf));
            cJSON* d = cJSON_CreateObject();
            cJSON_AddStringToObject(d, "day", day_label(i));
            cJSON_AddBoolToObject(d, "enabled", days[i].enabled ? 1 : 0);
            cJSON_AddStringToObject(d, "open", open_buf);
            cJSON_AddStringToObject(d, "close", close_buf);
            cJSON_AddItemToArray(week, d);
        }
        cJSON_AddItemToObject(payload, "week", week);

        char* txt = cJSON_PrintUnformatted(payload);
        cJSON_Delete(payload);
        cJSON* res = make_tool_text_result(id_item, txt ? txt : "{}", false);
        cJSON_free(txt);
        return res;
    }

    if (strcmp(name, "lab.get_system_status") == 0) {
        if (g_cbs.get_status == nullptr) {
            return make_tool_text_result(id_item, "{\"error\":\"status unavailable\"}", true);
        }
        DoorStatus st = g_cbs.get_status();
        cJSON* payload = cJSON_CreateObject();
        cJSON_AddStringToObject(payload, "rtc_iso", st.rtc_iso);
        cJSON_AddBoolToObject(payload, "allowed_now", st.allowed_now ? 1 : 0);
        cJSON_AddBoolToObject(payload, "lockdown", st.lockdown ? 1 : 0);
        cJSON_AddBoolToObject(payload, "sta_connected", st.sta_connected ? 1 : 0);
        cJSON_AddStringToObject(payload, "sta_ip", st.sta_ip);
        cJSON_AddBoolToObject(payload, "xiaozhi_connected", st.xiaozhi_connected ? 1 : 0);
        cJSON_AddBoolToObject(payload, "cam_online", st.cam_online ? 1 : 0);
        cJSON_AddNumberToObject(payload, "enrolled_faces", st.enrolled_faces);

        char* txt = cJSON_PrintUnformatted(payload);
        cJSON_Delete(payload);
        cJSON* res = make_tool_text_result(id_item, txt ? txt : "{}", false);
        cJSON_free(txt);
        return res;
    }

    if (strcmp(name, "lab.ring_doorbell") == 0) {
        if (g_cbs.ring_doorbell == nullptr) {
            return make_tool_text_result(id_item, "{\"ok\":false,\"error\":\"doorbell unavailable\"}", true);
        }
        const char* msg = "Visitor via Xiaozhi AI";
        if (cJSON_IsObject(args)) {
            const cJSON* msg_item = cJSON_GetObjectItemCaseSensitive(args, "message");
            if (cJSON_IsString(msg_item) && msg_item->valuestring && msg_item->valuestring[0] != '\0') {
                msg = msg_item->valuestring;
            }
        }
        esp_err_t err = g_cbs.ring_doorbell(msg);
        if (err == ESP_OK) {
            return make_tool_text_result(id_item, "{\"ok\":true,\"status\":\"doorbell_rung\"}", false);
        }
        return make_tool_text_result(id_item,
                                     "{\"ok\":false,\"status\":\"cooldown_active\",\"retry_after_sec\":15}",
                                     true);
    }

    return make_rpc_error(id_item, -32601, "Tool not found or read-only policy forbids action");
}

}  // namespace

extern "C" void lab_mcp_set_callbacks(const XiaozhiReadOnlyCallbacks* cbs) {
    if (cbs != nullptr) {
        g_cbs = *cbs;
    } else {
        memset(&g_cbs, 0, sizeof(g_cbs));
    }
}

extern "C" size_t lab_mcp_tool_count(void) {
    return kToolCount;
}

extern "C" const char* lab_mcp_tool_name(size_t index) {
    if (index >= kToolCount) {
        return nullptr;
    }
    return kReadOnlyTools[index].name;
}

extern "C" bool lab_mcp_handle_rpc(const char* rpc_json, char* out_json, size_t out_len) {
    if (rpc_json == nullptr || out_json == nullptr || out_len == 0) {
        return false;
    }
    out_json[0] = '\0';

    cJSON* root = cJSON_Parse(rpc_json);
    if (!cJSON_IsObject(root)) {
        cJSON* err = make_rpc_error(nullptr, -32700, "Parse error");
        char* printed = cJSON_PrintUnformatted(err);
        cJSON_Delete(err);
        if (printed) {
            snprintf(out_json, out_len, "%s", printed);
            cJSON_free(printed);
        }
        cJSON_Delete(root);
        return true;
    }

    const cJSON* id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
    const cJSON* method_item = cJSON_GetObjectItemCaseSensitive(root, "method");
    const cJSON* params_item = cJSON_GetObjectItemCaseSensitive(root, "params");

    if (!cJSON_IsString(method_item) || method_item->valuestring == nullptr) {
        cJSON* err = make_rpc_error(id_item, -32600, "Invalid Request");
        char* printed = cJSON_PrintUnformatted(err);
        cJSON_Delete(err);
        cJSON_Delete(root);
        if (printed) {
            snprintf(out_json, out_len, "%s", printed);
            cJSON_free(printed);
        }
        return true;
    }

    const char* method = method_item->valuestring;
    if (strcmp(method, "notifications/initialized") == 0) {
        cJSON_Delete(root);
        return false;
    }

    cJSON* resp = nullptr;
    if (strcmp(method, "initialize") == 0) {
        resp = make_rpc_base(id_item);
        cJSON* result = cJSON_CreateObject();
        cJSON_AddStringToObject(result, "protocolVersion", "2024-11-05");
        cJSON* caps = cJSON_CreateObject();
        cJSON_AddItemToObject(caps, "tools", cJSON_CreateObject());
        cJSON_AddItemToObject(result, "capabilities", caps);
        cJSON* info = cJSON_CreateObject();
        cJSON_AddStringToObject(info, "name", "aclab-door-xiaozhi");
        cJSON_AddStringToObject(info, "version", "1.0.0");
        cJSON_AddItemToObject(result, "serverInfo", info);
        cJSON_AddItemToObject(resp, "result", result);
    } else if (strcmp(method, "tools/list") == 0) {
        resp = build_tools_list_result(id_item);
    } else if (strcmp(method, "tools/call") == 0) {
        resp = handle_tool_call(id_item, params_item);
    } else if (strcmp(method, "ping") == 0) {
        resp = make_rpc_base(id_item);
        cJSON_AddItemToObject(resp, "result", cJSON_CreateObject());
    } else {
        resp = make_rpc_error(id_item, -32601, "Method not found");
    }

    char* printed = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    cJSON_Delete(root);
    if (printed) {
        snprintf(out_json, out_len, "%s", printed);
        cJSON_free(printed);
    }
    return true;
}
