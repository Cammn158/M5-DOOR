#include "web_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "api_handlers.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "wifi_dual_manager.h"

namespace {

constexpr const char* TAG = "web_server";
constexpr const char* WWW_MOUNT = "/www";
constexpr size_t FILE_CHUNK_SIZE = 2048;

httpd_handle_t s_server = nullptr;

bool is_softap_client(httpd_req_t* req) {
    int sock = httpd_req_to_sockfd(req);
    if (sock < 0) {
        return false;
    }
    struct sockaddr_storage addr = {};
    socklen_t addr_len = sizeof(addr);
    if (getpeername(sock, reinterpret_cast<struct sockaddr*>(&addr), &addr_len) != 0) {
        return false;
    }
    char ip[48] = "";
    if (addr.ss_family == AF_INET) {
        auto* s4 = reinterpret_cast<struct sockaddr_in*>(&addr);
        inet_ntop(AF_INET, &s4->sin_addr, ip, sizeof(ip));
#if CONFIG_LWIP_IPV6
    } else if (addr.ss_family == AF_INET6) {
        auto* s6 = reinterpret_cast<struct sockaddr_in6*>(&addr);
        inet_ntop(AF_INET6, &s6->sin6_addr, ip, sizeof(ip));
#endif
    }
    return strncmp(ip, "192.168.4.", 10) == 0 ||
           strncasecmp(ip, "::ffff:192.168.4.", 17) == 0;
}

bool is_known_host(httpd_req_t* req) {
    // Allow any Host header from LAN / NUC / Tailscale Funnel reverse proxies;
    // only apply captive-portal host hijacking to clients on the SoftAP 192.168.4.0/24 subnet.
    if (!is_softap_client(req)) {
        return true;
    }

    char host[96] = "";
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK || host[0] == '\0') {
        return true;
    }
    // Strip optional :port
    char* colon = strchr(host, ':');
    if (colon) {
        *colon = '\0';
    }

    if (strcasecmp(host, "192.168.4.1") == 0 ||
        strcasecmp(host, "localhost") == 0 ||
        strcasecmp(host, "127.0.0.1") == 0 ||
        strcasecmp(host, "door-m5.local") == 0 ||
        strcasecmp(host, "aclab-door.local") == 0) {
        return true;
    }

    char sta_ip[16] = "";
    char ap_ip[16] = "";
    wifi_dual_get_ips(sta_ip, sizeof(sta_ip), ap_ip, sizeof(ap_ip));
    if (sta_ip[0] != '\0' && strcmp(host, sta_ip) == 0) {
        return true;
    }
    if (ap_ip[0] != '\0' && strcmp(host, ap_ip) == 0) {
        return true;
    }
    return false;
}

esp_err_t send_captive_redirect(httpd_req_t* req) {
    static const char kRedirectHtml[] =
        "<!doctype html><html><head><meta charset=\"utf-8\">"
        "<meta http-equiv=\"refresh\" content=\"0;url=http://192.168.4.1/\"></head>"
        "<body><a href=\"http://192.168.4.1/\">Mo cua ACLAB Smart Door</a></body></html>";
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache");
    return httpd_resp_send(req, kRedirectHtml, sizeof(kRedirectHtml) - 1);
}

const char* content_type_for_path(const char* path) {
    if (strstr(path, ".html")) return "text/html; charset=utf-8";
    if (strstr(path, ".css")) return "text/css; charset=utf-8";
    if (strstr(path, ".js")) return "application/javascript; charset=utf-8";
    if (strstr(path, ".json")) return "application/json; charset=utf-8";
    if (strstr(path, ".svg")) return "image/svg+xml";
    if (strstr(path, ".png")) return "image/png";
    return "application/octet-stream";
}

