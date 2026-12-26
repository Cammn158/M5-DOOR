#include "lab_mcp_tools.h"

#include <cstdio>
#include <cstring>

#include "cJSON.h"
#include "esp_log.h"

namespace {

struct ToolMeta {
    const char* name;
    const char* description;
};

constexpr ToolMeta kTools[] = {
    {
        "lab.get_door_schedule",
        "Read-only: get the lab weekly opening schedule, today's hours, and lockdown status.",
    },
    {
        "lab.get_system_status",
        "Read-only: get current RTC time, door open-hours status, Wi-Fi IP, NUC Hub, and camera status.",
    },
    {
        "lab.ring_doorbell",
        "Alert lab staff inside by ringing the doorbell chime and showing a visitor message on the desk panel.",
    },
    {
        "lab.unlock_door",
        "Unlock and open the AC Lab door immediately.",
    },
    {
        "lab.lock_door",
        "Lock and close the AC Lab door immediately.",
    },
};

constexpr size_t kToolCount = sizeof(kTools) / sizeof(kTools[0]);
XiaozhiReadOnlyCallbacks g_cbs = {};

const char* day_label(int idx) {
    static const char* kDays[7] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
    return (idx >= 0 && idx < 7) ? kDays[idx] : "Day";
}

void format_hhmm(uint16_t hhmm, char* out, size_t len) {
    std::snprintf(out, len, "%02u:%02u", static_cast<unsigned>(hhmm / 100), static_cast<unsigned>(hhmm % 100));
}

cJSON* make_rpc_base(const cJSON* id_item) {
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "jsonrpc", "2.0");
    if (id_item != nullptr) {
        cJSON_AddItemToObject(resp, "id", cJSON_Duplicate(id_item, true));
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
    cJSON* item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "type", "text");
    cJSON_AddStringToObject(item, "text", text ? text : "");
    cJSON_AddItemToArray(content, item);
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
        cJSON_AddStringToObject(t, "name", kTools[i].name);
        cJSON_AddStringToObject(t, "description", kTools[i].description);

        cJSON* schema = cJSON_CreateObject();
        cJSON_AddStringToObject(schema, "type", "object");
        cJSON* props = cJSON_CreateObject();

        if (std::strcmp(kTools[i].name, "lab.ring_doorbell") == 0) {
            cJSON* msg_prop = cJSON_CreateObject();
            cJSON_AddStringToObject(msg_prop, "type", "string");
            cJSON_AddStringToObject(msg_prop, "description", "Optional short visitor note");
            cJSON_AddItemToObject(props, "message", msg_prop);
        } else if (std::strcmp(kTools[i].name, "lab.unlock_door") == 0 ||
                   std::strcmp(kTools[i].name, "lab.lock_door") == 0) {
            cJSON* actor_prop = cJSON_CreateObject();
            cJSON_AddStringToObject(actor_prop, "type", "string");
            cJSON_AddStringToObject(actor_prop, "description", "Optional requester name (default Xiaozhi AI)");
            cJSON_AddItemToObject(props, "actor", actor_prop);
        }

        cJSON_AddItemToObject(schema, "properties", props);
        cJSON_AddItemToObject(t, "inputSchema", schema);
        cJSON_AddItemToArray(tools, t);
    }

    cJSON_AddItemToObject(result, "tools", tools);
    cJSON_AddItemToObject(resp, "result", result);
    return resp;
}

