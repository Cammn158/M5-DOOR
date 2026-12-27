#pragma once

#include "esp_err.h"

// Line protocol with the Raspberry Pi over the native USB serial port. Every message is one line
// starting with '@'; anything else on the port is ordinary log output.
//   Taiji -> Pi:  @ready <wake word> | @wake <wake word> | @tap
//                 @mic peak=<n> rms=<n> speech=<0|1>   (answer to @mic)
//   Pi -> Taiji:  @send ... (see now_hub.h) | @mic | @hello | @ping | @state <name> | @text <utf8> | @level <0..100>
struct HostLinkCallbacks {
    void (*on_state)(const char* name);
    void (*on_text)(const char* utf8);
    void (*on_level)(int percent);
    void (*on_send)(const char* args);
    void (*on_mic_query)(void);
    void (*on_online)(bool online);  // false when the Pi has been silent for a while
};

esp_err_t host_link_init(const HostLinkCallbacks* cbs, const char* wake_label);
void host_link_send(const char* event, const char* arg);
