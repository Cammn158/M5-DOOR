#include "api_handlers.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "board_hal.h"
#include "cJSON.h"
#include "door_service.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "ui_lcd_bridge.h"
#include "wifi_dual_manager.h"
#include "xiaozhi_bridge.h"

namespace {

constexpr const char* TAG = "api_handlers";
constexpr size_t MAX_JSON_BODY = 8192;
constexpr size_t MAX_OTA_BYTES = 4 * 1024 * 1024;
constexpr size_t OTA_CHUNK_SIZE = 4096;

void copy_str(char* dst, size_t dst_size, const char* src) {
    if (!dst || dst_size == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strnlen(src, dst_size - 1);
    if (len > 0) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
}

esp_err_t send_json_str(httpd_req_t* req, const char* status, const char* json) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

esp_err_t send_cjson(httpd_req_t* req, const char* status, cJSON* root) {
    if (!root) {
        return send_json_str(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"oom\"}");
    }
    char* printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!printed) {
        return send_json_str(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"oom\"}");
    }
    esp_err_t err = send_json_str(req, status, printed);
    cJSON_free(printed);
    return err;
}

esp_err_t send_error_json(httpd_req_t* req, const char* status, const char* code, const char* msg) {
    cJSON* root = cJSON_CreateObject();
    if (!root) {
        return send_json_str(req, status, "{\"ok\":false}");
    }
    cJSON_AddBoolToObject(root, "ok", false);
    if (code) {
        cJSON_AddStringToObject(root, "error", code);
    }
    if (msg) {
        cJSON_AddStringToObject(root, "message", msg);
    }
    return send_cjson(req, status, root);
}

void get_client_ip(httpd_req_t* req, char* out_ip, size_t out_len) {
    copy_str(out_ip, out_len, "0.0.0.0");
    int sock = httpd_req_to_sockfd(req);
    if (sock < 0) {
        return;
    }
    struct sockaddr_storage addr = {};
    socklen_t addr_len = sizeof(addr);
    if (getpeername(sock, reinterpret_cast<struct sockaddr*>(&addr), &addr_len) == 0) {
        if (addr.ss_family == AF_INET) {
            auto* s4 = reinterpret_cast<struct sockaddr_in*>(&addr);
            inet_ntop(AF_INET, &s4->sin_addr, out_ip, static_cast<socklen_t>(out_len));
#if CONFIG_LWIP_IPV6
        } else if (addr.ss_family == AF_INET6) {
            auto* s6 = reinterpret_cast<struct sockaddr_in6*>(&addr);
            inet_ntop(AF_INET6, &s6->sin6_addr, out_ip, static_cast<socklen_t>(out_len));
#endif
        }
    }
}

bool require_admin(httpd_req_t* req, char* out_cookie = nullptr, size_t cookie_len = 0) {
    char cookie_buf[256] = "";
    if (httpd_req_get_hdr_value_str(req, "Cookie", cookie_buf, sizeof(cookie_buf)) != ESP_OK) {
        cookie_buf[0] = '\0';
    }
    if (out_cookie && cookie_len > 0) {
        copy_str(out_cookie, cookie_len, cookie_buf);
    }
    if (!door_admin_validate_session(cookie_buf)) {
        send_error_json(req, "401 Unauthorized", "unauthorized", "Phien dang nhap het han hoac khong hop le");
        return false;
    }
    return true;
}

esp_err_t read_req_body(httpd_req_t* req, size_t max_len, char** out_buf) {
    *out_buf = nullptr;
    if (req->content_len == 0) {
        auto* empty = static_cast<char*>(calloc(1, 1));
        if (!empty) {
            return ESP_ERR_NO_MEM;
        }
        *out_buf = empty;
        return ESP_OK;
    }
    if (req->content_len > max_len) {
        return ESP_ERR_INVALID_SIZE;
    }
    auto* buf = static_cast<char*>(malloc(req->content_len + 1));
    if (!buf) {
        return ESP_ERR_NO_MEM;
    }
    size_t received = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, buf + received, req->content_len - received);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            free(buf);
            return ESP_FAIL;
        }
        received += static_cast<size_t>(r);
    }
    buf[received] = '\0';
    *out_buf = buf;
    return ESP_OK;
}

cJSON* parse_req_json(httpd_req_t* req, bool allow_empty = false) {
    char* body = nullptr;
    esp_err_t err = read_req_body(req, MAX_JSON_BODY, &body);
    if (err != ESP_OK) {
        return nullptr;
    }
    if (body[0] == '\0') {
        free(body);
        return allow_empty ? cJSON_CreateObject() : nullptr;
    }
    cJSON* root = cJSON_Parse(body);
    free(body);
    return root;
}

void schedule_reboot_500ms(void) {
    esp_timer_handle_t timer = nullptr;
    esp_timer_create_args_t args = {};
    args.callback = [](void*) { esp_restart(); };
    args.name = "reboot_tmr";
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_once(timer, 500000ULL);
    } else {
        esp_restart();
    }
}

void format_tm_iso(const struct tm* tm_val, char* out, size_t out_len) {
    if (!tm_val || !out || out_len == 0) {
        return;
    }
    auto clamp_u = [](int v, int max_v) -> unsigned {
        if (v < 0) return 0U;
        if (v > max_v) return static_cast<unsigned>(max_v);
        return static_cast<unsigned>(v);
    };
    snprintf(out, out_len, "%04u-%02u-%02uT%02u:%02u:%02u",
             clamp_u(tm_val->tm_year + 1900, 9999),
             clamp_u(tm_val->tm_mon + 1, 99),
             clamp_u(tm_val->tm_mday, 99),
             clamp_u(tm_val->tm_hour, 99),
             clamp_u(tm_val->tm_min, 99),
             clamp_u(tm_val->tm_sec, 99));
}

// ============================================================================
// Public Endpoints
// ============================================================================

esp_err_t handle_get_status(httpd_req_t* req) {
    DoorStatus st = door_get_status();

    char sta_ip[16] = "";
    char ap_ip[16] = "";
    wifi_dual_get_ips(sta_ip, sizeof(sta_ip), ap_ip, sizeof(ap_ip));
    bool sta_conn = st.sta_connected || wifi_dual_is_sta_connected();

    char rtc_iso[32] = "";
    if (st.rtc_iso[0] != '\0') {
        copy_str(rtc_iso, sizeof(rtc_iso), st.rtc_iso);
    } else {
        struct tm tm_now = {};
        if (board_rtc_get(&tm_now) == ESP_OK) {
            format_tm_iso(&tm_now, rtc_iso, sizeof(rtc_iso));
        }
    }

    uint8_t xz_state = static_cast<uint8_t>(xiaozhi_get_state());

    cJSON* root = cJSON_CreateObject();
    if (!root) {
        return send_json_str(req, "500 Internal Server Error", "{\"ok\":false}");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "rtc_iso", rtc_iso);
    cJSON_AddBoolToObject(root, "allowed", st.allowed_now);
    cJSON_AddBoolToObject(root, "lockdown", st.lockdown);

    cJSON* sched = cJSON_AddObjectToObject(root, "schedule_today");
    cJSON_AddBoolToObject(sched, "enabled", st.today.enabled);
    cJSON_AddNumberToObject(sched, "open_hhmm", st.today.open_hhmm);
    cJSON_AddNumberToObject(sched, "close_hhmm", st.today.close_hhmm);

    cJSON_AddBoolToObject(root, "sta_connected", sta_conn);
    cJSON_AddStringToObject(root, "sta_ip", (st.sta_ip[0] != '\0') ? st.sta_ip : sta_ip);
    cJSON_AddStringToObject(root, "ap_ip", (st.ap_ip[0] != '\0') ? st.ap_ip : ap_ip);
    cJSON_AddBoolToObject(root, "xiaozhi_connected", xiaozhi_get_link() == XiaozhiLink::Online);
    cJSON_AddNumberToObject(root, "xiaozhi_state", xz_state);
    cJSON_AddBoolToObject(root, "pin_configured", st.pin_configured);
    cJSON_AddBoolToObject(root, "must_change_admin_pass", st.must_change_admin_pass);
    cJSON_AddNumberToObject(root, "rate_lock_remaining_sec", st.rate_lock_remaining_sec);
    cJSON_AddBoolToObject(root, "latched_open", st.latched_open);
    cJSON_AddBoolToObject(root, "latch_mode", st.latch_mode);
    cJSON_AddBoolToObject(root, "hub_enabled", st.hub_enabled);
    cJSON_AddBoolToObject(root, "hub_online", st.hub_online);

    cJSON* face_cam = cJSON_AddObjectToObject(root, "face_cam");
    cJSON_AddBoolToObject(face_cam, "online", st.cam_online);
    cJSON_AddBoolToObject(face_cam, "auto_unlock", st.face_auto_unlock);
    cJSON_AddNumberToObject(face_cam, "enrolled_count", st.enrolled_faces);

    return send_cjson(req, "200 OK", root);
}

