#include "lab_mcp_tools.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "cJSON.h"
#include "contracts/assist_bridge.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"

namespace {

constexpr const char* TAG = "lab_mcp";

// AC Lab — Trường Đại học Bách khoa, ĐHQG TP.HCM, Cơ sở 1 (268 Lý Thường Kiệt, Quận 10, TP.HCM)
// Plain HTTP avoids opening a second ~36KB mbedTLS context in internal SRAM during active WSS.
constexpr const char* ACLAB_WEATHER_URL =
    "http://api.open-meteo.com/v1/forecast"
    "?latitude=10.7721&longitude=106.6579"
    "&current=temperature_2m,relative_humidity_2m,apparent_temperature,precipitation,rain,weather_code,wind_speed_10m"
    "&daily=temperature_2m_max,temperature_2m_min,precipitation_probability_max,weather_code"
    "&timezone=Asia%2FHo_Chi_Minh&forecast_days=2";

constexpr int64_t WEATHER_CACHE_TTL_MS = 5LL * 60LL * 1000LL;
constexpr size_t WEATHER_CACHE_CAP = 1024;
constexpr size_t WEATHER_HTTP_CAP = 2048;

struct ToolMeta {
    const char* name;
    const char* description;
};

// Keep descriptions compact so tools/list JSON stays well under 3.2 KB.
constexpr ToolMeta kTools[] = {
    {"lab.get_weather", "Get current & 2-day weather at AC Lab (HCMUT CS1, 268 Ly Thuong Kiet, Dist 10, HCMC)."},
    {"lab.get_door_schedule", "Get lab weekly opening hours, today schedule, and lockdown status."},
    {"lab.get_system_status", "Get RTC time, door/latch/lockdown, Wi-Fi, NUC Hub, camera, faces, volume, brightness, focus, night, battery, eye style."},
    {"lab.get_recent_logs", "Get recent door access logs (limit 1..8, default 5)."},
    {"lab.ring_doorbell", "Ring lab doorbell chime and show visitor note on desk panel."},
    {"lab.unlock_door", "Unlock and open AC Lab door immediately."},
    {"lab.lock_door", "Lock and close AC Lab door immediately."},
    {"lab.set_door_latch", "Enable or disable door latch-open mode (keep door unlocked)."},
    {"lab.list_devices", "List lab IoT devices (lights, fans, sockets, sensors) with their state and whether they are online."},
    {"lab.control_device", "Control a lab IoT device by name: on/off, brightness, color, or any field of its state. Report success only if ok=true."},
    {"panel.set_audio_display", "Set exact speaker volume (0..100) and/or LCD brightness (10..100)."},
    {"panel.adjust_audio_display", "Increase or decrease speaker volume and/or LCD brightness by delta or up/down."},
    {"panel.switch_screen", "Switch panel screen: eyes, clock, dashboard, or qr (supports EN/VI)."},
    {"panel.set_focus_mode", "Turn Focus/Meeting DND mode on/off (mutes wake word & doorbell)."},
    {"panel.set_eyes_expression", "Show eye expression (EN/VI) and/or set eye style (vector/kawaii/cyber/minimal/mecha)."},
};

constexpr size_t kToolCount = sizeof(kTools) / sizeof(kTools[0]);
XiaozhiReadOnlyCallbacks g_cbs = {};

// Lazily allocated in PSRAM (0 bytes static internal DRAM)
char* g_weather_cache = nullptr;
int64_t g_weather_cache_ms = 0;

void* psram_alloc(size_t sz) {
    void* p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = std::malloc(sz);
    return p;
}

const char* day_label(int idx) {
    static const char* kDays[7] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
    return (idx >= 0 && idx < 7) ? kDays[idx] : "Day";
}

const char* eyes_style_name(uint8_t style) {
    switch (style) {
        case 0: return "vector";
        case 1: return "kawaii";
        case 2: return "cyber";
        case 3: return "minimal";
        case 4: return "mecha";
        default: return "vector";
    }
}

void format_hhmm(uint16_t hhmm, char* out, size_t len) {
    std::snprintf(out, len, "%02u:%02u", static_cast<unsigned>(hhmm / 100), static_cast<unsigned>(hhmm % 100));
}

void to_lower_copy(const char* src, char* dst, size_t cap) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    while (src[i] && i + 1 < cap) {
        unsigned char c = static_cast<unsigned char>(src[i]);
        dst[i] = (c < 128) ? static_cast<char>(std::tolower(c)) : src[i];
        ++i;
    }
    dst[i] = '\0';
}

