#include "now_hub.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_now.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lab_now.h"

namespace {

constexpr const char* TAG = "now_hub";
constexpr uint32_t CAPS = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
constexpr size_t MAX_DEVICES = 16;
constexpr int64_t ONLINE_MS = 12000;  // devices announce themselves every 3 s
constexpr int ATTEMPTS = 8;
constexpr TickType_t ACK_WAIT = pdMS_TO_TICKS(60);

struct Received {
    uint8_t mac[6];
    int8_t rssi;
    uint32_t seq;
    char json[LAB_NOW_MAX_JSON + 1];
};

struct Device {
    bool used;
    uint8_t mac[6];
    int8_t rssi;
    int64_t seen_ms;
    char name[40];
    char kind[16];
    char state[LAB_NOW_MAX_JSON + 1];  // cleaned JSON object
};

struct NamedColor {
    const char* name;
    const char* code;
};
// The AI reads codes such as #FFC000 aloud, so it only gets names (same list as pi_assistant).
constexpr NamedColor COLORS[] = {
    {"đỏ", "#FF0000"},  {"cam", "#FF7000"},  {"vàng", "#FFC000"},  {"xanh lá", "#00FF00"},  {"xanh dương", "#0060FF"},
    {"tím", "#8000FF"}, {"hồng", "#FF4090"}, {"trắng", "#FFFFFF"}, {"trắng ấm", "#FFD080"},
};

Device* s_devices = nullptr;             // guarded by s_table
SemaphoreHandle_t s_table = nullptr;
SemaphoreHandle_t s_control = nullptr;   // one command at a time
QueueHandle_t s_hellos = nullptr;
QueueHandle_t s_acks = nullptr;
uint32_t s_seq = 0;

int64_t now_ms() { return esp_timer_get_time() / 1000LL; }

// Copies text from the radio: no control characters or quotes, cut at a character boundary.
void clean_text(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (; *in && n + 1 < cap; ++in) {
        const auto c = static_cast<unsigned char>(*in);
        if (c >= 0x20 && c != 0x7F && c != '"' && c != '\\' && c != '<' && c != '>') out[n++] = *in;
    }
    if ((static_cast<unsigned char>(*in) & 0xC0) == 0x80) {
        while (n > 0 && (static_cast<unsigned char>(out[n - 1]) & 0xC0) == 0x80) --n;
        if (n > 0) --n;
    }
    out[n] = '\0';
}

// Lower case without Vietnamese marks, anything else becomes one space: "Đèn Lab" -> "den lab".
std::string fold(const char* s) {
    std::string out;
    auto* p = reinterpret_cast<const unsigned char*>(s);
    while (*p) {
        uint32_t cp = *p++;
        int more = (cp >= 0xF0) ? 3 : (cp >= 0xE0) ? 2 : (cp >= 0xC0) ? 1 : 0;
        if (more) cp &= 0x3FU >> more;
        while (more-- > 0 && (*p & 0xC0) == 0x80) cp = (cp << 6) | (*p++ & 0x3FU);
        if (cp >= 0x300 && cp <= 0x36F) continue;  // combining mark
        char c = ' ';
        if (cp >= 'A' && cp <= 'Z') c = static_cast<char>(cp + 32);
        else if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) c = static_cast<char>(cp);
        else if (cp >= 0xC0 && cp <= 0xFF) {
            const uint32_t l = cp | 0x20U;
            c = l <= 0xE5 ? 'a' : (l >= 0xE8 && l <= 0xEB) ? 'e' : (l >= 0xEC && l <= 0xEF) ? 'i'
              : (l >= 0xF2 && l <= 0xF6) ? 'o' : (l >= 0xF9 && l <= 0xFC) ? 'u' : l == 0xFD ? 'y' : ' ';
        }
        else if (cp == 0x102 || cp == 0x103 || (cp >= 0x1EA0 && cp <= 0x1EB7)) c = 'a';
        else if (cp == 0x110 || cp == 0x111) c = 'd';
        else if (cp >= 0x1EB8 && cp <= 0x1EC7) c = 'e';
        else if (cp == 0x128 || cp == 0x129 || (cp >= 0x1EC8 && cp <= 0x1ECB)) c = 'i';
        else if (cp == 0x1A0 || cp == 0x1A1 || (cp >= 0x1ECC && cp <= 0x1EE3)) c = 'o';
        else if (cp == 0x168 || cp == 0x169 || cp == 0x1AF || cp == 0x1B0 || (cp >= 0x1EE4 && cp <= 0x1EF1)) c = 'u';
        else if (cp >= 0x1EF2 && cp <= 0x1EF9) c = 'y';
        if (c != ' ' || (!out.empty() && out.back() != ' ')) out.push_back(c);
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// Keeps the plain values of a state: devices are not authenticated and the AI reads this.
bool clean_state(const cJSON* state, char* out, size_t cap) {
    if (!cJSON_IsObject(state)) return false;
    cJSON* res = cJSON_CreateObject();
    const cJSON* it = nullptr;
    cJSON_ArrayForEach(it, state) {
        char key[20], text[28];
        clean_text(it->string ? it->string : "", key, sizeof(key));
        if (!key[0] || cJSON_HasObjectItem(res, key)) continue;
        if (cJSON_IsBool(it)) {
            cJSON_AddBoolToObject(res, key, cJSON_IsTrue(it));
        } else if (cJSON_IsNumber(it)) {
            cJSON_AddNumberToObject(res, key, it->valuedouble);
        } else if (cJSON_IsString(it)) {
            clean_text(it->valuestring, text, sizeof(text));
            cJSON_AddStringToObject(res, key, text);
        }
    }
    const bool ok = cJSON_PrintPreallocated(res, out, static_cast<int>(cap), 0);
    cJSON_Delete(res);
    if (!ok) std::snprintf(out, cap, "{}");
    return true;
}

void on_receive(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
    LabNowHeader head;
    if (len < static_cast<int>(sizeof(head)) || len > LAB_NOW_MAX_FRAME) return;
    std::memcpy(&head, data, sizeof(head));
    if (std::memcmp(head.magic, "LAB1", 4) != 0 || (head.type != LAB_HELLO && head.type != LAB_ACK)) return;
    Received r = {};
    std::memcpy(r.mac, info->src_addr, 6);
    r.rssi = static_cast<int8_t>(info->rx_ctrl->rssi);
    r.seq = head.seq;
    std::memcpy(r.json, data + sizeof(head), len - sizeof(head));
    xQueueSend(head.type == LAB_ACK ? s_acks : s_hellos, &r, 0);
}

void handle_hello(const Received& r) {
    cJSON* root = cJSON_Parse(r.json);
    const cJSON* name = cJSON_GetObjectItemCaseSensitive(root, "name");
    const cJSON* kind = cJSON_GetObjectItemCaseSensitive(root, "kind");
    Device d = {};
    d.used = true;
    std::memcpy(d.mac, r.mac, 6);
    d.rssi = r.rssi;
    d.seen_ms = now_ms();
    if (cJSON_IsString(name)) clean_text(name->valuestring, d.name, sizeof(d.name));
    if (cJSON_IsString(kind)) clean_text(kind->valuestring, d.kind, sizeof(d.kind));
    const bool ok = clean_state(cJSON_GetObjectItemCaseSensitive(root, "state"), d.state, sizeof(d.state));
    cJSON_Delete(root);
    if (!ok || !d.name[0]) return;

    xSemaphoreTake(s_table, portMAX_DELAY);
    Device* slot = nullptr;
    bool known = false;
    for (size_t i = 0; i < MAX_DEVICES && !known; ++i) {
        Device& e = s_devices[i];
        if (e.used && std::memcmp(e.mac, d.mac, 6) == 0) {
            slot = &e;
            known = true;
        } else if (!e.used) {
            if (!slot || slot->used) slot = &e;
        } else if (d.seen_ms - e.seen_ms > ONLINE_MS && (!slot || (slot->used && e.seen_ms < slot->seen_ms))) {
            slot = &e;  // table full: the longest silent device gives way
        }
    }
    const bool back = known && d.seen_ms - slot->seen_ms > ONLINE_MS;
    if (slot) *slot = d;
    xSemaphoreGive(s_table);

    if (!known || back) {
        ESP_LOGI(TAG, "%s: '%s' (%s) " MACSTR " %ddBm %s", !slot ? "Table full, ignored" : back ? "Back" : "New device",
                 d.name, d.kind, MAC2STR(d.mac), d.rssi, d.state);
    }
}

uint8_t current_channel() {
    uint8_t ch = 0;
    wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
    esp_wifi_get_channel(&ch, &second);
    return ch;
}

void hub_task(void*) {
    static Received r;
    uint8_t warned = 0;
    while (true) {
        if (xQueueReceive(s_hellos, &r, pdMS_TO_TICKS(10000)) == pdTRUE) {
            handle_hello(r);
            continue;
        }
        const uint8_t ch = current_channel();  // decided by the router
        if (ch != LAB_NOW_CHANNEL && ch != warned) {
            ESP_LOGW(TAG, "Wi-Fi is on channel %u but the lab devices use channel %d: they cannot be reached", ch,
                     LAB_NOW_CHANNEL);
        }
        warned = ch;
    }
}

// Repeats the command with the same seq until the device answers with its new state.
bool deliver(const uint8_t mac[6], const char* json, Received* ack) {
    esp_now_peer_info_t peer = {};
    std::memcpy(peer.peer_addr, mac, 6);
    peer.ifidx = WIFI_IF_STA;
    if (esp_now_add_peer(&peer) != ESP_OK) return false;

    uint8_t frame[LAB_NOW_MAX_FRAME];
    const LabNowHeader head = {{'L', 'A', 'B', '1'}, LAB_CMD, ++s_seq};
    const size_t n = std::strlen(json);
    std::memcpy(frame, &head, sizeof(head));
    std::memcpy(frame + sizeof(head), json, n);
    bool ok = false;
    for (int i = 0; i < ATTEMPTS && !ok; ++i) {
        esp_now_send(mac, frame, sizeof(head) + n);
        const TickType_t start = xTaskGetTickCount();
        TickType_t waited = 0;
        while (!ok && waited < ACK_WAIT && xQueueReceive(s_acks, ack, ACK_WAIT - waited) == pdTRUE) {
            ok = ack->seq == head.seq && std::memcmp(ack->mac, mac, 6) == 0;
            waited = xTaskGetTickCount() - start;
        }
    }
    esp_now_del_peer(mac);
    return ok;
}

// The state as the AI sees it, with color names instead of codes.
cJSON* state_for_ai(const char* json) {
    cJSON* state = cJSON_Parse(json);
    const cJSON* color = cJSON_GetObjectItemCaseSensitive(state, "color");
    if (cJSON_IsString(color)) {
        for (const NamedColor& c : COLORS) {
            if (std::strcmp(c.code, color->valuestring) == 0) {
                cJSON_ReplaceItemInObjectCaseSensitive(state, "color", cJSON_CreateString(c.name));
                break;
            }
        }
    }
    return state ? state : cJSON_CreateObject();
}

// Finds a device by name: exact match first, then one name containing the other.
bool find_device(const char* wanted_name, Device* out, std::string* error) {
    const std::string wanted = fold(wanted_name);
    const Device* exact = nullptr;
    const Device* part = nullptr;
    int exact_n = 0, part_n = 0;
    std::string known;
    xSemaphoreTake(s_table, portMAX_DELAY);
    for (size_t i = 0; i < MAX_DEVICES; ++i) {
        const Device& d = s_devices[i];
        if (!d.used) continue;
        known += (known.empty() ? "" : ", ") + std::string(d.name);
        const std::string name = fold(d.name);
        if (wanted.empty() || name.empty()) continue;
        if (name == wanted) {
            exact = &d;
            ++exact_n;
        } else if (name.find(wanted) != std::string::npos || wanted.find(name) != std::string::npos) {
            part = &d;
            ++part_n;
        }
    }
    const int n = exact_n ? exact_n : part_n;
    if (n == 1) *out = exact_n ? *exact : *part;
    xSemaphoreGive(s_table);
    if (n == 1) return true;
    *error = (n > 1 ? "Có nhiều thiết bị trùng tên. Hiện có: " : "Không tìm thấy thiết bị. Hiện có: ") +
             (known.empty() ? std::string("chưa có thiết bị nào") : known);
    return false;
}

// Turns the request into the wanted state, or explains what is wrong with it.
std::string build_changes(const cJSON* args, const cJSON* state, cJSON* changes) {
    auto has = [state](const char* k) { return cJSON_GetObjectItemCaseSensitive(state, k) != nullptr; };
    auto given = [args](const char* k) -> const cJSON* {
        const cJSON* it = cJSON_GetObjectItemCaseSensitive(args, k);
        const bool empty = !it || cJSON_IsNull(it) || (cJSON_IsString(it) && !it->valuestring[0]);
        return empty ? nullptr : it;
    };
    if (const cJSON* on = given("on")) {
        if (!cJSON_IsBool(on)) return "'on' phải là true hoặc false";
        if (!has("on")) return "Thiết bị này không bật/tắt được";
        cJSON_AddBoolToObject(changes, "on", cJSON_IsTrue(on));
    }
    if (const cJSON* b = given("brightness")) {
        if (!cJSON_IsNumber(b) || b->valuedouble < 1 || b->valuedouble > 100) return "Độ sáng phải từ 1 đến 100";
        if (!has("brightness")) return "Thiết bị này không chỉnh được độ sáng";
        cJSON_AddNumberToObject(changes, "brightness", std::round(b->valuedouble));
    }
    if (const cJSON* c = given("color")) {
        if (!has("color")) return "Thiết bị này không đổi được màu";
        std::string wanted = cJSON_IsString(c) ? fold(c->valuestring) : "";
        if (wanted.rfind("mau ", 0) == 0) wanted.erase(0, 4);
        const char* code = nullptr;
        for (const NamedColor& n : COLORS) {
            if (fold(n.name) == wanted) code = n.code;
        }
        if (!code) return "Không có màu này. Có: đỏ, cam, vàng, xanh lá, xanh dương, tím, hồng, trắng, trắng ấm";
        cJSON_AddStringToObject(changes, "color", code);
    }
    // Changing how a light looks means it should be lit.
    if (cJSON_GetArraySize(changes) > 0 && !cJSON_HasObjectItem(changes, "on") && has("on")) {
        cJSON_AddBoolToObject(changes, "on", 1);
    }
    if (const cJSON* f = given("field")) {
        const cJSON* v = given("value");
        const cJSON* cur = cJSON_IsString(f) ? cJSON_GetObjectItemCaseSensitive(state, f->valuestring) : nullptr;
        if (!cur) return "Thiết bị không có mục này trong 'state'";
        if (!v) return "Thiếu 'value'";
        const char* key = f->valuestring;
        cJSON_DeleteItemFromObjectCaseSensitive(changes, key);
        // The device's own value tells the type; the AI often sends numbers as text.
        if (cJSON_IsBool(cur)) {
            const bool text = cJSON_IsString(v);
            if (!cJSON_IsBool(v) && !(text && (!std::strcmp(v->valuestring, "true") || !std::strcmp(v->valuestring, "false")))) {
                return "'value' phải là true hoặc false";
            }
            cJSON_AddBoolToObject(changes, key, text ? v->valuestring[0] == 't' : cJSON_IsTrue(v));
        } else if (cJSON_IsNumber(cur)) {
            char* end = nullptr;
            const double num = cJSON_IsNumber(v) ? v->valuedouble : cJSON_IsString(v) ? std::strtod(v->valuestring, &end) : NAN;
            if (!std::isfinite(num) || (end && *end)) return "'value' phải là số";
            cJSON_AddNumberToObject(changes, key, num);
        } else {
            if (!cJSON_IsString(v)) return "'value' phải là chữ";
            cJSON_AddStringToObject(changes, key, v->valuestring);
        }
    }
    return cJSON_GetArraySize(changes) > 0 ? "" : "Chưa có thay đổi nào: cần on, brightness, color hoặc field + value";
}

bool finish(cJSON* res, bool ok, const std::string& error, char* out, size_t out_len) {
    cJSON_AddBoolToObject(res, "ok", ok);
    if (!ok) cJSON_AddStringToObject(res, "error", error.c_str());
    if (!cJSON_PrintPreallocated(res, out, static_cast<int>(out_len), 0)) {
        std::snprintf(out, out_len, "{\"ok\":false}");
        ok = false;
    }
    cJSON_Delete(res);
    return ok;
}

}  // namespace

esp_err_t now_hub_init(void) {
    if (s_devices) return ESP_OK;
    auto* devices = static_cast<Device*>(heap_caps_calloc(MAX_DEVICES, sizeof(Device), CAPS));
    s_table = xSemaphoreCreateMutex();
    s_control = xSemaphoreCreateMutex();
    s_hellos = xQueueCreateWithCaps(8, sizeof(Received), CAPS);
    s_acks = xQueueCreateWithCaps(4, sizeof(Received), CAPS);
    if (!devices || !s_table || !s_control || !s_hellos || !s_acks) return ESP_ERR_NO_MEM;
    s_seq = esp_random();  // a device must not take us for a repeat after a restart

    esp_err_t err = esp_now_init();
    if (err == ESP_OK) err = esp_now_register_recv_cb(on_receive);
    if (err != ESP_OK) return err;
    s_devices = devices;
    if (xTaskCreatePinnedToCoreWithCaps(hub_task, "now_hub", 4096, nullptr, 3, nullptr, 0, CAPS) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "ESP-NOW hub ready, channel %u", current_channel());
    return ESP_OK;
}

size_t now_hub_online_count(void) {
    if (!s_devices) return 0;
    size_t n = 0;
    const int64_t now = now_ms();
    xSemaphoreTake(s_table, portMAX_DELAY);
    for (size_t i = 0; i < MAX_DEVICES; ++i) n += s_devices[i].used && now - s_devices[i].seen_ms <= ONLINE_MS;
    xSemaphoreGive(s_table);
    return n;
}

bool now_hub_list(char* out, size_t out_len) {
    cJSON* res = cJSON_CreateObject();
    if (!s_devices) return finish(res, false, "ESP-NOW chưa chạy", out, out_len);
    cJSON* arr = cJSON_AddArrayToObject(res, "devices");
    const int64_t now = now_ms();
    xSemaphoreTake(s_table, portMAX_DELAY);
    for (size_t i = 0; i < MAX_DEVICES; ++i) {
        const Device& d = s_devices[i];
        if (!d.used) continue;
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", d.name);
        cJSON_AddStringToObject(o, "kind", d.kind);
        cJSON_AddBoolToObject(o, "online", now - d.seen_ms <= ONLINE_MS);
        cJSON_AddItemToObject(o, "state", state_for_ai(d.state));
        cJSON_AddItemToArray(arr, o);
    }
    xSemaphoreGive(s_table);
    return finish(res, true, "", out, out_len);
}

bool now_hub_control(const char* args_json, char* out, size_t out_len) {
    cJSON* res = cJSON_CreateObject();
    if (!s_devices) return finish(res, false, "ESP-NOW chưa chạy", out, out_len);

    cJSON* args = cJSON_Parse(args_json ? args_json : "");
    const cJSON* name = cJSON_GetObjectItemCaseSensitive(args, "device");
    Device d = {};
    std::string error;
    bool ok = find_device(cJSON_IsString(name) ? name->valuestring : "", &d, &error);
    if (ok) {
        cJSON* state = cJSON_Parse(d.state);
        cJSON* changes = cJSON_CreateObject();
        char json[LAB_NOW_MAX_JSON + 1];
        error = build_changes(args, state, changes);
        if (error.empty() && !cJSON_PrintPreallocated(changes, json, sizeof(json), 0)) error = "Lệnh quá dài";
        cJSON_Delete(changes);
        cJSON_Delete(state);
        ok = error.empty();
        if (ok) {
            Received ack = {};
            xSemaphoreTake(s_control, portMAX_DELAY);
            xQueueReset(s_acks);
            ok = deliver(d.mac, json, &ack);
            xSemaphoreGive(s_control);
            ESP_LOGI(TAG, "'%s' <- %s: %s", d.name, json, ok ? "ok" : "no answer");
            if (ok) {
                cJSON* got = cJSON_Parse(ack.json);
                xSemaphoreTake(s_table, portMAX_DELAY);
                for (size_t i = 0; i < MAX_DEVICES; ++i) {
                    Device& e = s_devices[i];
                    if (!e.used || std::memcmp(e.mac, d.mac, 6) != 0) continue;
                    if (clean_state(got, e.state, sizeof(e.state))) std::memcpy(d.state, e.state, sizeof(d.state));
                    e.seen_ms = now_ms();
                }
                xSemaphoreGive(s_table);
                cJSON_Delete(got);
                cJSON_AddStringToObject(res, "device", d.name);
                cJSON_AddItemToObject(res, "state", state_for_ai(d.state));
            } else {
                error = std::string("'") + d.name + "' không phản hồi, lệnh CHƯA được thực hiện";
            }
        }
    }
    cJSON_Delete(args);
    return finish(res, ok, error, out, out_len);
}
