// nuc_hub_request() for tests on the PC: one plain connection, opened again once when it is broken.
#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <cstdlib>
#include <cstring>

#include "lab_door/nuc_hub_client.h"

int g_hub_port = 0;
std::atomic<int> g_hub_stall_ms{0};  // the next request takes this much longer

static SOCKET connect_hub(int timeout_ms) {
    static WSADATA data;
    static const int started = WSAStartup(MAKEWORD(2, 2), &data);
    (void)started;
    const SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons(static_cast<u_short>(g_hub_port));
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const DWORD ms = static_cast<DWORD>(timeout_ms);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
    if (connect(s, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0) return s;
    closesocket(s);
    return INVALID_SOCKET;
}

int nuc_hub_request(const char* path, const char* json_body, int timeout_ms, std::string* resp, size_t resp_limit) {
    static SOCKET s = INVALID_SOCKET;
    Sleep(static_cast<DWORD>(g_hub_stall_ms.exchange(0)));
    const std::string body = json_body ? json_body : "";
    const std::string request = std::string(json_body ? "POST " : "GET ") + path +
                                " HTTP/1.1\r\nHost: hub\r\nX-Device-Token: test-token\r\nContent-Type: application/json\r\n"
                                "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (s == INVALID_SOCKET && (s = connect_hub(timeout_ms)) == INVALID_SOCKET) continue;
        send(s, request.data(), static_cast<int>(request.size()), 0);
        std::string answer;
        size_t head = std::string::npos, length = 0;
        char part[8192];
        while (true) {
            if (head == std::string::npos && (head = answer.find("\r\n\r\n")) != std::string::npos) {
                const char* found = std::strstr(answer.c_str(), "ontent-");  // Content-Length or content-length
                while (found && std::strncmp(found + 8, "ength: ", 7) != 0) found = std::strstr(found + 1, "ontent-");
                length = found ? std::strtoul(found + 15, nullptr, 10) : 0;
            }
            if (head != std::string::npos && answer.size() >= head + 4 + length) {
                *resp = answer.substr(head + 4, resp_limit);
                return std::atoi(answer.c_str() + 9);
            }
            const int n = recv(s, part, sizeof(part), 0);
            if (n <= 0) break;
            answer.append(part, n);
        }
        closesocket(s);
        s = INVALID_SOCKET;
    }
    return 0;
}