cJSON* handle_tool_call(const cJSON* id_item, const cJSON* params) {
    if (!cJSON_IsObject(params)) return make_rpc_error(id_item, -32602, "Invalid params");
    const cJSON* name_item = cJSON_GetObjectItemCaseSensitive(params, "name");
    if (!cJSON_IsString(name_item) || !name_item->valuestring) {
        return make_rpc_error(id_item, -32602, "Missing tool name");
    }
    const char* name = name_item->valuestring;
    const cJSON* args = cJSON_GetObjectItemCaseSensitive(params, "arguments");

    struct ToolActivityGuard {
        const char* tool;
        explicit ToolActivityGuard(const char* t) : tool(t) {
            if (g_cbs.on_tool_activity && tool) g_cbs.on_tool_activity(tool, true);
        }
        ~ToolActivityGuard() {
            if (g_cbs.on_tool_activity && tool) g_cbs.on_tool_activity(tool, false);
        }
    } activity_guard(name);

    if (std::strcmp(name, "lab.get_door_schedule") == 0) {
        if (!g_cbs.get_week_schedule) return make_tool_text_result(id_item, "{\"error\":\"schedule unavailable\"}", true);
        DaySchedule days[7] = {};
        bool lockdown = false;
        g_cbs.get_week_schedule(days, &lockdown);
        DoorStatus st = g_cbs.get_status ? g_cbs.get_status() : DoorStatus{};

        cJSON* payload = cJSON_CreateObject();
        cJSON_AddBoolToObject(payload, "lockdown", lockdown ? 1 : 0);
        cJSON_AddBoolToObject(payload, "allowed_now", st.allowed_now ? 1 : 0);
        char open_buf[8], close_buf[8];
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

    if (std::strcmp(name, "lab.get_system_status") == 0) {
        if (!g_cbs.get_status) return make_tool_text_result(id_item, "{\"error\":\"status unavailable\"}", true);
        DoorStatus st = g_cbs.get_status();
        cJSON* payload = cJSON_CreateObject();
        cJSON_AddStringToObject(payload, "rtc_iso", st.rtc_iso);
        cJSON_AddBoolToObject(payload, "allowed_now", st.allowed_now ? 1 : 0);
        cJSON_AddBoolToObject(payload, "lockdown", st.lockdown ? 1 : 0);
        cJSON_AddBoolToObject(payload, "sta_connected", st.sta_connected ? 1 : 0);
        cJSON_AddStringToObject(payload, "sta_ip", st.sta_ip);
        cJSON_AddBoolToObject(payload, "hub_online", st.hub_online ? 1 : 0);
        cJSON_AddBoolToObject(payload, "cam_online", st.cam_online ? 1 : 0);
        cJSON_AddNumberToObject(payload, "enrolled_faces", st.enrolled_faces);
        char* txt = cJSON_PrintUnformatted(payload);
        cJSON_Delete(payload);
        cJSON* res = make_tool_text_result(id_item, txt ? txt : "{}", false);
        cJSON_free(txt);
        return res;
    }

    if (std::strcmp(name, "lab.ring_doorbell") == 0) {
        if (!g_cbs.ring_doorbell) return make_tool_text_result(id_item, "{\"ok\":false}", true);
        const char* msg = "Khách gọi từ Xiaozhi AI";
        if (cJSON_IsObject(args)) {
            const cJSON* mi = cJSON_GetObjectItemCaseSensitive(args, "message");
            if (cJSON_IsString(mi) && mi->valuestring && mi->valuestring[0]) msg = mi->valuestring;
        }
        esp_err_t err = g_cbs.ring_doorbell(msg);
        return make_tool_text_result(id_item,
                                     err == ESP_OK ? "{\"ok\":true,\"status\":\"doorbell_rung\"}"
                                                   : "{\"ok\":false,\"status\":\"cooldown_active\"}",
                                     err != ESP_OK);
    }

    if (std::strcmp(name, "lab.unlock_door") == 0) {
        if (!g_cbs.unlock_door) {
            return make_tool_text_result(id_item, "{\"ok\":false,\"error\":\"unlock_unavailable\"}", true);
        }
        const char* actor = "Xiaozhi AI";
        if (cJSON_IsObject(args)) {
            const cJSON* ai = cJSON_GetObjectItemCaseSensitive(args, "actor");
            if (cJSON_IsString(ai) && ai->valuestring && ai->valuestring[0]) actor = ai->valuestring;
        }
        esp_err_t err = g_cbs.unlock_door(actor);
        return make_tool_text_result(id_item,
                                     err == ESP_OK ? "{\"ok\":true,\"status\":\"door_unlock_triggered\"}"
                                                   : "{\"ok\":false,\"status\":\"door_unlock_failed\"}",
                                     err != ESP_OK);
    }

    if (std::strcmp(name, "lab.lock_door") == 0) {
        if (!g_cbs.lock_door) {
            return make_tool_text_result(id_item, "{\"ok\":false,\"error\":\"lock_unavailable\"}", true);
        }
        const char* actor = "Xiaozhi AI";
        if (cJSON_IsObject(args)) {
            const cJSON* ai = cJSON_GetObjectItemCaseSensitive(args, "actor");
            if (cJSON_IsString(ai) && ai->valuestring && ai->valuestring[0]) actor = ai->valuestring;
        }
        esp_err_t err = g_cbs.lock_door(actor);
        return make_tool_text_result(id_item,
                                     err == ESP_OK ? "{\"ok\":true,\"status\":\"door_lock_triggered\"}"
                                                   : "{\"ok\":false,\"status\":\"door_lock_failed\"}",
                                     err != ESP_OK);
    }

    return make_rpc_error(id_item, -32601, "Tool not found");
}

}  // namespace

