#pragma once
// ESP-NOW frames between the Taiji Pi hub and the lab devices: this header, then UTF-8 JSON.
//   HELLO  device -> broadcast  {"name":"đèn lab","kind":"light","state":{...}}  every few seconds and on change
//   CMD    hub -> device        the wanted state, e.g. {"on":true,"brightness":80,"color":"#FFB000"}
//   ACK    device -> hub        same seq as the CMD, JSON is the resulting state
// Commands carry absolute values and are repeated with the same seq until acknowledged.
#include <stdint.h>

#define LAB_NOW_CHANNEL 11  // the lab Wi-Fi's channel, so a device may also join that network
#define LAB_NOW_MAX_FRAME 250

enum LabNowType : uint8_t { LAB_HELLO = 1, LAB_CMD = 2, LAB_ACK = 3 };

struct __attribute__((packed)) LabNowHeader {
    char magic[4];  // "LAB1"
    uint8_t type;
    uint32_t seq;
};

#define LAB_NOW_MAX_JSON (LAB_NOW_MAX_FRAME - sizeof(LabNowHeader))