esp_err_t handle_post_door_unlock(httpd_req_t* req) {
    cJSON* body = parse_req_json(req);
    if (!body) {
        return send_error_json(req, "400 Bad Request", "invalid_json", "Du lieu JSON khong hop le");
    }
    const cJSON* pin_item = cJSON_GetObjectItemCaseSensitive(body, "pin");
    if (!cJSON_IsString(pin_item) || !pin_item->valuestring) {
        cJSON_Delete(body);
        return send_error_json(req, "400 Bad Request", "missing_pin", "Vui long nhap ma PIN");
    }

    char pin[PIN_MAX_LEN + 2] = "";
    copy_str(pin, sizeof(pin), pin_item->valuestring);
    bool want_lock = false;
    const cJSON* act_item = cJSON_GetObjectItemCaseSensitive(body, "action");
    if (cJSON_IsString(act_item) && act_item->valuestring &&
        strcmp(act_item->valuestring, "lock") == 0) {
        want_lock = true;
    }
    cJSON_Delete(body);

    char ip[48] = "";
    get_client_ip(req, ip, sizeof(ip));

    uint32_t lockout_sec = 0;
    esp_err_t err = want_lock ? door_lock_with_pin(pin, ip, &lockout_sec)
                              : door_unlock_with_pin(pin, ip, &lockout_sec);
    memset(pin, 0, sizeof(pin));

    if (err == ESP_OK) {
        return send_json_str(req, "200 OK",
                             want_lock ? "{\"ok\":true,\"latched_open\":false,\"message\":\"Da khoa cua\"}"
                                       : (door_is_latched_open()
                                              ? "{\"ok\":true,\"latched_open\":true,\"message\":\"Da mo cua (giu mo toi het gio)\"}"
                                              : "{\"ok\":true,\"latched_open\":false,\"message\":\"Da mo cua\"}"));
    }
    if (err == ERR_PIN_NOT_SET) {
        return send_error_json(req, "403 Forbidden", "pin_not_configured", "PIN not configured");
    }
    if (lockout_sec > 0) {
        cJSON* resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", false);
        cJSON_AddStringToObject(resp, "error", "rate_limited");
        cJSON_AddNumberToObject(resp, "lockout_sec", lockout_sec);
        cJSON_AddStringToObject(resp, "message", "Nhap sai qua nhieu lan, vui long doi");
        return send_cjson(req, "429 Too Many Requests", resp);
    }
    if (err == ESP_ERR_INVALID_STATE
#ifdef ESP_ERR_NOT_ALLOWED
        || err == ESP_ERR_NOT_ALLOWED
#endif
    ) {
        return send_error_json(req, "403 Forbidden", "outside_hours_or_lockdown",
                               "Ngoai gio mo cua hoac dang khoa khan cap");
    }
    return send_error_json(req, "403 Forbidden", "invalid_pin", "Ma PIN khong dung");
}

esp_err_t handle_post_door_bell(httpd_req_t* req) {
    cJSON* body = parse_req_json(req, true);
    char msg[64] = "";
    if (body) {
        const cJSON* m = cJSON_GetObjectItemCaseSensitive(body, "message");
        if (cJSON_IsString(m) && m->valuestring) {
            copy_str(msg, sizeof(msg), m->valuestring);
        }
        cJSON_Delete(body);
    }

    esp_err_t err = door_ring_bell("web_portal", msg[0] ? msg : "Khach bam chuong cua");
    if (err == ESP_OK) {
        return send_json_str(req, "200 OK", "{\"ok\":true,\"message\":\"Da rung chuong cua\"}");
    }
    return send_error_json(req, "429 Too Many Requests", "bell_cooldown",
                           "Chuong cua dang trong thoi gian cho (15s)");
}

esp_err_t handle_post_admin_login(httpd_req_t* req) {
    cJSON* body = parse_req_json(req);
    if (!body) {
        return send_error_json(req, "400 Bad Request", "invalid_json", "Du lieu JSON khong hop le");
    }
    const cJSON* u = cJSON_GetObjectItemCaseSensitive(body, "username");
    const cJSON* p = cJSON_GetObjectItemCaseSensitive(body, "password");
    if (!cJSON_IsString(u) || !u->valuestring || !cJSON_IsString(p) || !p->valuestring) {
        cJSON_Delete(body);
        return send_error_json(req, "400 Bad Request", "missing_credentials", "Thieu ten dang nhap hoac mat khau");
    }

    char user[32] = "";
    char pass[65] = "";
    copy_str(user, sizeof(user), u->valuestring);
    copy_str(pass, sizeof(pass), p->valuestring);
    cJSON_Delete(body);

    char ip[48] = "";
    get_client_ip(req, ip, sizeof(ip));

    char sid[96] = "";
    uint32_t lockout_sec = 0;
    bool must_change = false;
    esp_err_t err = door_admin_login(user, pass, ip, sid, sizeof(sid), &lockout_sec, &must_change);
    memset(pass, 0, sizeof(pass));

    if (err == ESP_OK) {
        char cookie_hdr[160] = "";
        snprintf(cookie_hdr, sizeof(cookie_hdr),
                 "sid=%s; HttpOnly; SameSite=Lax; Path=/; Max-Age=%lu",
                 sid, static_cast<unsigned long>(SESSION_TTL_SEC));
        httpd_resp_set_hdr(req, "Set-Cookie", cookie_hdr);

        cJSON* resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddBoolToObject(resp, "must_change_password", must_change);
        return send_cjson(req, "200 OK", resp);
    }

    if (lockout_sec > 0) {
        cJSON* resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", false);
        cJSON_AddStringToObject(resp, "error", "rate_limited");
        cJSON_AddNumberToObject(resp, "lockout_sec", lockout_sec);
        cJSON_AddStringToObject(resp, "message", "Dang nhap sai qua nhieu lan");
        return send_cjson(req, "429 Too Many Requests", resp);
    }

    return send_error_json(req, "401 Unauthorized", "invalid_credentials", "Sai tai khoan hoac mat khau");
}

// ============================================================================
// Admin Endpoints (all enforce door_admin_validate_session)
// ============================================================================

esp_err_t handle_post_admin_logout(httpd_req_t* req) {
    char cookie[256] = "";
    if (!require_admin(req, cookie, sizeof(cookie))) {
        return ESP_OK;
    }
    door_admin_logout(cookie);
    httpd_resp_set_hdr(req, "Set-Cookie", "sid=; HttpOnly; SameSite=Lax; Path=/; Max-Age=0");
    return send_json_str(req, "200 OK", "{\"ok\":true}");
}

esp_err_t handle_get_admin_wifi(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    WifiConfig cfg = {};
    if (door_get_wifi_config(&cfg) != ESP_OK) {
        return send_error_json(req, "500 Internal Server Error", "config_read_failed", nullptr);
    }

    bool do_scan = true;
    char query[64] = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val[8] = "";
        if (httpd_query_key_value(query, "scan", val, sizeof(val)) == ESP_OK && strcmp(val, "0") == 0) {
            do_scan = false;
        }
    }

    char sta_ip[16] = "";
    char ap_ip[16] = "";
    wifi_dual_get_ips(sta_ip, sizeof(sta_ip), ap_ip, sizeof(ap_ip));

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "sta_ssid", cfg.sta_ssid);
    cJSON_AddBoolToObject(root, "sta_pass_set", cfg.sta_pass[0] != '\0');
    cJSON_AddBoolToObject(root, "sta_enabled", cfg.sta_enabled);
    cJSON_AddBoolToObject(root, "sta_connected", wifi_dual_is_sta_connected());
    cJSON_AddStringToObject(root, "sta_ip", sta_ip);
    cJSON_AddStringToObject(root, "ap_ssid", cfg.ap_ssid);
    cJSON_AddBoolToObject(root, "ap_pass_set", cfg.ap_pass[0] != '\0');
    cJSON_AddNumberToObject(root, "ap_mode", cfg.ap_mode);
    cJSON_AddStringToObject(root, "ap_ip", ap_ip);

    cJSON* scan_arr = cJSON_AddArrayToObject(root, "scan");
    if (do_scan) {
        constexpr size_t MAX_SCAN = 16;
        auto* list = static_cast<WifiScanEntry*>(calloc(MAX_SCAN, sizeof(WifiScanEntry)));
        size_t count = 0;
        if (list) {
            if (wifi_dual_scan(list, MAX_SCAN, &count) == ESP_OK) {
                for (size_t i = 0; i < count; ++i) {
                    if (list[i].ssid[0] == '\0') {
                        continue;
                    }
                    cJSON* item = cJSON_CreateObject();
                    cJSON_AddStringToObject(item, "ssid", list[i].ssid);
                    cJSON_AddNumberToObject(item, "rssi", list[i].rssi);
                    cJSON_AddNumberToObject(item, "authmode", list[i].authmode);
                    cJSON_AddItemToArray(scan_arr, item);
                }
            }
            free(list);
        }
    }

    return send_cjson(req, "200 OK", root);
}

