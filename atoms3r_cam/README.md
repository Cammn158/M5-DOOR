# AtomS3R-Cam — Door Relay & Autonomous Face Recognition Firmware (v2.0)

Standalone **ESP-IDF v5.3+** (`esp32s3`) firmware for **M5Stack AtomS3R-Cam** (`ESP32-S3-PICO-1-N8R8`, 8MB Flash, 8MB Octal PSRAM, `GC0308` camera) mounted at the main lab door.

## Role in the 3-Node Architecture
- **Runs the edge face-recognition algorithm** (`esp-dl`) and evaluates the synced Mon–Sun schedule + Lockdown policy stored in NVS.
- **Directly drives the Door Relay** via **Grove Port A** using a strictly **one-shot auto-off pulse** (`3000 ms` default, `esp_timer`, safe OFF on boot — never holds HIGH/LOW continuously).
- **Communicates with the Intel NUC Hub over USB-C (USB Serial/JTAG CDC)** for power, remote unlock commands (Tailscale Funnel + M5 Core2 desk controller), live preview streaming, face enrollment, and clock/schedule sync.

## Hardware Pinout (`main/cam_pins.h`)

### Door Relay — Grove Port A (HY2.0-4P)
Plug a standard 4-pin Grove cable directly into **M5Stack Mini 3A Relay Unit (U023)**:
| Wire | AtomS3R-Cam Port A | M5 Relay Unit (U023) | Function |
| :--- | :--- | :--- | :--- |
| **Black** | `GND` | `GND` | Ground |
| **Red** | `5V` | `5V` | Relay coil power |
| **Yellow** | **`GPIO_NUM_2`** | **`DIN` (Signal)** | **Default Relay Trigger (Active HIGH, 3s pulse)** |
| **White** | `GPIO_NUM_1` | `NC` | Alternate configurable GPIO |

### USB-C -> Intel NUC
- Native ESP32-S3 USB Serial/JTAG (`GPIO 19/20`) — connects directly to NUC (`/dev/ttyACM*` or `COMx`, VID `0x303A`).

### GC0308 Camera
- `CAM_PWDN`: `GPIO_NUM_18` (Active LOW, delayed >= 500 ms before init)
- `XCLK=21`, `SIOD=12`, `SIOC=9`, `VSYNC=10`, `HREF=14`, `PCLK=40`, `D0..D7={3,42,46,48,4,17,11,13}`

## USB-C JSON-Lines Protocol

### NUC -> AtomS3R-Cam
- `{"cmd":"ping"}\n` / `{"cmd":"status"}\n`
- `{"cmd":"unlock","pulse_ms":3000,"src":"funnel_pin|m5_desk|admin_funnel","actor":"..."}\n`
- `{"cmd":"lock"}\n` (immediately forces relay OFF)
- `{"cmd":"sync_time","epoch":1735000000,"tz_min":420}\n`
- `{"cmd":"set_policy","lockdown":false,"auto_unlock":true,"pulse_ms":3000,"relay_gpio":2,"relay_active":1,"min_conf":0.58,"cooldown_ms":5000,"tz_min":420,"schedule":[[1,700,2200],...]}\n`
- `{"cmd":"list"}\n` / `{"cmd":"enroll","name":"Alice"}\n` / `{"cmd":"delete","id":1}\n` / `{"cmd":"clear"}\n`
- `{"cmd":"preview","on":true|false}\n` / `{"cmd":"rotate","deg":0|90|180|270}\n`

### AtomS3R-Cam -> NUC
- `{"evt":"ready","fw":"2.0","faces":<int>}\n`
- `{"evt":"status",...}\n`
- `{"evt":"door_unlock","src":"face|m5_desk|...","actor":"...","pulse_ms":3000}\n`
- `{"evt":"door_denied","src":"face","actor":"...","reason":"outside_schedule|lockdown|clock_unsynced"}\n`
- `{"evt":"door_locked"}\n`
- `{"evt":"time_synced","epoch":...,"iso":"..."}\n`
- `{"evt":"policy","ok":true}\n`
- `{"evt":"match","id":1,"name":"Alice","conf":0.92}\n` / `{"evt":"unknown","conf":0.41}\n`

## Build & Flash (PlatformIO / ESP-IDF v5.3+)
```powershell
cd atoms3r_cam
pio run -t upload
```