extern "C" void lab_mcp_set_callbacks(const XiaozhiReadOnlyCallbacks* cbs) {
    if (cbs) g_cbs = *cbs;
    else std::memset(&g_cbs, 0, sizeof(g_cbs));
}

extern "C" size_t lab_mcp_tool_count(void) { return kToolCount; }

extern "C" const char* lab_mcp_tool_name(size_t index) {
    return (index < kToolCount) ? kTools[index].name : nullptr;
}

extern "C" bool lab_mcp_handle_rpc(const char* rpc_json, char* out_json, size_t out_len) {
    if (!rpc_json || !out_json || out_len == 0) return false;
    out_json[0] = '\0';

    cJSON* root = cJSON_Parse(rpc_json);
    if (!cJSON_IsObject(root)) {
        cJSON* err = make_rpc_error(nullptr, -32700, "Parse error");
        char* p = cJSON_PrintUnformatted(err);
        cJSON_Delete(err);
        if (p) { std::snprintf(out_json, out_len, "%s", p); cJSON_free(p); }
        cJSON_Delete(root);
        return true;
    }

    const cJSON* id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
    const cJSON* method_item = cJSON_GetObjectItemCaseSensitive(root, "method");
    const cJSON* params_item = cJSON_GetObjectItemCaseSensitive(root, "params");

    if (!cJSON_IsString(method_item) || !method_item->valuestring) {
        cJSON* err = make_rpc_error(id_item, -32600, "Invalid Request");
        char* p = cJSON_PrintUnformatted(err);
        cJSON_Delete(err);
        if (p) { std::snprintf(out_json, out_len, "%s", p); cJSON_free(p); }
        cJSON_Delete(root);
        return true;
    }

    const char* method = method_item->valuestring;
    cJSON* resp = nullptr;
    if (std::strcmp(method, "initialize") == 0) {
        resp = make_rpc_base(id_item);
        cJSON* res = cJSON_CreateObject();
        cJSON_AddStringToObject(res, "protocolVersion", "2024-11-05");
        cJSON* caps = cJSON_CreateObject();
        cJSON_AddItemToObject(caps, "tools", cJSON_CreateObject());
        cJSON_AddItemToObject(res, "capabilities", caps);
        cJSON* info = cJSON_CreateObject();
        cJSON_AddStringToObject(info, "name", "aclab-panel-4b");
        cJSON_AddStringToObject(info, "version", "2.0.0");
        cJSON_AddItemToObject(res, "serverInfo", info);
        cJSON_AddItemToObject(resp, "result", res);
    } else if (std::strcmp(method, "notifications/initialized") == 0) {
        cJSON_Delete(root);
        return false;
    } else if (std::strcmp(method, "tools/list") == 0) {
        resp = build_tools_list_result(id_item);
    } else if (std::strcmp(method, "tools/call") == 0) {
        resp = handle_tool_call(id_item, params_item);
    } else {
        resp = make_rpc_error(id_item, -32601, "Method not found");
    }

    if (resp) {
        char* p = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        if (p) { std::snprintf(out_json, out_len, "%s", p); cJSON_free(p); }
    }
    cJSON_Delete(root);
    return out_json[0] != '\0';
}