esp_err_t handle_put_admin_wifi(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    cJSON* body = parse_req_json(req);
    if (!body) {
        return send_error_json(req, "400 Bad Request", "invalid_json", "Du lieu JSON khong hop le");
    }

    WifiConfig cfg = {};
    door_get_wifi_config(&cfg);

    const cJSON* sta_ssid = cJSON_GetObjectItemCaseSensitive(body, "sta_ssid");
    const cJSON* sta_pass = cJSON_GetObjectItemCaseSensitive(body, "sta_pass");
    const cJSON* sta_open = cJSON_GetObjectItemCaseSensitive(body, "sta_open");
    const cJSON* sta_en = cJSON_GetObjectItemCaseSensitive(body, "sta_enabled");
    const cJSON* ap_ssid = cJSON_GetObjectItemCaseSensitive(body, "ap_ssid");
    const cJSON* ap_pass = cJSON_GetObjectItemCaseSensitive(body, "ap_pass");
    const cJSON* ap_mode = cJSON_GetObjectItemCaseSensitive(body, "ap_mode");

    if (cJSON_IsString(sta_ssid) && sta_ssid->valuestring) {
        copy_str(cfg.sta_ssid, sizeof(cfg.sta_ssid), sta_ssid->valuestring);
    }
    if (cJSON_IsBool(sta_open) && cJSON_IsTrue(sta_open)) {
        copy_str(cfg.sta_pass, sizeof(cfg.sta_pass), WIFI_PASS_CLEAR_TOKEN);
    } else if (cJSON_IsString(sta_pass) && sta_pass->valuestring &&
               strcmp(sta_pass->valuestring, "***") != 0 && sta_pass->valuestring[0] != '\0') {
        copy_str(cfg.sta_pass, sizeof(cfg.sta_pass), sta_pass->valuestring);
    } else if (cJSON_IsString(sta_pass) && sta_pass->valuestring && strcmp(sta_pass->valuestring, "***") == 0) {
        copy_str(cfg.sta_pass, sizeof(cfg.sta_pass), "***");  // Explicitly keep existing
    } else {
        cfg.sta_pass[0] = '\0';  // Keep if SSID unchanged; clear if SSID changed
    }

    if (cJSON_IsBool(sta_en)) {
        cfg.sta_enabled = cJSON_IsTrue(sta_en);
    }
    if (cJSON_IsString(ap_ssid) && ap_ssid->valuestring && ap_ssid->valuestring[0] != '\0') {
        copy_str(cfg.ap_ssid, sizeof(cfg.ap_ssid), ap_ssid->valuestring);
    }
    if (cJSON_IsString(ap_pass) && ap_pass->valuestring &&
        strcmp(ap_pass->valuestring, "***") != 0 && ap_pass->valuestring[0] != '\0') {
        copy_str(cfg.ap_pass, sizeof(cfg.ap_pass), ap_pass->valuestring);
    } else {
        cfg.ap_pass[0] = '\0';  // Empty keeps existing per contract
    }
    if (cJSON_IsNumber(ap_mode)) {
        int m = ap_mode->valueint;
        if (m >= 0 && m <= 2) {
            cfg.ap_mode = static_cast<uint8_t>(m);
        }
    }
    cJSON_Delete(body);

    esp_err_t err = door_set_wifi_config(&cfg);
    if (err != ESP_OK) {
        return send_error_json(req, "400 Bad Request", "save_failed", "Luu cau hinh Wi-Fi that bai");
    }

    // Re-read full config (including preserved passwords) before applying
    door_get_wifi_config(&cfg);
    wifi_dual_apply_config(&cfg);
    return send_json_str(req, "200 OK", "{\"ok\":true}");
}

esp_err_t handle_get_admin_schedule(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    DaySchedule days[7] = {};
    bool lockdown = false;
    if (door_get_schedule(days, &lockdown) != ESP_OK) {
        return send_error_json(req, "500 Internal Server Error", "read_failed", nullptr);
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "lockdown", lockdown);
    cJSON* arr = cJSON_AddArrayToObject(root, "days");
    for (int i = 0; i < 7; ++i) {
        cJSON* d = cJSON_CreateObject();
        cJSON_AddBoolToObject(d, "enabled", days[i].enabled);
        cJSON_AddNumberToObject(d, "open_hhmm", days[i].open_hhmm);
        cJSON_AddNumberToObject(d, "close_hhmm", days[i].close_hhmm);
        cJSON_AddItemToArray(arr, d);
    }
    return send_cjson(req, "200 OK", root);
}

esp_err_t handle_put_admin_schedule(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    cJSON* body = parse_req_json(req);
    if (!body) {
        return send_error_json(req, "400 Bad Request", "invalid_json", "Du lieu JSON khong hop le");
    }

    DaySchedule days[7] = {};
    bool lockdown = false;
    door_get_schedule(days, &lockdown);

    const cJSON* ld = cJSON_GetObjectItemCaseSensitive(body, "lockdown");
    if (cJSON_IsBool(ld)) {
        lockdown = cJSON_IsTrue(ld);
    }

    auto parse_hhmm = [](const cJSON* item, uint16_t* out) -> bool {
        if (!cJSON_IsNumber(item) || item->valuedouble < 0.0 || item->valuedouble > 2400.0) {
            return false;
        }
        int val = static_cast<int>(item->valuedouble);
        if (static_cast<double>(val) != item->valuedouble) {
            return false;
        }
        if ((val % 100) >= 60) {
            return false;
        }
        *out = static_cast<uint16_t>(val);
        return true;
    };

    const cJSON* arr = cJSON_GetObjectItemCaseSensitive(body, "days");
    if (arr != nullptr) {
        if (!cJSON_IsArray(arr) || cJSON_GetArraySize(arr) != 7) {
            cJSON_Delete(body);
            return send_error_json(req, "400 Bad Request", "invalid_schedule", "Lich phai gom dung 7 ngay");
        }
        for (int i = 0; i < 7; ++i) {
            const cJSON* d = cJSON_GetArrayItem(arr, i);
            if (!cJSON_IsObject(d)) {
                cJSON_Delete(body);
                return send_error_json(req, "400 Bad Request", "invalid_schedule", "Du lieu ngay khong hop le");
            }
            const cJSON* en = cJSON_GetObjectItemCaseSensitive(d, "enabled");
            const cJSON* op = cJSON_GetObjectItemCaseSensitive(d, "open_hhmm");
            const cJSON* cl = cJSON_GetObjectItemCaseSensitive(d, "close_hhmm");
            if (cJSON_IsBool(en)) {
                days[i].enabled = cJSON_IsTrue(en);
            }
            if (op != nullptr && !parse_hhmm(op, &days[i].open_hhmm)) {
                cJSON_Delete(body);
                return send_error_json(req, "400 Bad Request", "invalid_schedule_time",
                                       "Gio mo cua khong hop le (0000-2400)");
            }
            if (cl != nullptr && !parse_hhmm(cl, &days[i].close_hhmm)) {
                cJSON_Delete(body);
                return send_error_json(req, "400 Bad Request", "invalid_schedule_time",
                                       "Gio dong cua khong hop le (0000-2400)");
            }
        }
    }
    cJSON_Delete(body);

    esp_err_t err = door_set_schedule(days, lockdown);
    if (err != ESP_OK) {
        return send_error_json(req, "400 Bad Request", "save_failed", "Luu lich mo cua that bai");
    }
    return send_json_str(req, "200 OK", "{\"ok\":true}");
}

esp_err_t handle_post_admin_override(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    bool want_lock = false;
    if (req->content_len > 0) {
        cJSON* body = parse_req_json(req);
        if (body) {
            const cJSON* act = cJSON_GetObjectItemCaseSensitive(body, "action");
            if (cJSON_IsString(act) && act->valuestring && strcmp(act->valuestring, "lock") == 0) {
                want_lock = true;
            }
            cJSON_Delete(body);
        }
    }
    if (want_lock) {
        esp_err_t err = door_lock_now("admin", "Manual admin lock");
        if (err != ESP_OK) {
            return send_error_json(req, "500 Internal Server Error", "lock_failed", nullptr);
        }
        return send_json_str(req, "200 OK", "{\"ok\":true,\"latched_open\":false,\"message\":\"Da khoa cua ngay\"}");
    }
    esp_err_t err = door_admin_override_unlock("admin");
    if (err != ESP_OK) {
        return send_error_json(req, "500 Internal Server Error", "override_failed", nullptr);
    }
    return send_json_str(req, "200 OK",
                         door_is_latched_open()
                             ? "{\"ok\":true,\"latched_open\":true,\"message\":\"Da mo giu cua toi het gio\"}"
                             : "{\"ok\":true,\"latched_open\":false,\"message\":\"Da mo cua khan cap (Admin Override)\"}");
}

esp_err_t handle_get_admin_hub(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    HubConfig cfg = {};
    if (door_get_hub_config(&cfg) != ESP_OK) {
        return send_error_json(req, "500 Internal Server Error", "read_failed", nullptr);
    }
    DoorStatus st = door_get_status();
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "enabled", cfg.enabled);
    cJSON_AddStringToObject(root, "url", cfg.url);
    cJSON_AddStringToObject(root, "token", cfg.token[0] ? "***" : "");
    cJSON_AddBoolToObject(root, "hub_online", st.hub_online);
    cJSON_AddBoolToObject(root, "atom_online", st.cam_online);
    return send_cjson(req, "200 OK", root);
}