bool file_exists(const char* path) {
    struct stat st = {};
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

esp_err_t serve_static_file(httpd_req_t* req, const char* rel_path, bool is_asset) {
    char gz_path[160] = "";
    char raw_path[160] = "";
    snprintf(gz_path, sizeof(gz_path), "%s%s.gz", WWW_MOUNT, rel_path);
    snprintf(raw_path, sizeof(raw_path), "%s%s", WWW_MOUNT, rel_path);

    const char* open_path = nullptr;
    bool gzipped = false;
    if (file_exists(gz_path)) {
        open_path = gz_path;
        gzipped = true;
    } else if (file_exists(raw_path)) {
        open_path = raw_path;
        gzipped = false;
    } else {
        httpd_resp_send_404(req);
        return ESP_OK;
    }

    FILE* fp = fopen(open_path, "rb");
    if (!fp) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, content_type_for_path(rel_path));
    if (gzipped) {
        httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    }
    httpd_resp_set_hdr(req, "Cache-Control", is_asset ? "public, max-age=3600" : "no-cache");

    auto* buf = static_cast<char*>(malloc(FILE_CHUNK_SIZE));
    if (!buf) {
        fclose(fp);
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }

    size_t n = 0;
    esp_err_t err = ESP_OK;
    while ((n = fread(buf, 1, FILE_CHUNK_SIZE, fp)) > 0) {
        err = httpd_resp_send_chunk(req, buf, static_cast<ssize_t>(n));
        if (err != ESP_OK) {
            break;
        }
    }
    free(buf);
    fclose(fp);

    if (err == ESP_OK) {
        httpd_resp_send_chunk(req, nullptr, 0);
    }
    return err;
}

esp_err_t handle_captive_probe(httpd_req_t* req) {
    char host[64] = "";
    httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
    ESP_LOGI(TAG, "Captive probe: host='%s' uri='%s'", host, req->uri);

    // iOS/macOS CNA expects a 200 OK HTML page whose body is NOT "Success" to open the sheet cleanly
    if (strcmp(req->uri, "/hotspot-detect.html") == 0 ||
        strcmp(req->uri, "/library/test/success.html") == 0) {
        static const char kIosHtml[] =
            "<!doctype html><html><head><meta charset=\"utf-8\">"
            "<meta http-equiv=\"refresh\" content=\"0;url=http://192.168.4.1/\"></head>"
            "<body><script>location.replace('http://192.168.4.1/');</script>"
            "<a href=\"http://192.168.4.1/\">Mo cong ACLAB Smart Door</a></body></html>";
        httpd_resp_set_status(req, "200 OK");
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache");
        return httpd_resp_send(req, kIosHtml, sizeof(kIosHtml) - 1);
    }
    return send_captive_redirect(req);
}

esp_err_t handle_root(httpd_req_t* req) {
    char host[64] = "";
    httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
    ESP_LOGI(TAG, "HTTP GET / host='%s'", host);
    if (!is_known_host(req)) {
        return send_captive_redirect(req);
    }
    return serve_static_file(req, "/index.html", false);
}

esp_err_t handle_wildcard_head(httpd_req_t* req) {
    if (!is_softap_client(req)) {
        httpd_resp_set_status(req, "200 OK");
        return httpd_resp_send(req, nullptr, 0);
    }
    char host[64] = "";
    httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
    ESP_LOGI(TAG, "Captive HEAD probe: host='%s' uri='%s'", host, req->uri);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache");
    return httpd_resp_send(req, nullptr, 0);
}

esp_err_t handle_admin_page(httpd_req_t* req) {
    if (!is_known_host(req)) {
        return send_captive_redirect(req);
    }
    return serve_static_file(req, "/admin.html", false);
}