bool has_any(const char* s, const char* const* keys, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (std::strstr(s, keys[i]) != nullptr) return true;
    }
    return false;
}

const char* normalize_screen_name(const char* raw) {
    if (!raw || !raw[0]) return nullptr;
    char low[64];
    to_lower_copy(raw, low, sizeof(low));

    static const char* const kClock[] = {"clock", "time", "watch", "đồng hồ", "dong ho", "xem giờ", "xem gio", "lịch"};
    static const char* const kDash[] = {"dash", "status", "control", "panel", "bảng", "bang", "điều khiển", "dieu khien", "trạng thái", "trang thai", "cửa", "cua"};
    static const char* const kQr[] = {"qr", "wifi", "web", "mã", "ma qr", "kết nối", "ket noi"};
    static const char* const kEyes[] = {"eye", "face", "home", "bot", "mắt", "mat", "mặt", "khuôn mặt", "chính", "chinh"};

    if (has_any(low, kClock, sizeof(kClock) / sizeof(kClock[0]))) return "clock";
    if (has_any(low, kDash, sizeof(kDash) / sizeof(kDash[0]))) return "dashboard";
    if (has_any(low, kQr, sizeof(kQr) / sizeof(kQr[0]))) return "qr";
    if (has_any(low, kEyes, sizeof(kEyes) / sizeof(kEyes[0]))) return "eyes";
    return nullptr;
}

int parse_eyes_style(const char* raw) {
    if (!raw || !raw[0]) return -1;
    char low[48];
    to_lower_copy(raw, low, sizeof(low));
    if (std::strstr(low, "vector") || std::strstr(low, "mặc định") || std::strstr(low, "default")) return 0;
    if (std::strstr(low, "kawaii") || std::strstr(low, "cute") || std::strstr(low, "dễ thương") || std::strstr(low, "anime")) return 1;
    if (std::strstr(low, "cyber") || std::strstr(low, "neon") || std::strstr(low, "ngầu")) return 2;
    if (std::strstr(low, "minimal") || std::strstr(low, "tối giản") || std::strstr(low, "đơn giản")) return 3;
    if (std::strstr(low, "mecha") || std::strstr(low, "robot") || std::strstr(low, "cơ khí")) return 4;
    return -1;
}

XiaozhiEmotion parse_emotion_bilingual(const char* raw) {
    if (!raw || !raw[0]) return XiaozhiEmotion::Happy;
    char low[64];
    to_lower_copy(raw, low, sizeof(low));

    // Check English standard names first
    if (std::strcmp(low, "neutral") == 0 || std::strstr(low, "bình thường") || std::strstr(low, "binh thuong") || std::strstr(low, "normal")) {
        return XiaozhiEmotion::Neutral;
    }
    if (std::strstr(low, "laugh") || std::strstr(low, "haha") || std::strstr(low, "cười") || std::strstr(low, "cuoi")) {
        return XiaozhiEmotion::Laughing;
    }
    if (std::strstr(low, "lov") || std::strstr(low, "heart") || std::strstr(low, "yêu") || std::strstr(low, "yeu") ||
        std::strstr(low, "thích") || std::strstr(low, "tim") || std::strstr(low, "thả tim")) {
        return XiaozhiEmotion::Loving;
    }
    if (std::strstr(low, "wink") || std::strstr(low, "nháy mắt") || std::strstr(low, "nhay mat")) {
        return XiaozhiEmotion::Winking;
    }
    if (std::strstr(low, "surpris") || std::strstr(low, "shock") || std::strstr(low, "wow") ||
        std::strstr(low, "ngạc nhiên") || std::strstr(low, "ngac nhien") || std::strstr(low, "bất ngờ")) {
        return XiaozhiEmotion::Surprised;
    }
    if (std::strstr(low, "think") || std::strstr(low, "suy nghĩ") || std::strstr(low, "suy nghi") || std::strstr(low, "ngẫm")) {
        return XiaozhiEmotion::Thinking;
    }
    if (std::strstr(low, "sad") || std::strstr(low, "cry") || std::strstr(low, "buồn") || std::strstr(low, "buon") || std::strstr(low, "khóc")) {
        return XiaozhiEmotion::Sad;
    }
    if (std::strstr(low, "angr") || std::strstr(low, "mad") || std::strstr(low, "giận") || std::strstr(low, "gian") ||
        std::strstr(low, "tức") || std::strstr(low, "tuc") || std::strstr(low, "cáu")) {
        return XiaozhiEmotion::Angry;
    }
    if (std::strstr(low, "sleep") || std::strstr(low, "tired") || std::strstr(low, "ngủ") || std::strstr(low, "ngu") || std::strstr(low, "buồn ngủ")) {
        return XiaozhiEmotion::Sleepy;
    }
    if (std::strstr(low, "confus") || std::strstr(low, "bối rối") || std::strstr(low, "boi roi") || std::strstr(low, "khó hiểu")) {
        return XiaozhiEmotion::Confused;
    }
    if (std::strstr(low, "cool") || std::strstr(low, "sunglass") || std::strstr(low, "ngầu") || std::strstr(low, "ngau") || std::strstr(low, "chất")) {
        return XiaozhiEmotion::Cool;
    }
    if (std::strstr(low, "happy") || std::strstr(low, "smile") || std::strstr(low, "joy") ||
        std::strstr(low, "vui") || std::strstr(low, "hạnh phúc")) {
        return XiaozhiEmotion::Happy;
    }
    return xiaozhi_parse_emotion(low);
}