esp_err_t handle_put_admin_hub(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    cJSON* body = parse_req_json(req);
    if (!body) {
        return send_error_json(req, "400 Bad Request", "invalid_json", nullptr);
    }
    HubConfig cfg = {};
    door_get_hub_config(&cfg);

    const cJSON* en = cJSON_GetObjectItemCaseSensitive(body, "enabled");
    const cJSON* url = cJSON_GetObjectItemCaseSensitive(body, "url");
    const cJSON* tok = cJSON_GetObjectItemCaseSensitive(body, "token");
    if (cJSON_IsBool(en)) {
        cfg.enabled = cJSON_IsTrue(en);
    }
    if (cJSON_IsString(url) && url->valuestring) {
        copy_str(cfg.url, sizeof(cfg.url), url->valuestring);
    }
    if (cJSON_IsString(tok) && tok->valuestring) {
        copy_str(cfg.token, sizeof(cfg.token), tok->valuestring);
    }
    cJSON_Delete(body);

    esp_err_t err = door_set_hub_config(&cfg);
    if (err != ESP_OK) {
        return send_error_json(req, "400 Bad Request", "invalid_hub_config", "URL NUC Hub khong hop le");
    }
    return send_json_str(req, "200 OK", "{\"ok\":true}");
}

esp_err_t handle_get_admin_relay(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    RelayConfig cfg = {};
    if (door_get_relay_config(&cfg) != ESP_OK) {
        return send_error_json(req, "500 Internal Server Error", "read_failed", nullptr);
    }
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "gpio_num", cfg.gpio_num);
    cJSON_AddNumberToObject(root, "active_level", cfg.active_level);
    cJSON_AddNumberToObject(root, "pulse_ms", cfg.pulse_ms);
    cJSON_AddBoolToObject(root, "latch_mode", door_get_latch_mode());
    cJSON_AddBoolToObject(root, "latched_open", door_is_latched_open());
    return send_cjson(req, "200 OK", root);
}

esp_err_t handle_put_admin_relay(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    cJSON* body = parse_req_json(req);
    if (!body) {
        return send_error_json(req, "400 Bad Request", "invalid_json", nullptr);
    }
    RelayConfig cfg = {};
    door_get_relay_config(&cfg);

    const cJSON* gpio = cJSON_GetObjectItemCaseSensitive(body, "gpio_num");
    const cJSON* lvl = cJSON_GetObjectItemCaseSensitive(body, "active_level");
    const cJSON* pulse = cJSON_GetObjectItemCaseSensitive(body, "pulse_ms");
    const cJSON* latch = cJSON_GetObjectItemCaseSensitive(body, "latch_mode");
    bool has_latch = cJSON_IsBool(latch);
    bool latch_val = has_latch && cJSON_IsTrue(latch);
    if (cJSON_IsNumber(gpio)) {
        cfg.gpio_num = gpio->valueint;
    }
    if (cJSON_IsNumber(lvl)) {
        cfg.active_level = (lvl->valueint != 0) ? 1 : 0;
    }
    if (cJSON_IsNumber(pulse)) {
        uint32_t ms = static_cast<uint32_t>(pulse->valueint < 0 ? 0 : pulse->valueint);
        if (ms < RELAY_PULSE_MIN_MS) ms = RELAY_PULSE_MIN_MS;
        if (ms > RELAY_PULSE_MAX_MS) ms = RELAY_PULSE_MAX_MS;
        cfg.pulse_ms = ms;
    }
    cJSON_Delete(body);

    esp_err_t err = door_set_relay_config(&cfg);
    if (err == ESP_OK && has_latch) {
        err = door_set_latch_mode(latch_val);
    }
    if (err != ESP_OK) {
        return send_error_json(req, "400 Bad Request", "save_failed", "Luu cau hinh relay that bai");
    }
    return send_json_str(req, "200 OK", "{\"ok\":true}");
}

esp_err_t handle_get_admin_xiaozhi(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    XiaozhiConfig cfg = {};
    if (door_get_xiaozhi_config(&cfg) != ESP_OK) {
        return send_error_json(req, "500 Internal Server Error", "read_failed", nullptr);
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "ota_url", cfg.ota_url);
    cJSON_AddStringToObject(root, "ws_url", cfg.ws_url);
    cJSON_AddNumberToObject(root, "volume", cfg.volume);
    cJSON_AddNumberToObject(root, "brightness", cfg.brightness);
    cJSON_AddBoolToObject(root, "wake_word_enabled", cfg.wake_word_enabled);
    cJSON_AddBoolToObject(root, "aec_enabled", cfg.aec_enabled);
    cJSON_AddNumberToObject(root, "follow_up_sec", cfg.follow_up_sec);
    cJSON_AddNumberToObject(root, "wake_mode", cfg.wake_mode);
    cJSON_AddStringToObject(root, "wake_model", cfg.wake_model);
    cJSON_AddStringToObject(root, "wake_phrase", cfg.wake_phrase);
    cJSON_AddNumberToObject(root, "wake_sensitivity", cfg.wake_sensitivity);

    char wake_label[64] = "";
    xiaozhi_get_active_wake_label(wake_label, sizeof(wake_label));
    cJSON_AddStringToObject(root, "active_wake_label", wake_label);

    XiaozhiDeviceInfo info = {};
    xiaozhi_get_device_info(&info);
    cJSON_AddStringToObject(root, "device_mac", info.device_mac);
    cJSON_AddStringToObject(root, "client_id", info.client_id);
    cJSON_AddStringToObject(root, "activation_code", info.activation_code);
    cJSON_AddStringToObject(root, "activation_message", info.activation_message);
    cJSON_AddBoolToObject(root, "connected", info.connected);
    return send_cjson(req, "200 OK", root);
}

esp_err_t handle_put_admin_xiaozhi(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    cJSON* body = parse_req_json(req);
    if (!body) {
        return send_error_json(req, "400 Bad Request", "invalid_json", nullptr);
    }
    XiaozhiConfig cfg = {};
    door_get_xiaozhi_config(&cfg);

    auto read_str = [&](const char* key, char* dst, size_t dst_len) {
        const cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
        if (cJSON_IsString(item) && item->valuestring) {
            copy_str(dst, dst_len, item->valuestring);
        }
    };

    read_str("ota_url", cfg.ota_url, sizeof(cfg.ota_url));
    read_str("ws_url", cfg.ws_url, sizeof(cfg.ws_url));

    const cJSON* vol = cJSON_GetObjectItemCaseSensitive(body, "volume");
    if (cJSON_IsNumber(vol)) {
        int v = vol->valueint;
        cfg.volume = static_cast<uint8_t>(v < 0 ? 0 : (v > 100 ? 100 : v));
    }
    const cJSON* br = cJSON_GetObjectItemCaseSensitive(body, "brightness");
    if (cJSON_IsNumber(br)) {
        int b = br->valueint;
        cfg.brightness = static_cast<uint8_t>(b < 0 ? 0 : (b > 100 ? 100 : b));
    }
    const cJSON* ww = cJSON_GetObjectItemCaseSensitive(body, "wake_word_enabled");
    if (cJSON_IsBool(ww)) {
        cfg.wake_word_enabled = cJSON_IsTrue(ww);
    }
    const cJSON* aec = cJSON_GetObjectItemCaseSensitive(body, "aec_enabled");
    if (cJSON_IsBool(aec)) {
        cfg.aec_enabled = cJSON_IsTrue(aec);
    }
    const cJSON* fu = cJSON_GetObjectItemCaseSensitive(body, "follow_up_sec");
    if (cJSON_IsNumber(fu)) {
        int s = fu->valueint;
        cfg.follow_up_sec = static_cast<uint8_t>(s < 0 ? 0 : (s > 30 ? 30 : s));
    }
    const cJSON* wm = cJSON_GetObjectItemCaseSensitive(body, "wake_mode");
    if (cJSON_IsNumber(wm)) {
        cfg.wake_mode = (wm->valueint == 1) ? 1 : 0;
    }
    read_str("wake_model", cfg.wake_model, sizeof(cfg.wake_model));
    read_str("wake_phrase", cfg.wake_phrase, sizeof(cfg.wake_phrase));
    const cJSON* ws = cJSON_GetObjectItemCaseSensitive(body, "wake_sensitivity");
    if (cJSON_IsNumber(ws)) {
        int s = ws->valueint;
        cfg.wake_sensitivity = static_cast<uint8_t>(s < 1 ? 1 : (s > 100 ? 100 : s));
    }
    cJSON_Delete(body);

    esp_err_t err = door_set_xiaozhi_config(&cfg);
    if (err != ESP_OK) {
        return send_error_json(req, "400 Bad Request", "save_failed", "Luu cau hinh Xiaozhi that bai");
    }

    door_get_xiaozhi_config(&cfg);
    xiaozhi_apply_runtime_config(cfg.ota_url, cfg.ws_url, cfg.volume, cfg.brightness,
                                 cfg.wake_word_enabled, cfg.aec_enabled, cfg.follow_up_sec);
    xiaozhi_apply_wake_config(cfg.wake_word_enabled, cfg.aec_enabled,
                              cfg.wake_mode, cfg.wake_model,
                              cfg.wake_phrase, cfg.wake_sensitivity);

    char wake_label[64] = "";
    xiaozhi_get_active_wake_label(wake_label, sizeof(wake_label));
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "active_wake_label", wake_label);
    return send_cjson(req, "200 OK", resp);
}

void format_hex_color(uint32_t color, char out[8]) {
    snprintf(out, 8, "#%06lx", static_cast<unsigned long>(color & 0xFFFFFFU));
}