esp_err_t handle_wildcard_get(httpd_req_t* req) {
    if (strncmp(req->uri, "/api/", 5) == 0) {
        httpd_resp_set_status(req, "404 Not Found");
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"not_found\"}");
    }

    if (!is_known_host(req)) {
        char host[64] = "";
        httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
        ESP_LOGI(TAG, "Captive wildcard redirect: host='%s' uri='%s'", host, req->uri);
        return send_captive_redirect(req);
    }

    // Strip query string
    char clean_uri[128] = "";
    const char* q = strchr(req->uri, '?');
    size_t copy_len = q ? static_cast<size_t>(q - req->uri) : strlen(req->uri);
    if (copy_len >= sizeof(clean_uri)) {
        copy_len = sizeof(clean_uri) - 1;
    }
    memcpy(clean_uri, req->uri, copy_len);
    clean_uri[copy_len] = '\0';

    // Reject path traversal
    if (strstr(clean_uri, "..") != nullptr) {
        httpd_resp_send_404(req);
        return ESP_OK;
    }

    if (strcmp(clean_uri, "/favicon.ico") == 0) {
        httpd_resp_set_status(req, "204 No Content");
        return httpd_resp_send(req, nullptr, 0);
    }

    if (strcmp(clean_uri, "/css/style.css") == 0 ||
        strcmp(clean_uri, "/js/portal.js") == 0 ||
        strcmp(clean_uri, "/js/admin.js") == 0) {
        return serve_static_file(req, clean_uri, true);
    }

    // Try direct file match in /www, otherwise redirect captive clients to /
    char gz_path[160] = "";
    snprintf(gz_path, sizeof(gz_path), "%s%s.gz", WWW_MOUNT, clean_uri);
    if (file_exists(gz_path)) {
        bool is_asset = (strstr(clean_uri, ".css") != nullptr || strstr(clean_uri, ".js") != nullptr);
        return serve_static_file(req, clean_uri, is_asset);
    }

    if (!is_softap_client(req)) {
        httpd_resp_send_404(req);
        return ESP_OK;
    }
    return send_captive_redirect(req);
}

}  // namespace

esp_err_t web_server_start(void) {
    if (s_server != nullptr) {
        return ESP_OK;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 64;
    config.max_open_sockets = 6;
    config.stack_size = 8192;
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.lru_purge_enable = true;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    // 1. Register REST API handlers first
    err = api_handlers_register(s_server);
    if (err != ESP_OK) {
        httpd_stop(s_server);
        s_server = nullptr;
        return err;
    }

    // 2. Register OS Captive Portal probe routes
    const char* probe_uris[] = {
        "/hotspot-detect.html",
        "/library/test/success.html",
        "/generate_204",
        "/gen_204",
        "/connecttest.txt",
        "/ncsi.txt",
        "/fwlink",
        "/redirect",
        "/canonical.html",
        "/success.txt",
        "/chat",
        "/mobile/status.php",
    };
    for (const char* uri : probe_uris) {
        httpd_uri_t h = {uri, HTTP_GET, handle_captive_probe, nullptr};
        httpd_register_uri_handler(s_server, &h);
    }

    // 3. Register explicit UI routes (+ HEAD wildcard for OS captive probes)
    const httpd_uri_t ui_routes[] = {
        {"/", HTTP_GET, handle_root, nullptr},
        {"/index.html", HTTP_GET, handle_root, nullptr},
        {"/admin", HTTP_GET, handle_admin_page, nullptr},
        {"/admin.html", HTTP_GET, handle_admin_page, nullptr},
        {"/*", HTTP_GET, handle_wildcard_get, nullptr},
        {"/*", HTTP_HEAD, handle_wildcard_head, nullptr},
    };
    for (const auto& r : ui_routes) {
        httpd_register_uri_handler(s_server, &r);
    }

    ESP_LOGI(TAG, "HTTP Web Server started on port %u", config.server_port);
    return ESP_OK;
}

void web_server_stop(void) {
    if (s_server != nullptr) {
        httpd_stop(s_server);
        s_server = nullptr;
        ESP_LOGI(TAG, "HTTP Web Server stopped");
    }
}

bool web_server_is_running(void) {
    return s_server != nullptr;
}