const char* wmo_code_vi(int code) {
    switch (code) {
        case 0: return "Trời quang, nắng đẹp";
        case 1: return "Ít mây";
        case 2: return "Mây rải rác";
        case 3: return "Nhiều mây, âm u";
        case 45:
        case 48: return "Có sương mù";
        case 51:
        case 53:
        case 55: return "Mưa phùn nhẹ";
        case 61: return "Mưa nhẹ";
        case 63: return "Mưa vừa";
        case 65: return "Mưa to";
        case 80: return "Mưa rào nhẹ";
        case 81: return "Mưa rào vừa";
        case 82: return "Mưa rào lớn";
        case 95: return "Có dông";
        case 96:
        case 99: return "Dông kèm mưa lớn";
        default: return "Mây thay đổi";
    }
}

bool fetch_aclab_weather(bool force_refresh, char* out_buf, size_t out_cap) {
    if (!out_buf || out_cap == 0) return false;
    const int64_t now = esp_timer_get_time() / 1000LL;
    if (!force_refresh && g_weather_cache && g_weather_cache[0] != '\0' &&
        (now - g_weather_cache_ms) < WEATHER_CACHE_TTL_MS) {
        std::snprintf(out_buf, out_cap, "%s", g_weather_cache);
        return true;
    }

    if (g_cbs.is_sta_connected && !g_cbs.is_sta_connected()) {
        std::snprintf(out_buf, out_cap, "{\"ok\":false,\"error\":\"wifi_offline\"}");
        return false;
    }

    char* raw = static_cast<char*>(psram_alloc(WEATHER_HTTP_CAP));
    if (!raw) {
        std::snprintf(out_buf, out_cap, "{\"ok\":false,\"error\":\"no_mem\"}");
        return false;
    }
    raw[0] = '\0';

    esp_http_client_config_t cfg = {};
    cfg.url = ACLAB_WEATHER_URL;
    cfg.method = HTTP_METHOD_GET;
    cfg.timeout_ms = 4500;
    cfg.buffer_size = 1024;
    cfg.buffer_size_tx = 512;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        std::free(raw);
        std::snprintf(out_buf, out_cap, "{\"ok\":false,\"error\":\"http_init_failed\"}");
        return false;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    int status = 0;
    size_t total = 0;
    if (err == ESP_OK) {
        (void)esp_http_client_fetch_headers(client);
        status = esp_http_client_get_status_code(client);
        while (total + 1 < WEATHER_HTTP_CAP) {
            int n = esp_http_client_read(client, raw + total, static_cast<int>(WEATHER_HTTP_CAP - 1 - total));
            if (n <= 0) break;
            total += static_cast<size_t>(n);
        }
        raw[total] = '\0';
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK || status != 200 || total == 0) {
        ESP_LOGW(TAG, "Weather HTTP failed: err=%s status=%d bytes=%u",
                 esp_err_to_name(err), status, static_cast<unsigned>(total));
        std::free(raw);
        if (g_weather_cache && g_weather_cache[0] != '\0') {
            std::snprintf(out_buf, out_cap, "%s", g_weather_cache);
            return true;
        }
        std::snprintf(out_buf, out_cap, "{\"ok\":false,\"error\":\"weather_http_%d\"}", status);
        return false;
    }

    cJSON* root = cJSON_Parse(raw);
    std::free(raw);
    if (!cJSON_IsObject(root)) {
        std::snprintf(out_buf, out_cap, "{\"ok\":false,\"error\":\"weather_parse_failed\"}");
        return false;
    }

    const cJSON* cur = cJSON_GetObjectItemCaseSensitive(root, "current");
    const cJSON* daily = cJSON_GetObjectItemCaseSensitive(root, "daily");

    auto get_num = [](const cJSON* obj, const char* k, double def_v) -> double {
        const cJSON* it = cJSON_IsObject(obj) ? cJSON_GetObjectItemCaseSensitive(obj, k) : nullptr;
        return cJSON_IsNumber(it) ? it->valuedouble : def_v;
    };
    auto get_arr_num = [](const cJSON* obj, const char* k, int idx, double def_v) -> double {
        const cJSON* arr = cJSON_IsObject(obj) ? cJSON_GetObjectItemCaseSensitive(obj, k) : nullptr;
        const cJSON* it = cJSON_IsArray(arr) ? cJSON_GetArrayItem(arr, idx) : nullptr;
        return cJSON_IsNumber(it) ? it->valuedouble : def_v;
    };

    const int cur_code = static_cast<int>(get_num(cur, "weather_code", 0));
    const int tom_code = static_cast<int>(get_arr_num(daily, "weather_code", 1, 0));

    cJSON* out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "location", "AC Lab - ĐH Bách khoa ĐHQG TP.HCM, Cơ sở 1 (268 Lý Thường Kiệt, Quận 10)");
    cJSON_AddNumberToObject(out, "temp_c", get_num(cur, "temperature_2m", 0));
    cJSON_AddNumberToObject(out, "feels_like_c", get_num(cur, "apparent_temperature", 0));
    cJSON_AddNumberToObject(out, "humidity_pct", get_num(cur, "relative_humidity_2m", 0));
    cJSON_AddNumberToObject(out, "wind_kmh", get_num(cur, "wind_speed_10m", 0));
    cJSON_AddNumberToObject(out, "rain_mm", get_num(cur, "rain", 0));
    cJSON_AddStringToObject(out, "condition", wmo_code_vi(cur_code));
    cJSON_AddNumberToObject(out, "today_max_c", get_arr_num(daily, "temperature_2m_max", 0, 0));
    cJSON_AddNumberToObject(out, "today_min_c", get_arr_num(daily, "temperature_2m_min", 0, 0));
    cJSON_AddNumberToObject(out, "today_rain_prob_pct", get_arr_num(daily, "precipitation_probability_max", 0, 0));
    cJSON_AddNumberToObject(out, "tomorrow_max_c", get_arr_num(daily, "temperature_2m_max", 1, 0));
    cJSON_AddNumberToObject(out, "tomorrow_min_c", get_arr_num(daily, "temperature_2m_min", 1, 0));
    cJSON_AddNumberToObject(out, "tomorrow_rain_prob_pct", get_arr_num(daily, "precipitation_probability_max", 1, 0));
    cJSON_AddStringToObject(out, "tomorrow_condition", wmo_code_vi(tom_code));

    char* printed = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    cJSON_Delete(root);

    if (!printed) {
        std::snprintf(out_buf, out_cap, "{\"ok\":false,\"error\":\"format_failed\"}");
        return false;
    }

    if (!g_weather_cache) {
        g_weather_cache = static_cast<char*>(psram_alloc(WEATHER_CACHE_CAP));
    }
    if (g_weather_cache) {
        std::snprintf(g_weather_cache, WEATHER_CACHE_CAP, "%s", printed);
        g_weather_cache_ms = now;
    }
    std::snprintf(out_buf, out_cap, "%s", printed);
    cJSON_free(printed);
    return true;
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