bool parse_color_field(const cJSON* obj, const char* key, uint32_t* out) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!item || !out) return false;
    if (cJSON_IsNumber(item)) {
        *out = static_cast<uint32_t>(item->valuedouble) & 0xFFFFFFU;
        return true;
    }
    if (cJSON_IsString(item) && item->valuestring) {
        const char* s = item->valuestring;
        if (s[0] == '#') {
            ++s;
        } else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
            s += 2;
        }
        if (strlen(s) == 6) {
            char* endp = nullptr;
            unsigned long val = strtoul(s, &endp, 16);
            if (endp && *endp == '\0') {
                *out = static_cast<uint32_t>(val) & 0xFFFFFFU;
                return true;
            }
        }
    }
    return false;
}

esp_err_t handle_get_admin_eyes(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    EyesConfig cfg = {};
    if (door_get_eyes_config(&cfg) != ESP_OK) {
        door_get_default_eyes_config(&cfg);
    }
    EyesAmbientConfig amb = {};
    if (door_get_eyes_ambient_config(&amb) != ESP_OK) {
        door_get_default_eyes_ambient_config(&amb);
    }

    char hex[8] = "";
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "style", cfg.style);
    format_hex_color(cfg.bg_color, hex);
    cJSON_AddStringToObject(root, "bg_color", hex);
    format_hex_color(cfg.idle_color, hex);
    cJSON_AddStringToObject(root, "idle_color", hex);
    format_hex_color(cfg.listen_color, hex);
    cJSON_AddStringToObject(root, "listen_color", hex);
    format_hex_color(cfg.speak_color, hex);
    cJSON_AddStringToObject(root, "speak_color", hex);
    format_hex_color(cfg.think_color, hex);
    cJSON_AddStringToObject(root, "think_color", hex);
    cJSON_AddNumberToObject(root, "eye_w", cfg.eye_w);
    cJSON_AddNumberToObject(root, "eye_h", cfg.eye_h);
    cJSON_AddNumberToObject(root, "eye_radius", cfg.eye_radius);
    cJSON_AddNumberToObject(root, "eye_gap", cfg.eye_gap);
    cJSON_AddNumberToObject(root, "glow_level", cfg.glow_level);
    cJSON_AddBoolToObject(root, "blink_enabled", cfg.blink_enabled);
    cJSON_AddBoolToObject(root, "gaze_enabled", cfg.gaze_enabled);
    cJSON_AddBoolToObject(root, "show_top_bar", cfg.show_top_bar);
    cJSON_AddBoolToObject(root, "show_subtitle", cfg.show_subtitle);
    cJSON_AddBoolToObject(root, "show_voice_fx", cfg.show_voice_fx);
    cJSON_AddNumberToObject(root, "idle_return_sec", cfg.idle_return_sec);
    cJSON_AddBoolToObject(root, "mood_cycle_enabled", amb.mood_cycle_enabled);
    cJSON_AddBoolToObject(root, "ambient_audio_enabled", amb.ambient_audio_enabled);
    cJSON_AddNumberToObject(root, "ambient_sensitivity", amb.ambient_sensitivity);
    return send_cjson(req, "200 OK", root);
}

esp_err_t handle_put_admin_eyes(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    cJSON* body = parse_req_json(req);
    if (!body) {
        return send_error_json(req, "400 Bad Request", "invalid_json", "Du lieu JSON khong hop le");
    }

    EyesConfig cfg = {};
    EyesAmbientConfig amb = {};
    const cJSON* rst = cJSON_GetObjectItemCaseSensitive(body, "reset");
    if (cJSON_IsBool(rst) && cJSON_IsTrue(rst)) {
        door_get_default_eyes_config(&cfg);
        door_get_default_eyes_ambient_config(&amb);
    } else {
        if (door_get_eyes_config(&cfg) != ESP_OK) {
            door_get_default_eyes_config(&cfg);
        }
        if (door_get_eyes_ambient_config(&amb) != ESP_OK) {
            door_get_default_eyes_ambient_config(&amb);
        }
    }

    const cJSON* st = cJSON_GetObjectItemCaseSensitive(body, "style");
    if (cJSON_IsNumber(st) && st->valueint >= 0 && st->valueint <= 6) {
        cfg.style = static_cast<uint8_t>(st->valueint);
    }
    parse_color_field(body, "bg_color", &cfg.bg_color);
    parse_color_field(body, "idle_color", &cfg.idle_color);
    parse_color_field(body, "listen_color", &cfg.listen_color);
    parse_color_field(body, "speak_color", &cfg.speak_color);
    parse_color_field(body, "think_color", &cfg.think_color);

    const cJSON* ew = cJSON_GetObjectItemCaseSensitive(body, "eye_w");
    if (cJSON_IsNumber(ew)) cfg.eye_w = static_cast<uint16_t>(ew->valueint < 0 ? 0 : ew->valueint);
    const cJSON* eh = cJSON_GetObjectItemCaseSensitive(body, "eye_h");
    if (cJSON_IsNumber(eh)) cfg.eye_h = static_cast<uint16_t>(eh->valueint < 0 ? 0 : eh->valueint);
    const cJSON* er = cJSON_GetObjectItemCaseSensitive(body, "eye_radius");
    if (cJSON_IsNumber(er)) cfg.eye_radius = static_cast<uint8_t>(er->valueint < 0 ? 0 : (er->valueint > 255 ? 255 : er->valueint));
    const cJSON* eg = cJSON_GetObjectItemCaseSensitive(body, "eye_gap");
    if (cJSON_IsNumber(eg)) cfg.eye_gap = static_cast<uint8_t>(eg->valueint < 0 ? 0 : (eg->valueint > 255 ? 255 : eg->valueint));
    const cJSON* gl = cJSON_GetObjectItemCaseSensitive(body, "glow_level");
    if (cJSON_IsNumber(gl)) cfg.glow_level = static_cast<uint8_t>(gl->valueint < 0 ? 0 : (gl->valueint > 100 ? 100 : gl->valueint));

    const cJSON* bl = cJSON_GetObjectItemCaseSensitive(body, "blink_enabled");
    if (cJSON_IsBool(bl)) cfg.blink_enabled = cJSON_IsTrue(bl);
    const cJSON* gz = cJSON_GetObjectItemCaseSensitive(body, "gaze_enabled");
    if (cJSON_IsBool(gz)) cfg.gaze_enabled = cJSON_IsTrue(gz);
    const cJSON* tb = cJSON_GetObjectItemCaseSensitive(body, "show_top_bar");
    if (cJSON_IsBool(tb)) cfg.show_top_bar = cJSON_IsTrue(tb);
    const cJSON* sb = cJSON_GetObjectItemCaseSensitive(body, "show_subtitle");
    if (cJSON_IsBool(sb)) cfg.show_subtitle = cJSON_IsTrue(sb);
    const cJSON* vf = cJSON_GetObjectItemCaseSensitive(body, "show_voice_fx");
    if (cJSON_IsBool(vf)) cfg.show_voice_fx = cJSON_IsTrue(vf);
    const cJSON* ir = cJSON_GetObjectItemCaseSensitive(body, "idle_return_sec");
    if (cJSON_IsNumber(ir)) {
        cfg.idle_return_sec = static_cast<uint16_t>(ir->valueint < 0 ? 0 : ir->valueint);
    }
    const cJSON* mc = cJSON_GetObjectItemCaseSensitive(body, "mood_cycle_enabled");
    if (cJSON_IsBool(mc)) amb.mood_cycle_enabled = cJSON_IsTrue(mc);
    const cJSON* aa = cJSON_GetObjectItemCaseSensitive(body, "ambient_audio_enabled");
    if (cJSON_IsBool(aa)) amb.ambient_audio_enabled = cJSON_IsTrue(aa);
    const cJSON* as = cJSON_GetObjectItemCaseSensitive(body, "ambient_sensitivity");
    if (cJSON_IsNumber(as)) {
        int v = as->valueint;
        if (v < 1) v = 1;
        if (v > 100) v = 100;
        amb.ambient_sensitivity = static_cast<uint8_t>(v);
    }
    cJSON_Delete(body);

    esp_err_t err = door_set_eyes_config(&cfg);
    if (err != ESP_OK) {
        return send_error_json(req, "400 Bad Request", "save_failed", "Luu cau hinh Mat AI that bai");
    }
    (void)door_set_eyes_ambient_config(&amb);
    door_get_eyes_config(&cfg);
    ui_lcd_set_eyes_config(&cfg);
    return send_json_str(req, "200 OK", "{\"ok\":true}");
}

esp_err_t handle_post_admin_eyes_test(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    cJSON* body = parse_req_json(req, true);
    if (!body) {
        return send_error_json(req, "400 Bad Request", "invalid_json", nullptr);
    }
    char emo_str[32] = "happy";
    const cJSON* em = cJSON_GetObjectItemCaseSensitive(body, "emotion");
    if (cJSON_IsString(em) && em->valuestring && em->valuestring[0] != '\0') {
        copy_str(emo_str, sizeof(emo_str), em->valuestring);
    }
    uint32_t dur_ms = 4000;
    const cJSON* dur = cJSON_GetObjectItemCaseSensitive(body, "duration_ms");
    if (cJSON_IsNumber(dur)) {
        int d = dur->valueint;
        if (d < 500) d = 500;
        if (d > 15000) d = 15000;
        dur_ms = static_cast<uint32_t>(d);
    }
    cJSON_Delete(body);

    XiaozhiEmotion emo = xiaozhi_parse_emotion(emo_str);
    ui_lcd_test_emotion(emo, dur_ms);
    return send_json_str(req, "200 OK", "{\"ok\":true}");
}

esp_err_t handle_post_admin_xiaozhi_reconnect(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    xiaozhi_trigger_reconnect();
    return send_json_str(req, "200 OK", "{\"ok\":true}");
}

esp_err_t handle_put_admin_security(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    cJSON* body = parse_req_json(req);
    if (!body) {
        return send_error_json(req, "400 Bad Request", "invalid_json", nullptr);
    }

    const cJSON* pin = cJSON_GetObjectItemCaseSensitive(body, "member_pin");
    const cJSON* admin_pw = cJSON_GetObjectItemCaseSensitive(body, "admin_password");
    const cJSON* max_att = cJSON_GetObjectItemCaseSensitive(body, "rate_limit_attempts");
    const cJSON* lock_sec = cJSON_GetObjectItemCaseSensitive(body, "rate_limit_lockout_sec");

    if (cJSON_IsString(pin) && pin->valuestring && pin->valuestring[0] != '\0') {
        esp_err_t err = door_set_member_pin(pin->valuestring);
        if (err != ESP_OK) {
            cJSON_Delete(body);
            return send_error_json(req, "400 Bad Request", "invalid_pin",
                                   "PIN thanh vien phai dai 4-16 ky tu");
        }
    }
    if (cJSON_IsString(admin_pw) && admin_pw->valuestring && admin_pw->valuestring[0] != '\0') {
        esp_err_t err = door_set_admin_password(admin_pw->valuestring);
        if (err != ESP_OK) {
            cJSON_Delete(body);
            return send_error_json(req, "400 Bad Request", "invalid_admin_password",
                                   "Mat khau admin khong hop le");
        }
    }
    if (max_att != nullptr || lock_sec != nullptr) {
        uint8_t attempts = RATE_LIMIT_DEFAULT_ATTEMPTS;
        uint16_t sec = RATE_LIMIT_DEFAULT_LOCKOUT_SEC;

        if (max_att == nullptr || lock_sec == nullptr) {
            auto* export_buf = static_cast<char*>(malloc(4096));
            if (export_buf) {
                size_t export_len = 0;
                if (door_backup_export_json(export_buf, 4096, &export_len) == ESP_OK) {
                    cJSON* cur = cJSON_Parse(export_buf);
                    if (cur) {
                        const cJSON* cur_att = cJSON_GetObjectItemCaseSensitive(cur, "rate_limit_attempts");
                        const cJSON* cur_sec = cJSON_GetObjectItemCaseSensitive(cur, "rate_limit_lockout_sec");
                        if (cJSON_IsNumber(cur_att) && cur_att->valueint >= 1 && cur_att->valueint <= 255) {
                            attempts = static_cast<uint8_t>(cur_att->valueint);
                        }
                        if (cJSON_IsNumber(cur_sec) && cur_sec->valueint >= 1 && cur_sec->valueint <= 65535) {
                            sec = static_cast<uint16_t>(cur_sec->valueint);
                        }
                        cJSON_Delete(cur);
                    }
                }
                free(export_buf);
            }
        }

        if (max_att != nullptr) {
            if (!cJSON_IsNumber(max_att) || max_att->valuedouble < 1.0 || max_att->valuedouble > 255.0 ||
                static_cast<double>(static_cast<int>(max_att->valuedouble)) != max_att->valuedouble) {
                cJSON_Delete(body);
                return send_error_json(req, "400 Bad Request", "invalid_rate_limit",
                                       "So lan thu toi da phai trong khoang 1-255");
            }
            attempts = static_cast<uint8_t>(max_att->valuedouble);
        }
        if (lock_sec != nullptr) {
            if (!cJSON_IsNumber(lock_sec) || lock_sec->valuedouble < 10.0 || lock_sec->valuedouble > 65535.0 ||
                static_cast<double>(static_cast<int>(lock_sec->valuedouble)) != lock_sec->valuedouble) {
                cJSON_Delete(body);
                return send_error_json(req, "400 Bad Request", "invalid_rate_limit",
                                       "Thoi gian khoa phai trong khoang 10-65535 giay");
            }
            sec = static_cast<uint16_t>(lock_sec->valuedouble);
        }

        esp_err_t err = door_set_rate_limit(attempts, sec);
        if (err != ESP_OK) {
            cJSON_Delete(body);
            return send_error_json(req, "400 Bad Request", "invalid_rate_limit",
                                   "Gia tri gioi han sai khong hop le");
        }
    }

    cJSON_Delete(body);
    return send_json_str(req, "200 OK", "{\"ok\":true}");
}

esp_err_t handle_get_admin_logs(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }

    char query[64] = "";
    char fmt[16] = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "format", fmt, sizeof(fmt));
    }

    if (strcmp(fmt, "csv") == 0) {
        constexpr size_t CSV_BUF_SIZE = 16384;
        auto* csv = static_cast<char*>(malloc(CSV_BUF_SIZE));
        if (!csv) {
            return send_error_json(req, "500 Internal Server Error", "oom", nullptr);
        }
        size_t out_len = 0;
        esp_err_t err = door_logs_export_csv(csv, CSV_BUF_SIZE, &out_len);
        if (err != ESP_OK) {
            free(csv);
            return send_error_json(req, "500 Internal Server Error", "export_failed", nullptr);
        }
        httpd_resp_set_type(req, "text/csv; charset=utf-8");
        httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"access_logs.csv\"");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        esp_err_t res = httpd_resp_send(req, csv, static_cast<ssize_t>(out_len));
        free(csv);
        return res;
    }

    auto* entries = static_cast<AccessLogEntry*>(calloc(LOG_MAX_ENTRIES, sizeof(AccessLogEntry)));
    if (!entries) {
        return send_error_json(req, "500 Internal Server Error", "oom", nullptr);
    }
    size_t count = door_logs_get(entries, LOG_MAX_ENTRIES);

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON* arr = cJSON_AddArrayToObject(root, "logs");
    for (size_t i = 0; i < count; ++i) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ts", entries[i].ts);
        cJSON_AddStringToObject(item, "actor", entries[i].actor);
        cJSON_AddStringToObject(item, "method", entries[i].method);
        cJSON_AddStringToObject(item, "result", entries[i].result);
        cJSON_AddStringToObject(item, "detail", entries[i].detail);
        cJSON_AddItemToArray(arr, item);
    }
    free(entries);
    return send_cjson(req, "200 OK", root);
}

esp_err_t handle_delete_admin_logs(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    if (door_logs_clear() != ESP_OK) {
        return send_error_json(req, "500 Internal Server Error", "clear_failed", nullptr);
    }
    return send_json_str(req, "200 OK", "{\"ok\":true}");
}

esp_err_t handle_get_admin_faces(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    auto* records = static_cast<FaceRecord*>(calloc(DOOR_MAX_FACES, sizeof(FaceRecord)));
    if (!records) {
        return send_error_json(req, "500 Internal Server Error", "oom", nullptr);
    }
    size_t count = 0;
    bool cam_online = false;
    bool auto_unlock = false;
    esp_err_t err = door_face_list(records, DOOR_MAX_FACES, &count, &cam_online, &auto_unlock);
    if (err != ESP_OK) {
        free(records);
        return send_error_json(req, "500 Internal Server Error", "face_list_failed", nullptr);
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "cam_online", cam_online);
    cJSON_AddBoolToObject(root, "auto_unlock", auto_unlock);
    cJSON_AddBoolToObject(root, "any_face_unlock", door_face_get_any_face_unlock());
    cJSON_AddNumberToObject(root, "cam_rot", door_face_get_cam_rotation());
    cJSON_AddNumberToObject(root, "min_conf", static_cast<double>(door_face_get_min_conf()));
    cJSON* arr = cJSON_AddArrayToObject(root, "faces");
    for (size_t i = 0; i < count; ++i) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "id", records[i].id);
        cJSON_AddStringToObject(item, "name", records[i].name);
        cJSON_AddStringToObject(item, "enrolled_at", records[i].enrolled_at);
        cJSON_AddItemToArray(arr, item);
    }
    free(records);
    return send_cjson(req, "200 OK", root);
}