void add_prop(cJSON* props, const char* key, const char* type, const char* desc) {
    cJSON* p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "type", type);
    if (desc && desc[0]) cJSON_AddStringToObject(p, "description", desc);
    cJSON_AddItemToObject(props, key, p);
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

        const char* n = kTools[i].name;
        if (std::strcmp(n, "lab.get_weather") == 0) {
            add_prop(props, "force_refresh", "boolean", "Bypass 5m cache");
        } else if (std::strcmp(n, "lab.get_recent_logs") == 0) {
            add_prop(props, "limit", "integer", "1..8 (default 5)");
        } else if (std::strcmp(n, "lab.ring_doorbell") == 0) {
            add_prop(props, "message", "string", "Short visitor note");
        } else if (std::strcmp(n, "lab.unlock_door") == 0 || std::strcmp(n, "lab.lock_door") == 0) {
            add_prop(props, "actor", "string", "Requester name");
        } else if (std::strcmp(n, "lab.set_door_latch") == 0) {
            add_prop(props, "enabled", "boolean", "true=keep open, false=auto lock");
        } else if (std::strcmp(n, "lab.control_device") == 0) {
            add_prop(props, "device", "string", "Device name, e.g. đèn lab");
            add_prop(props, "on", "boolean", "true=on, false=off");
            add_prop(props, "brightness", "integer", "1..100");
            add_prop(props, "color", "string", "đỏ|cam|vàng|xanh lá|xanh dương|tím|hồng|trắng|trắng ấm");
            add_prop(props, "field", "string", "Other state field, see lab.list_devices");
            add_prop(props, "value", "string", "New value of field");
            cJSON* required = cJSON_CreateArray();
            cJSON_AddItemToArray(required, cJSON_CreateString("device"));
            cJSON_AddItemToObject(schema, "required", required);
        } else if (std::strcmp(n, "panel.set_audio_display") == 0) {
            add_prop(props, "volume", "integer", "0..100");
            add_prop(props, "brightness", "integer", "10..100");
        } else if (std::strcmp(n, "panel.adjust_audio_display") == 0) {
            add_prop(props, "volume_delta", "integer", "e.g. +15 or -15");
            add_prop(props, "brightness_delta", "integer", "e.g. +15 or -15");
            add_prop(props, "volume_action", "string", "up/down");
            add_prop(props, "brightness_action", "string", "up/down");
        } else if (std::strcmp(n, "panel.switch_screen") == 0) {
            add_prop(props, "screen", "string", "eyes|clock|dashboard|qr");
        } else if (std::strcmp(n, "panel.set_focus_mode") == 0) {
            add_prop(props, "enabled", "boolean", "true=on, false=off");
            add_prop(props, "duration_min", "integer", "5..120 (default 30)");
        } else if (std::strcmp(n, "panel.set_eyes_expression") == 0) {
            add_prop(props, "emotion", "string", "happy|laughing|loving|winking|surprised|thinking|sad|angry|sleepy|confused|cool|neutral");
            add_prop(props, "style", "string", "vector|kawaii|cyber|minimal|mecha");
            add_prop(props, "duration_sec", "integer", "2..30 (default 8)");
        }

        cJSON_AddItemToObject(schema, "properties", props);
        cJSON_AddItemToObject(t, "inputSchema", schema);
        cJSON_AddItemToArray(tools, t);
    }

    assist_add_tools(tools);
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

    {
        constexpr size_t ANSWER_CAP = 4096;
        char* answer = static_cast<char*>(psram_alloc(ANSWER_CAP));
        bool ok = false;
        cJSON* res = answer && assist_call_tool(name, args, answer, ANSWER_CAP, &ok)
                         ? make_tool_text_result(id_item, answer, !ok) : nullptr;
        std::free(answer);
        if (res) return res;
    }

    if (std::strcmp(name, "lab.get_weather") == 0) {
        bool force = false;
        if (cJSON_IsObject(args)) {
            const cJSON* fi = cJSON_GetObjectItemCaseSensitive(args, "force_refresh");
            if (cJSON_IsBool(fi)) force = cJSON_IsTrue(fi);
        }
        char* weather_buf = static_cast<char*>(psram_alloc(WEATHER_CACHE_CAP));
        if (!weather_buf) return make_tool_text_result(id_item, "{\"ok\":false,\"error\":\"no_mem\"}", true);
        bool ok = fetch_aclab_weather(force, weather_buf, WEATHER_CACHE_CAP);
        cJSON* res = make_tool_text_result(id_item, weather_buf, !ok);
        std::free(weather_buf);
        return res;
    }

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
        XiaozhiPanelState ps = {};
        if (g_cbs.get_panel_state) g_cbs.get_panel_state(&ps);

        cJSON* payload = cJSON_CreateObject();
        cJSON_AddStringToObject(payload, "rtc_iso", st.rtc_iso);
        cJSON_AddBoolToObject(payload, "allowed_now", st.allowed_now ? 1 : 0);
        cJSON_AddBoolToObject(payload, "lockdown", st.lockdown ? 1 : 0);
        cJSON_AddBoolToObject(payload, "latch_mode", ps.latch_mode ? 1 : 0);
        cJSON_AddBoolToObject(payload, "latched_open", ps.latched_open ? 1 : 0);
        cJSON_AddBoolToObject(payload, "sta_connected", st.sta_connected ? 1 : 0);
        cJSON_AddStringToObject(payload, "sta_ip", st.sta_ip);
        cJSON_AddBoolToObject(payload, "hub_online", st.hub_online ? 1 : 0);
        cJSON_AddBoolToObject(payload, "cam_online", st.cam_online ? 1 : 0);
        cJSON_AddNumberToObject(payload, "enrolled_faces", st.enrolled_faces);
        cJSON_AddNumberToObject(payload, "volume", ps.volume);
        cJSON_AddNumberToObject(payload, "brightness", ps.brightness);
        cJSON_AddBoolToObject(payload, "focus_active", ps.focus_active ? 1 : 0);
        cJSON_AddNumberToObject(payload, "focus_remaining_sec", ps.focus_remaining_sec);
        cJSON_AddBoolToObject(payload, "night_mode", ps.night_mode_active ? 1 : 0);
        cJSON_AddNumberToObject(payload, "battery_pct", ps.battery_percent);
        cJSON_AddBoolToObject(payload, "usb_powered", ps.usb_powered ? 1 : 0);
        cJSON_AddStringToObject(payload, "eyes_style", eyes_style_name(ps.eyes_style));

        char* txt = cJSON_PrintUnformatted(payload);
        cJSON_Delete(payload);
        cJSON* res = make_tool_text_result(id_item, txt ? txt : "{}", false);
        cJSON_free(txt);
        return res;
    }

    if (std::strcmp(name, "lab.get_recent_logs") == 0) {
        if (!g_cbs.get_recent_logs) return make_tool_text_result(id_item, "{\"ok\":false,\"error\":\"logs_unavailable\"}", true);
        int limit = 5;
        if (cJSON_IsObject(args)) {
            const cJSON* li = cJSON_GetObjectItemCaseSensitive(args, "limit");
            if (cJSON_IsNumber(li)) limit = std::clamp(li->valueint, 1, 8);
        }
        auto* entries = static_cast<AccessLogEntry*>(psram_alloc(sizeof(AccessLogEntry) * static_cast<size_t>(limit)));
        if (!entries) return make_tool_text_result(id_item, "{\"ok\":false,\"error\":\"no_mem\"}", true);
        size_t n = g_cbs.get_recent_logs(entries, static_cast<size_t>(limit));

        cJSON* payload = cJSON_CreateObject();
        cJSON_AddBoolToObject(payload, "ok", 1);
        cJSON_AddNumberToObject(payload, "count", static_cast<double>(n));
        cJSON* arr = cJSON_CreateArray();
        for (size_t i = 0; i < n; ++i) {
            cJSON* e = cJSON_CreateObject();
            cJSON_AddStringToObject(e, "ts", entries[i].ts);
            cJSON_AddStringToObject(e, "actor", entries[i].actor);
            cJSON_AddStringToObject(e, "method", entries[i].method);
            cJSON_AddStringToObject(e, "result", entries[i].result);
            cJSON_AddStringToObject(e, "detail", entries[i].detail);
            cJSON_AddItemToArray(arr, e);
        }
        std::free(entries);
        cJSON_AddItemToObject(payload, "logs", arr);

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

    if (std::strcmp(name, "lab.set_door_latch") == 0) {
        if (!g_cbs.set_door_latch) return make_tool_text_result(id_item, "{\"ok\":false}", true);
        bool enabled = false;
        if (cJSON_IsObject(args)) {
            const cJSON* ei = cJSON_GetObjectItemCaseSensitive(args, "enabled");
            if (cJSON_IsBool(ei)) enabled = cJSON_IsTrue(ei);
        }
        esp_err_t err = g_cbs.set_door_latch(enabled);
        char buf[96];
        std::snprintf(buf, sizeof(buf), "{\"ok\":%s,\"latch_mode\":%s}",
                      err == ESP_OK ? "true" : "false", enabled ? "true" : "false");
        return make_tool_text_result(id_item, buf, err != ESP_OK);
    }

    const bool list_devices = std::strcmp(name, "lab.list_devices") == 0;
    if (list_devices || std::strcmp(name, "lab.control_device") == 0) {
        constexpr size_t DEVICES_CAP = 5120;
        char* buf = static_cast<char*>(psram_alloc(DEVICES_CAP));
        if (!buf) return make_tool_text_result(id_item, "{\"ok\":false,\"error\":\"no_mem\"}", true);
        std::snprintf(buf, DEVICES_CAP, "{\"ok\":false}");
        bool ok = false;
        if (list_devices) {
            ok = g_cbs.list_devices && g_cbs.list_devices(buf, DEVICES_CAP);
        } else if (g_cbs.control_device) {
            char* args_json = cJSON_PrintUnformatted(args);
            ok = g_cbs.control_device(args_json, buf, DEVICES_CAP);
            cJSON_free(args_json);
        }
        cJSON* res = make_tool_text_result(id_item, buf, !ok);
        std::free(buf);
        return res;
    }

    if (std::strcmp(name, "panel.set_audio_display") == 0) {
        if (!g_cbs.set_audio_display) return make_tool_text_result(id_item, "{\"ok\":false}", true);
        int vol = -1;
        int bright = -1;
        if (cJSON_IsObject(args)) {
            const cJSON* vi = cJSON_GetObjectItemCaseSensitive(args, "volume");
            const cJSON* bi = cJSON_GetObjectItemCaseSensitive(args, "brightness");
            if (cJSON_IsNumber(vi)) vol = std::clamp(vi->valueint, 0, 100);
            if (cJSON_IsNumber(bi)) bright = std::clamp(bi->valueint, 10, 100);
        }
        if (vol < 0 && bright < 0) {
            return make_tool_text_result(id_item, "{\"ok\":false,\"error\":\"specify volume or brightness\"}", true);
        }
        esp_err_t err = g_cbs.set_audio_display(vol, bright);
        char buf[112];
        std::snprintf(buf, sizeof(buf), "{\"ok\":%s,\"volume\":%d,\"brightness\":%d}",
                      err == ESP_OK ? "true" : "false", vol, bright);
        return make_tool_text_result(id_item, buf, err != ESP_OK);
    }

    if (std::strcmp(name, "panel.adjust_audio_display") == 0) {
        if (!g_cbs.adjust_audio_display) return make_tool_text_result(id_item, "{\"ok\":false}", true);
        int v_delta = 0;
        int b_delta = 0;
        if (cJSON_IsObject(args)) {
            const cJSON* vd = cJSON_GetObjectItemCaseSensitive(args, "volume_delta");
            const cJSON* bd = cJSON_GetObjectItemCaseSensitive(args, "brightness_delta");
            if (cJSON_IsNumber(vd)) v_delta = std::clamp(vd->valueint, -100, 100);
            if (cJSON_IsNumber(bd)) b_delta = std::clamp(bd->valueint, -100, 100);

            auto parse_action = [](const cJSON* item) -> int {
                if (!cJSON_IsString(item) || !item->valuestring) return 0;
                char low[32];
                to_lower_copy(item->valuestring, low, sizeof(low));
                if (std::strstr(low, "up") || std::strstr(low, "inc") || std::strstr(low, "high") ||
                    std::strstr(low, "louder") || std::strstr(low, "brighter") ||
                    std::strstr(low, "tăng") || std::strstr(low, "tang") || std::strstr(low, "lên") || std::strstr(low, "to")) {
                    return 15;
                }
                if (std::strstr(low, "down") || std::strstr(low, "dec") || std::strstr(low, "low") ||
                    std::strstr(low, "quieter") || std::strstr(low, "dim") ||
                    std::strstr(low, "giảm") || std::strstr(low, "giam") || std::strstr(low, "xuống") || std::strstr(low, "nhỏ")) {
                    return -15;
                }
                return 0;
            };
            if (v_delta == 0) v_delta = parse_action(cJSON_GetObjectItemCaseSensitive(args, "volume_action"));
            if (b_delta == 0) b_delta = parse_action(cJSON_GetObjectItemCaseSensitive(args, "brightness_action"));
        }
        if (v_delta == 0 && b_delta == 0) {
            return make_tool_text_result(id_item, "{\"ok\":false,\"error\":\"specify volume_delta or brightness_delta\"}", true);
        }
        uint8_t new_v = 0, new_b = 0;
        esp_err_t err = g_cbs.adjust_audio_display(v_delta, b_delta, &new_v, &new_b);
        char buf[128];
        std::snprintf(buf, sizeof(buf), "{\"ok\":%s,\"volume\":%u,\"brightness\":%u}",
                      err == ESP_OK ? "true" : "false",
                      static_cast<unsigned>(new_v), static_cast<unsigned>(new_b));
        return make_tool_text_result(id_item, buf, err != ESP_OK);
    }

    if (std::strcmp(name, "panel.switch_screen") == 0) {
        if (!g_cbs.switch_screen) return make_tool_text_result(id_item, "{\"ok\":false}", true);
        const char* raw_scr = nullptr;
        if (cJSON_IsObject(args)) {
            const cJSON* si = cJSON_GetObjectItemCaseSensitive(args, "screen");
            if (cJSON_IsString(si) && si->valuestring) raw_scr = si->valuestring;
        }
        const char* norm = normalize_screen_name(raw_scr);
        if (!norm) {
            return make_tool_text_result(id_item, "{\"ok\":false,\"error\":\"invalid_screen\"}", true);
        }
        esp_err_t err = g_cbs.switch_screen(norm);
        char buf[96];
        std::snprintf(buf, sizeof(buf), "{\"ok\":%s,\"screen\":\"%s\"}",
                      err == ESP_OK ? "true" : "false", norm);
        return make_tool_text_result(id_item, buf, err != ESP_OK);
    }

    if (std::strcmp(name, "panel.set_focus_mode") == 0) {
        if (!g_cbs.set_focus_mode) return make_tool_text_result(id_item, "{\"ok\":false}", true);
        bool enabled = true;
        int dur_min = 30;
        if (cJSON_IsObject(args)) {
            const cJSON* ei = cJSON_GetObjectItemCaseSensitive(args, "enabled");
            const cJSON* di = cJSON_GetObjectItemCaseSensitive(args, "duration_min");
            if (cJSON_IsBool(ei)) enabled = cJSON_IsTrue(ei);
            if (cJSON_IsNumber(di)) dur_min = std::clamp(di->valueint, 5, 120);
        }
        esp_err_t err = g_cbs.set_focus_mode(enabled, static_cast<uint32_t>(dur_min) * 60U);
        char buf[112];
        std::snprintf(buf, sizeof(buf), "{\"ok\":%s,\"focus_mode\":%s,\"duration_min\":%d}",
                      err == ESP_OK ? "true" : "false", enabled ? "true" : "false", enabled ? dur_min : 0);
        return make_tool_text_result(id_item, buf, err != ESP_OK);
    }

    if (std::strcmp(name, "panel.set_eyes_expression") == 0) {
        if (!g_cbs.set_eyes_expression) return make_tool_text_result(id_item, "{\"ok\":false}", true);
        const char* emo_str = "happy";
        int style = -1;
        int dur_sec = 8;
        if (cJSON_IsObject(args)) {
            const cJSON* ei = cJSON_GetObjectItemCaseSensitive(args, "emotion");
            const cJSON* si = cJSON_GetObjectItemCaseSensitive(args, "style");
            const cJSON* di = cJSON_GetObjectItemCaseSensitive(args, "duration_sec");
            if (cJSON_IsString(ei) && ei->valuestring && ei->valuestring[0]) emo_str = ei->valuestring;
            if (cJSON_IsString(si) && si->valuestring && si->valuestring[0]) style = parse_eyes_style(si->valuestring);
            if (cJSON_IsNumber(di)) dur_sec = std::clamp(di->valueint, 2, 30);
        }
        XiaozhiEmotion emo = parse_emotion_bilingual(emo_str);
        esp_err_t err = g_cbs.set_eyes_expression(emo, style, static_cast<uint32_t>(dur_sec) * 1000U);
        char buf[128];
        std::snprintf(buf, sizeof(buf), "{\"ok\":%s,\"emotion\":\"%s\",\"style\":\"%s\",\"duration_sec\":%d}",
                      err == ESP_OK ? "true" : "false", emo_str,
                      (style >= 0) ? eyes_style_name(static_cast<uint8_t>(style)) : "unchanged", dur_sec);
        return make_tool_text_result(id_item, buf, err != ESP_OK);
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
        cJSON_AddStringToObject(info, "version", "2.1.0");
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
        if (p) {
            size_t plen = std::strlen(p);
            if (plen >= out_len) {
                ESP_LOGE(TAG, "MCP response truncated! method=%s len=%u >= cap=%u",
                         method, static_cast<unsigned>(plen), static_cast<unsigned>(out_len));
            }
            std::snprintf(out_json, out_len, "%s", p);
            cJSON_free(p);
        }
    }
    cJSON_Delete(root);
    return out_json[0] != '\0';
}