esp_err_t handle_post_admin_faces(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    cJSON* body = parse_req_json(req);
    if (!body) {
        return send_error_json(req, "400 Bad Request", "invalid_json", nullptr);
    }
    const cJSON* act = cJSON_GetObjectItemCaseSensitive(body, "action");
    if (!cJSON_IsString(act) || !act->valuestring) {
        cJSON_Delete(body);
        return send_error_json(req, "400 Bad Request", "missing_action", nullptr);
    }

    if (strcmp(act->valuestring, "enroll") == 0) {
        const cJSON* name_item = cJSON_GetObjectItemCaseSensitive(body, "name");
        if (!cJSON_IsString(name_item) || !name_item->valuestring || name_item->valuestring[0] == '\0') {
            cJSON_Delete(body);
            return send_error_json(req, "400 Bad Request", "missing_name", "Vui long nhap ten thanh vien");
        }
        char name[32] = "";
        copy_str(name, sizeof(name), name_item->valuestring);
        cJSON_Delete(body);

        int new_id = -1;
        esp_err_t err = door_face_enroll(name, &new_id);
        if (err != ESP_OK) {
            return send_error_json(req, "502 Bad Gateway", "enroll_failed",
                                   "Dang ky khuon mat that bai (kiem tra AtomS3R-Cam)");
        }
        cJSON* resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddNumberToObject(resp, "id", new_id);
        return send_cjson(req, "200 OK", resp);
    }

    if (strcmp(act->valuestring, "preview") == 0) {
        const cJSON* en = cJSON_GetObjectItemCaseSensitive(body, "enabled");
        if (!cJSON_IsBool(en)) {
            cJSON_Delete(body);
            return send_error_json(req, "400 Bad Request", "missing_enabled", nullptr);
        }
        bool enabled = cJSON_IsTrue(en);
        char label[32] = "";
        const cJSON* lbl = cJSON_GetObjectItemCaseSensitive(body, "label");
        if (cJSON_IsString(lbl) && lbl->valuestring) {
            copy_str(label, sizeof(label), lbl->valuestring);
        }
        cJSON_Delete(body);
        esp_err_t err = door_face_set_preview(enabled, label);
        if (err != ESP_OK) {
            return send_error_json(req, "502 Bad Gateway", "preview_failed",
                                   "Khong bat/tat duoc xem thu camera");
        }
        return send_json_str(req, "200 OK", enabled ? "{\"ok\":true,\"enabled\":true}" : "{\"ok\":true,\"enabled\":false}");
    }

    if (strcmp(act->valuestring, "set_config") == 0) {
        const cJSON* rot = cJSON_GetObjectItemCaseSensitive(body, "cam_rot");
        const cJSON* conf = cJSON_GetObjectItemCaseSensitive(body, "min_conf");
        const cJSON* en = cJSON_GetObjectItemCaseSensitive(body, "auto_unlock");
        const cJSON* any_f = cJSON_GetObjectItemCaseSensitive(body, "any_face_unlock");
        esp_err_t err = ESP_OK;
        if (cJSON_IsNumber(rot)) {
            err = door_face_set_cam_rotation(rot->valueint);
            if (err != ESP_OK) {
                cJSON_Delete(body);
                return send_error_json(req, "400 Bad Request", "invalid_cam_rot",
                                       "Goc xoay phai la 0, 90, 180 hoac 270");
            }
        }
        if (cJSON_IsNumber(conf)) {
            err = door_face_set_min_conf(static_cast<float>(conf->valuedouble));
            if (err != ESP_OK) {
                cJSON_Delete(body);
                return send_error_json(req, "400 Bad Request", "invalid_min_conf",
                                       "Nguong khop phai trong khoang 0.30 - 0.95");
            }
        }
        if (cJSON_IsBool(en)) {
            err = door_face_set_auto_unlock(cJSON_IsTrue(en));
        }
        if (err == ESP_OK && cJSON_IsBool(any_f)) {
            err = door_face_set_any_face_unlock(cJSON_IsTrue(any_f));
        }
        cJSON_Delete(body);
        if (err != ESP_OK) {
            return send_error_json(req, "400 Bad Request", "config_failed", nullptr);
        }
        cJSON* resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddNumberToObject(resp, "cam_rot", door_face_get_cam_rotation());
        cJSON_AddNumberToObject(resp, "min_conf", static_cast<double>(door_face_get_min_conf()));
        cJSON_AddBoolToObject(resp, "any_face_unlock", door_face_get_any_face_unlock());
        return send_cjson(req, "200 OK", resp);
    }

    if (strcmp(act->valuestring, "set_policy") == 0) {
        const cJSON* en = cJSON_GetObjectItemCaseSensitive(body, "auto_unlock");
        const cJSON* any_f = cJSON_GetObjectItemCaseSensitive(body, "any_face_unlock");
        if (!cJSON_IsBool(en) && !cJSON_IsBool(any_f)) {
            cJSON_Delete(body);
            return send_error_json(req, "400 Bad Request", "missing_auto_unlock", nullptr);
        }
        esp_err_t err = ESP_OK;
        if (cJSON_IsBool(en)) {
            err = door_face_set_auto_unlock(cJSON_IsTrue(en));
        }
        if (err == ESP_OK && cJSON_IsBool(any_f)) {
            err = door_face_set_any_face_unlock(cJSON_IsTrue(any_f));
        }
        cJSON_Delete(body);

        if (err != ESP_OK) {
            return send_error_json(req, "500 Internal Server Error", "policy_failed", nullptr);
        }
        return send_json_str(req, "200 OK", "{\"ok\":true}");
    }

    cJSON_Delete(body);
    return send_error_json(req, "400 Bad Request", "unknown_action", nullptr);
}

esp_err_t handle_get_admin_faces_preview(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    constexpr size_t MAX_PREVIEW_BYTES = 16384;
    auto* buf = static_cast<uint8_t*>(malloc(MAX_PREVIEW_BYTES));
    if (!buf) {
        return send_error_json(req, "500 Internal Server Error", "oom", nullptr);
    }
    size_t out_len = 0;
    esp_err_t err = door_face_get_preview_jpeg(buf, MAX_PREVIEW_BYTES, &out_len);
    if (err != ESP_OK || out_len == 0) {
        free(buf);
        httpd_resp_set_status(req, "204 No Content");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return httpd_resp_send(req, nullptr, 0);
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t res = httpd_resp_send(req, reinterpret_cast<const char*>(buf), static_cast<ssize_t>(out_len));
    free(buf);
    return res;
}

esp_err_t handle_delete_admin_faces(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    char query[64] = "";
    char id_str[16] = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "id", id_str, sizeof(id_str)) != ESP_OK) {
        return send_error_json(req, "400 Bad Request", "missing_id", nullptr);
    }

    char* endptr = nullptr;
    long id_val = strtol(id_str, &endptr, 10);
    if (endptr == id_str || id_val < 0) {
        return send_error_json(req, "400 Bad Request", "invalid_id", nullptr);
    }

    esp_err_t err = door_face_delete(static_cast<int>(id_val));
    if (err != ESP_OK) {
        return send_error_json(req, "404 Not Found", "delete_failed", "Khong the xoa khuon mat");
    }
    return send_json_str(req, "200 OK", "{\"ok\":true}");
}

esp_err_t handle_get_system_info(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    BatteryStatus batt = {};
    board_pmic_get_battery(&batt);

    struct tm tm_now = {};
    char rtc_iso[32] = "";
    time_t epoch = 0;
    if (board_rtc_get(&tm_now) == ESP_OK) {
        format_tm_iso(&tm_now, rtc_iso, sizeof(rtc_iso));
        struct tm tm_copy = tm_now;
        epoch = mktime(&tm_copy);
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);

    cJSON* b = cJSON_AddObjectToObject(root, "battery");
    cJSON_AddNumberToObject(b, "voltage_v", batt.voltage_v);
    cJSON_AddNumberToObject(b, "percent", batt.percent);
    cJSON_AddBoolToObject(b, "usb_powered", batt.usb_powered);
    cJSON_AddBoolToObject(b, "charging", batt.charging);

    cJSON_AddNumberToObject(root, "heap_free", esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "psram_free", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(root, "psram_total", heap_caps_get_total_size(MALLOC_CAP_SPIRAM));
    cJSON_AddStringToObject(root, "rtc_iso", rtc_iso);
    cJSON_AddNumberToObject(root, "rtc_epoch", static_cast<double>(epoch));
    return send_cjson(req, "200 OK", root);
}

esp_err_t handle_post_system_time(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    cJSON* body = parse_req_json(req);
    if (!body) {
        return send_error_json(req, "400 Bad Request", "invalid_json", nullptr);
    }
    const cJSON* mode = cJSON_GetObjectItemCaseSensitive(body, "mode");
    if (!cJSON_IsString(mode) || !mode->valuestring) {
        cJSON_Delete(body);
        return send_error_json(req, "400 Bad Request", "missing_mode", nullptr);
    }

    if (strcmp(mode->valuestring, "sntp") == 0) {
        cJSON_Delete(body);
        esp_err_t err = wifi_dual_sync_sntp_now();
        if (err == ESP_ERR_INVALID_STATE) {
            return send_error_json(req, "400 Bad Request", "wifi_offline",
                                   "Chua ket noi Wi-Fi STA de dong bo NTP");
        }
        if (err != ESP_OK) {
            return send_error_json(req, "504 Gateway Timeout", "sntp_timeout",
                                   "Khong the dong bo NTP");
        }
        return send_json_str(req, "200 OK", "{\"ok\":true}");
    }

    if (strcmp(mode->valuestring, "manual") == 0) {
        const cJSON* ep = cJSON_GetObjectItemCaseSensitive(body, "epoch");
        if (!cJSON_IsNumber(ep) || ep->valuedouble < 1577836800.0) {
            cJSON_Delete(body);
            return send_error_json(req, "400 Bad Request", "invalid_epoch", "Moc thoi gian khong hop le");
        }
        time_t ts = static_cast<time_t>(ep->valuedouble);
        cJSON_Delete(body);

        struct timeval tv = {.tv_sec = ts, .tv_usec = 0};
        settimeofday(&tv, nullptr);

        struct tm tm_val = {};
        localtime_r(&ts, &tm_val);
        esp_err_t err = board_rtc_set(&tm_val);
        if (err != ESP_OK) {
            return send_error_json(req, "500 Internal Server Error", "rtc_set_failed", nullptr);
        }
        return send_json_str(req, "200 OK", "{\"ok\":true}");
    }

    cJSON_Delete(body);
    return send_error_json(req, "400 Bad Request", "unknown_mode", nullptr);
}

esp_err_t handle_post_system_ota(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    if (req->content_len == 0 || req->content_len > MAX_OTA_BYTES) {
        return send_error_json(req, "400 Bad Request", "invalid_size", "Kich thuoc firmware khong hop le");
    }

    const esp_partition_t* update_part = esp_ota_get_next_update_partition(nullptr);
    if (!update_part) {
        return send_error_json(req, "500 Internal Server Error", "no_ota_partition", nullptr);
    }

    esp_ota_handle_t ota_handle = 0;
    esp_err_t err = esp_ota_begin(update_part, OTA_SIZE_UNKNOWN, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        return send_error_json(req, "500 Internal Server Error", "ota_begin_failed", nullptr);
    }

    auto* buf = static_cast<char*>(malloc(OTA_CHUNK_SIZE));
    if (!buf) {
        esp_ota_abort(ota_handle);
        return send_error_json(req, "500 Internal Server Error", "oom", nullptr);
    }

    size_t remaining = req->content_len;
    while (remaining > 0) {
        size_t to_read = (remaining > OTA_CHUNK_SIZE) ? OTA_CHUNK_SIZE : remaining;
        int r = httpd_req_recv(req, buf, to_read);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            free(buf);
            esp_ota_abort(ota_handle);
            return send_error_json(req, "400 Bad Request", "recv_failed", "Mat ket noi khi tai firmware");
        }
        err = esp_ota_write(ota_handle, buf, static_cast<size_t>(r));
        if (err != ESP_OK) {
            free(buf);
            esp_ota_abort(ota_handle);
            return send_error_json(req, "500 Internal Server Error", "ota_write_failed",
                                   "Ghi firmware that bai");
        }
        remaining -= static_cast<size_t>(r);
    }
    free(buf);

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        return send_error_json(req, "400 Bad Request", "ota_end_failed", "Firmware khong hop le");
    }
    err = esp_ota_set_boot_partition(update_part);
    if (err != ESP_OK) {
        return send_error_json(req, "500 Internal Server Error", "ota_boot_failed", nullptr);
    }

    ESP_LOGI(TAG, "OTA success -> scheduling reboot");
    send_json_str(req, "200 OK", "{\"ok\":true,\"rebooting\":true}");
    schedule_reboot_500ms();
    return ESP_OK;
}

esp_err_t handle_get_system_backup(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    constexpr size_t BACKUP_BUF_SIZE = 8192;
    auto* buf = static_cast<char*>(malloc(BACKUP_BUF_SIZE));
    if (!buf) {
        return send_error_json(req, "500 Internal Server Error", "oom", nullptr);
    }
    size_t out_len = 0;
    esp_err_t err = door_backup_export_json(buf, BACKUP_BUF_SIZE, &out_len);
    if (err != ESP_OK) {
        free(buf);
        return send_error_json(req, "500 Internal Server Error", "backup_failed", nullptr);
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"door_m5_backup.json\"");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t res = httpd_resp_send(req, buf, static_cast<ssize_t>(out_len));
    free(buf);
    return res;
}

esp_err_t handle_post_system_backup(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    char* body = nullptr;
    esp_err_t err = read_req_body(req, MAX_JSON_BODY, &body);
    if (err != ESP_OK || !body || body[0] == '\0') {
        free(body);
        return send_error_json(req, "400 Bad Request", "invalid_backup", "File backup khong hop le");
    }

    err = door_backup_import_json(body);
    free(body);
    if (err != ESP_OK) {
        return send_error_json(req, "400 Bad Request", "restore_failed", "Khoi phuc cau hinh that bai");
    }

    WifiConfig wcfg = {};
    if (door_get_wifi_config(&wcfg) == ESP_OK) {
        wifi_dual_apply_config(&wcfg);
    }
    XiaozhiConfig xcfg = {};
    if (door_get_xiaozhi_config(&xcfg) == ESP_OK) {
        xiaozhi_apply_runtime_config(xcfg.ota_url, xcfg.ws_url, xcfg.volume, xcfg.brightness,
                                     xcfg.wake_word_enabled, xcfg.aec_enabled, xcfg.follow_up_sec);
        xiaozhi_apply_wake_config(xcfg.wake_word_enabled, xcfg.aec_enabled,
                                  xcfg.wake_mode, xcfg.wake_model,
                                  xcfg.wake_phrase, xcfg.wake_sensitivity);
    }
    EyesConfig ecfg = {};
    if (door_get_eyes_config(&ecfg) == ESP_OK) {
        ui_lcd_set_eyes_config(&ecfg);
    }
    return send_json_str(req, "200 OK", "{\"ok\":true}");
}

esp_err_t handle_post_system_reset(httpd_req_t* req) {
    if (!require_admin(req)) {
        return ESP_OK;
    }
    esp_err_t err = door_factory_reset();
    if (err != ESP_OK) {
        return send_error_json(req, "500 Internal Server Error", "reset_failed", nullptr);
    }
    send_json_str(req, "200 OK", "{\"ok\":true,\"rebooting\":true}");
    schedule_reboot_500ms();
    return ESP_OK;
}

}  // namespace

esp_err_t api_handlers_register(httpd_handle_t server) {
    if (!server) {
        return ESP_ERR_INVALID_ARG;
    }

    const httpd_uri_t routes[] = {
        {"/api/status", HTTP_GET, handle_get_status, nullptr},
        {"/api/door/unlock", HTTP_POST, handle_post_door_unlock, nullptr},
        {"/api/door/bell", HTTP_POST, handle_post_door_bell, nullptr},
        {"/api/admin/login", HTTP_POST, handle_post_admin_login, nullptr},
        {"/api/admin/logout", HTTP_POST, handle_post_admin_logout, nullptr},
        {"/api/admin/wifi", HTTP_GET, handle_get_admin_wifi, nullptr},
        {"/api/admin/wifi", HTTP_PUT, handle_put_admin_wifi, nullptr},
        {"/api/admin/schedule", HTTP_GET, handle_get_admin_schedule, nullptr},
        {"/api/admin/schedule", HTTP_PUT, handle_put_admin_schedule, nullptr},
        {"/api/admin/door/override", HTTP_POST, handle_post_admin_override, nullptr},
        {"/api/admin/relay", HTTP_GET, handle_get_admin_relay, nullptr},
        {"/api/admin/relay", HTTP_PUT, handle_put_admin_relay, nullptr},
        {"/api/admin/hub", HTTP_GET, handle_get_admin_hub, nullptr},
        {"/api/admin/hub", HTTP_PUT, handle_put_admin_hub, nullptr},
        {"/api/admin/xiaozhi", HTTP_GET, handle_get_admin_xiaozhi, nullptr},
        {"/api/admin/xiaozhi", HTTP_PUT, handle_put_admin_xiaozhi, nullptr},
        {"/api/admin/xiaozhi/reconnect", HTTP_POST, handle_post_admin_xiaozhi_reconnect, nullptr},
        {"/api/admin/eyes", HTTP_GET, handle_get_admin_eyes, nullptr},
        {"/api/admin/eyes", HTTP_PUT, handle_put_admin_eyes, nullptr},
        {"/api/admin/eyes/test", HTTP_POST, handle_post_admin_eyes_test, nullptr},
        {"/api/admin/security", HTTP_PUT, handle_put_admin_security, nullptr},
        {"/api/admin/logs", HTTP_GET, handle_get_admin_logs, nullptr},
        {"/api/admin/logs", HTTP_DELETE, handle_delete_admin_logs, nullptr},
        {"/api/admin/faces", HTTP_GET, handle_get_admin_faces, nullptr},
        {"/api/admin/faces/preview.jpg", HTTP_GET, handle_get_admin_faces_preview, nullptr},
        {"/api/admin/faces", HTTP_POST, handle_post_admin_faces, nullptr},
        {"/api/admin/faces", HTTP_DELETE, handle_delete_admin_faces, nullptr},
        {"/api/admin/system/info", HTTP_GET, handle_get_system_info, nullptr},
        {"/api/admin/system/time", HTTP_POST, handle_post_system_time, nullptr},
        {"/api/admin/system/ota", HTTP_POST, handle_post_system_ota, nullptr},
        {"/api/admin/system/backup", HTTP_GET, handle_get_system_backup, nullptr},
        {"/api/admin/system/backup", HTTP_POST, handle_post_system_backup, nullptr},
        {"/api/admin/system/reset", HTTP_POST, handle_post_system_reset, nullptr},
    };

    for (const auto& route : routes) {
        esp_err_t err = httpd_register_uri_handler(server, &route);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register %s: %s", route.uri, esp_err_to_name(err));
            return err;
        }
    }

    ESP_LOGI(TAG, "Registered %u REST API routes", static_cast<unsigned>(sizeof(routes) / sizeof(routes[0])));
    return ESP_OK;
}
