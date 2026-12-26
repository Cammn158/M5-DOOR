# Phân Tích Nguyên Nhân Gốc & Kế Hoạch Sửa Lỗi Kết Nối AI Chậm, Lỗi Mạng & Tối Ưu RAM (`waveshare_4b`)

Tài liệu kiểm tra toàn bộ luồng **Wake Word → Mở kênh WSS/TLS → Stream Opus → UI LVGL 3 tầng** trên **Waveshare ESP32-S3-Touch-LCD-4B** (ESP-IDF 5.4, 8 MB Octal PSRAM, ST7701 480×480 RGB LCD) sau 2 đợt nâng cấp UI/UX (`55a19ba`, `7fffc33`).

> [!important] Kết luận kiểm tra nhanh
> Nhận định về **cấu hình RAM chưa hợp lý sau khi nâng cấp UI AI** là **đúng một phần cốt lõi**, nhưng nguyên nhân thực tế là **3 nút thắt cộng hưởng trực tiếp với nhau**:
> 1. **Nút thắt Mạng/WSS:** `WS_NETWORK_TIMEOUT_MS = 3500` và `WS_SEND_BIN_TIMEOUT_MS = 1200` quá ngắn (bị tụt lại so với ngưỡng đã kiểm chứng ở Pha 2), xả Pre-roll quá gắt (`6 ms/khung`), `CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS=y` thực tế **không được `esp_websocket_client` sử dụng**, và `s_sync_http` (NUC Keep-Alive TLS) chưa được xả trước khi mở WSS.
> 2. **Nút thắt RAM nội & Bus PSRAM/Cache:** `access_logger.cc` + `box_audio_codec.cc` đang giữ **`36 KB` Internal DRAM BSS** không cần thiết; Wi-Fi static buffers (`16 RX + 16 TX`) chiếm **`~51.2 KB` Internal DRAM**; mbedTLS + code + rodata + RGB LCD (`20 MB/s`) + WakeNet9 + ảnh 3D WXRDIE (`423 KB`) tranh nhau **1 bus Octal PSRAM 80 MHz** và **32 KB Data Cache / 16 KB Instruction Cache**.
> 3. **Nút thắt Bão vẽ lại LVGL sau commit `7fffc33`:** Đúng khoảnh khắc Core 0 đang chạy TLS Handshake (`XiaozhiState::Connecting`), `screen_eyes.cc` gọi `lv_label_set_text()` và `lv_obj_set_style_*()` **không cache mỗi `45 ms`**, đồng thời co giãn vòng `s_halo` kích thước **`464×264` (53% màn hình)** đè lên ảnh 3D RGBA5658 và chạy fade-in toàn màn hình `140 ms` khi tự chuyển từ mặt Đồng hồ/Dashboard sang mặt Mắt.

---

## 1. Sơ Đồ Chuỗi Cộng Hưởng Gây Chậm & Lỗi Mạng Sau Wake Word

```mermaid
flowchart TD
    WW["Wake Word 'Hi ESP' (Core 1, nhạy)"] --> STATE["Đổi state -> Connecting\nBật Pre-roll 8s PSRAM"]
    STATE --> UI_STORM["Core 0: LVGL auto-focus Fade-In 140ms\n+ anim_tick 45ms gọi lv_label_set_text không cache\n+ s_halo 464x264 đổi size theo Mic VU"]
    STATE --> WSS_OPEN["Core 0: websocket_task mở WSS\n(hoặc chặn thêm HTTPS OTA nếu cache > 30p)"]
    UI_STORM --> BUS["Tranh bus Octal PSRAM 80MHz với RGB LCD 20MB/s\n+ Quét sạch 32KB DCache & 16KB ICache"]
    BUS --> SLOW_TLS["mbedTLS chạy ngoài PSRAM (EXTERNAL_MEM_ALLOC)\nX.509 verify 200 CA + ECDHE kéo dài > 3.5s"]
    NUC["nuc_sync giữ sẵn TLS Keep-Alive\n& Internal DRAM chỉ còn ~44-48 KB"] --> SLOW_TLS
    SLOW_TLS --> TOUT["Vượt WS_NETWORK_TIMEOUT_MS = 3500ms\n-> ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT"]
    TOUT --> RECOV["ws_event_handler thấy pre_roll_active=1\n-> BIT_WS_RECOVER_TURN mở lại vòng 2 (nháy Idle)"]
    RECOV --> BURST["Nếu nối được: Pre-roll xả 6ms/khung\n-> poll_write > 1200ms -> abort_connection()"]
    BURST --> ERR["Người dùng chờ 6-12s rồi nhận lỗi mạng"]
```

---

## 2. Kiểm Kê RAM Thực Tế (Internal DRAM vs PSRAM & Cache)

Số liệu dưới đây được trích trực tiếp từ `xtensa-esp32s3-elf-size` / `xtensa-esp32s3-elf-nm` trên `waveshare_4b/.pio/build/waveshare-4b/firmware.elf`, [sdkconfig.waveshare-4b](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/sdkconfig.waveshare-4b) và mã nguồn hiện tại.

> [!abstract]+ 2.1. Bản đồ chiếm dụng Internal DRAM (SRAM nội ~320–350 KB khả dụng sau ROM/Cache)
> - **Static DRAM & IRAM tràn vào SRAM1 (đo từ `firmware.elf` bản `e270984`, chưa cộng phần tăng ở `55a19ba`/`7fffc33`):**
>   - `.iram0.vectors + .iram0.text` = `93,346 B` → vì `ICache = 16 KB` dùng 16 KB của SRAM0, phần còn lại tràn vào SRAM1 chiếm `.dram0.dummy = 77,056 B` (**75.25 KB**).
>   - `.dram0.data` (`36,888 B`) + `.dram0.bss` (`47,288 B`) = **`84,176 B` (~82.2 KB)**.
>   - **Phát hiện thất thoát lớn trong `.dram0.bss` (từ `nm --size-sort`):**
>     - [access_logger.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/lab_door/access_logger.cc#L26) `s_ring[LOG_MAX_ENTRIES]`: **`16,000 B`** Internal DRAM.
>     - [access_logger.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/lab_door/access_logger.cc#L95) `static AccessLogEntry snap[LOG_MAX_ENTRIES]`: **`16,000 B`** Internal DRAM.
>     - [box_audio_codec.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/boards/waveshare_4b/box_audio_codec.cc#L520) `static int16_t s_tmp[1024 * 2]`: **`4,096 B`** Internal DRAM.
>     - Tổng riêng 3 mảng tĩnh này ăn **`36,096 B` (~35.25 KB)** Internal DRAM dù `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y` đã bật sẵn nhưng không đánh dấu `EXT_RAM_BSS_ATTR`.
> - **Bộ đệm DMA bắt buộc nằm ở Internal DMA SRAM:**
>   - RGB LCD Bounce Buffer ([waveshare_4b_board.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/boards/waveshare_4b/waveshare_4b_board.cc#L161)): `480 × 16 × 2 B × 2 buffer` = **`30,720 B` (30 KB)**.
>   - I2S0 Full-Duplex DMA ([box_audio_codec.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/boards/waveshare_4b/box_audio_codec.cc#L326)): TX (`8×240×4 = 7,680 B`) + RX TDM 4-slot (`8×240×8 = 15,360 B`) = **`23,040 B` (22.5 KB)**.
>   - LVGL Draw Buffer ([waveshare_4b_board.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/boards/waveshare_4b/waveshare_4b_board.cc#L409)): `480 × 10 × 2 B` = **`9,600 B` (9.4 KB)**.
>   - Wi-Fi Static DMA Buffers ([sdkconfig.waveshare-4b](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/sdkconfig.waveshare-4b#L2683-L2687)): `16 static RX × ~1.6 KB` (`~25.6 KB`) + `16 static TX × ~1.6 KB` (`~25.6 KB`) = **`~51.2 KB`**. (Do bật `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y`, Kconfig mặc định tự đẩy `STATIC_RX` từ `10 → 16` và ép `STATIC_TX = 16`).
> - **Stack các task nằm trong Internal DRAM:**
>   - `httpd` (`8 KB`), `app_status` (`6 KB`), `nuc_cmd` (`6 KB`), `nuc_sync` (`6 KB`), `log_flush` (`4 KB`), `dns_captive` (`4 KB`), `esp_event` (`4 KB`), `tiT` lwIP (`4 KB`), `esp_timer` (`3.5 KB`), `wifi` (`~6.6 KB`), `Tmr Svc` (`2 KB`) → tổng **`~54 KB`**.
> - **Hệ quả:** Sau boot và khởi tạo 3 màn hình + WXRDIE + UI AI 3 tầng, `free_int` bị nén sát ngưỡng **`~44–48 KB`**. Cộng thêm `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=512`, mọi cấp phát nhỏ (`cJSON` nodes, `std::string`, header HTTP, struct lwIP/socket) đều chảy vào Internal DRAM gây phân mảnh đúng lúc Wi-Fi/TCP cần cấp phát gói mạng.

> [!info]+ 2.2. Bản đồ chiếm dụng PSRAM (8 MB Octal 80 MHz) & Cổ chai Băng thông / Cache
> - **Dung lượng PSRAM KHÔNG thiếu (~3.5–4.0 MB đang dùng / 8 MB tổng):**
>   - `CONFIG_SPIRAM_FETCH_INSTRUCTIONS=y` + `CONFIG_SPIRAM_RODATA=y`: nạp toàn bộ `.flash.text` (`1.60 MB`) + `.flash.rodata` (`1.05 MB`) = **`~2.66 MB`** vào PSRAM.
>   - Framebuffer RGB 480×480 RGB565: **`460.8 KB`**.
>   - Ảnh 3D WXRDIE ([wxrdie_3d_assets.h](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/wxrdie_3d_assets.h#L86-L453)): 9 ảnh RGBA5658 (`hair`, `nose_norm/devil`, `sclera`, `iris_emerald/ruby`, `heart`, `dollar`, `pacifier`) = **`423,048 B` (~413 KB)**.
>   - Audio rings: Playback jitter ring `160000 × 2 B` (**`320 KB`**) + TX pre-roll ring `131072 × 2 B` (**`256 KB`**) + Ambient ring (`4 KB`).
>   - Stack task PSRAM: `xz_opus_tx` (`32 KB`), `websocket_task` (`16 KB`), `xz_worker` (`12 KB`), `afe_fetch` (`12 KB`), `afe_feed` (`6 KB`), `app_lvgl` (`6 KB`), `audio_out` (`4 KB`).
> - **Vấn đề thực sự ở PSRAM là BĂNG THÔNG & CACHE THRASHING (không phải dung lượng):**
>   - RGB LCD 480×480 16-bit @ PCLK `10 MHz` đọc liên tục **`~20 MB/s`** từ PSRAM (~40% băng thông thực tế của Octal PSRAM 80 MHz).
>   - `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y` ([esp_mem.c](file:///C:/Users/Cam/.platformio/packages/framework-espidf/components/mbedtls/port/esp_mem.c#L18-L19)) đẩy **100% phép toán TLS** (bignum MPI, ECDHE, phân tích X.509 qua 200 CA trong `DEFAULT_FULL`) ra PSRAM.
>   - Khi `app_lvgl` trên **Core 0** vẽ lại hàng loạt ảnh 3D RGBA5658 + text UTF-8 mỗi `45 ms` trong lúc `websocket_task` đang đợi các gói RTT của TLS Handshake, LVGL **đẩy sạch dữ liệu & mã lệnh TLS khỏi `32 KB Data Cache` và `16 KB Instruction Cache`**. Mỗi lần có gói TLS mới tới, Core 0 bị cache miss liên hoàn trên PSRAM, kéo dài TLS handshake lên gấp 2–3 lần.

---

## 3. Năm Nguyên Nhân Gốc Đã Xác Minh Trong Mã Nguồn

> [!danger]+ Nguyên nhân 1 — `WS_NETWORK_TIMEOUT_MS = 3500` và `WS_SEND_BIN_TIMEOUT_MS = 1200` đánh sập TLS & cắt kết nối giữa chừng
> - **Vị trí:** [xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc#L45-L54), [xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc#L905-L925), [xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc#L1158).
> - **Bằng chứng ESP-IDF 5.4:**
>   1. `esp_websocket_client.c:1258` truyền `cfg.network_timeout_ms` (`3500 ms`) thẳng vào `ws_connect()` → `ssl_connect()` → `esp_tls_conn_new_sync()` (`esp_tls.c:552`). Nếu tổng thời gian **DNS + TCP + TLS 1.2 Full Handshake + HTTP 101 Upgrade** qua Cloudflare/Tailscale vượt quá `3.5 s` (rất dễ xảy ra khi PSRAM/Core 0 bận hoặc Wi-Fi rớt 1 gói), `esp_tls` hủy kết nối ngay lập tức với `ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT`.
>   2. `WS_SEND_BIN_TIMEOUT_MS = 1200` truyền vào `esp_websocket_client_send_bin()` và `send_text()`. Trong `esp_websocket_client.c:786-810`, hễ `esp_transport_poll_write()` hết `1200 ms` trả `0`, thư viện **gọi ngay `esp_websocket_client_abort_connection()`** (chính [PHASE2_DEBUG_NOTES.md](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/PHASE2_DEBUG_NOTES.md#L64-L66) trước đây đã chỉ ra cần đặt `send_bin = 5000 ms`, `network_timeout_ms = 18000 ms`, nhưng trong code hiện tại đã bị hạ ngược về `1200 / 3500`).
>   3. Trong lúc xả Pre-roll ([xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc#L923-L925)), độ giãn nhịp chỉ là **`6 ms`/khung** và giới hạn tới `140` khung ([xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc#L281)). Sau 3–4 giây nối mạng, `xz_opus_tx` dồn ~60–70 khung Opus vào socket TLS với tốc độ `~166 gói/giây` → đầy TCP send buffer `16 KB` → `poll_write` vượt `1200 ms` → rớt WS ngay lúc vừa bắt đầu nói!

> [!danger]+ Nguyên nhân 2 — Bão vẽ lại LVGL (Redraw Storm) sau commit `7fffc33` ngay lúc đang `Connecting`
> - **Vị trí:** [screen_eyes.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/screen_eyes.cc#L417-L485), [screen_eyes.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/screen_eyes.cc#L557-L620), [screen_eyes.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/screen_eyes.cc#L2312-L2444), [ui_lcd.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/ui_lcd.cc#L217).
> - **Cơ chế đã xác minh:**
>   1. **Gọi `lv_label_set_text()` & `lv_obj_set_style_*()` ở MỌI KHUNG HÌNH (`45 ms`, ~22 lần/giây) mà không kiểm tra thay đổi:**
>      - `anim_tick_cb()` cuối mỗi tick gọi `update_context_chip()` và `sync_chrome_visibility()` → `update_state_pill()`.
>      - `update_state_pill()` luôn gọi `lv_obj_set_style_bg_color(s_state_dot, ...)` + `lv_label_set_text(s_lbl_state, txt)` (pill nằm đè lên ảnh 3D tóc `s_hair_img` `480×96` RGBA5658 trong PSRAM!).
>      - `sync_chrome_visibility()` luôn gọi `lv_obj_set_style_text_color(s_lbl_sub, ...)` khi `expanded == true`, ép vẽ lại thẻ hội thoại bán trong suốt `444×56` (`LV_OPA_90`) 22 lần/giây!
>      - `update_context_chip()` gọi 3 lần `lv_obj_set_style_*` + `lv_label_set_text(s_lbl_ctx, ...)` 22 lần/giây trong suốt `Thinking` / `Speaking` / chạy MCP tool!
>   2. **Vòng `s_halo` (`464×264`) & kích thước mắt co giãn theo `s_live_mic_level` NGAY KHI ĐANG `Connecting`:**
>      - Tại [screen_eyes.cc:2312-2331](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/screen_eyes.cc#L2312-L2331), thay đổi kích thước `s_halo` làm bẩn vùng chữ nhật **`464×264` (= 53% diện tích màn hình)** đè lên nền gradient + 2 má alpha + tóc 3D + mắt 3D RGBA5658 + mũi 3D. Qua buffer `480×10`, LVGL phải render và đẩy ~26 dải bitmap vào PSRAM liên tục trong đúng lúc TLS đang bắt tay!
>   3. **Chuyển màn hình `LV_SCR_LOAD_ANIM_FADE_IN` (`140 ms`) khi tự focus AI:**
>      - Tại [ui_lcd.cc:217](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/ui_lcd.cc#L217), nếu gọi Wake Word từ mặt Đồng hồ hoặc Dashboard, LVGL chạy hiệu ứng mờ dần toàn khung 480×480 trong `140 ms` đúng khoảnh khắc mở TCP/TLS.

> [!warning]+ Nguyên nhân 3 — `CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS=y` vô tác dụng trên `esp_websocket_client` + `WS_WARM_IDLE_MS = 180s` lệch timeout server + Blocking OTA sau 30 phút
> - **Bằng chứng đã xác minh:**
>   1. Kiểm tra toàn bộ `waveshare_4b/managed_components/espressif__esp_websocket_client/` cho thấy **0 lệnh gọi** `esp_transport_ssl_session_ticket_operation()`. Hơn nữa `close_audio_channel()` gọi `esp_websocket_client_destroy()` xóa sạch handle cũ. Do đó **mọi lần mở WSS mới đều là Full TLS 1.2 Handshake từ đầu** (không resume session).
>   2. [xiaozhi_client.cc:46](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc#L46) đặt `WS_WARM_IDLE_MS = 180000LL` (180 s), lớn hơn ngưỡng cắt của Cloudflare (~100 s) và `xiaozhi-esp32-server` (`120 s` không thoại) → socket rảnh bị phía server cắt trước, gây lỗi/cold-connect bất ngờ ở lượt sau.
>   3. [xiaozhi_client.cc:1098-1107](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc#L1098-L1107): Sau `OTA_CACHE_TTL_MS = 30 phút` (hoặc khi boot OTA bị hụt), lần gọi Wake Word kế tiếp phải gọi **đồng bộ (blocking)** `fetch_ota_config()` (HTTPS POST qua Tailscale Funnel, timeout tới 15 s) RỒI mới mở WSS sang Cloudflare → dính **2 vòng Full TLS nối tiếp**.

> [!warning]+ Nguyên nhân 4 — Thất thoát Internal DRAM & Cấu hình mbedTLS/Wi-Fi chưa tối ưu
> - `access_logger.cc` (`32 KB`) + `box_audio_codec.cc::s_tmp` (`4 KB`) + `dns_captive` stack (`4 KB`) + Wi-Fi static RX/TX `16/16` (`~51.2 KB`, dư so với lưu lượng Opus 24 kbps) chiếm tổng cộng **`~91 KB` Internal DRAM** có thể thu hồi được hơn **`55 KB`**.
> - `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL=y` nạp tới **200 chứng chỉ CA** trong khi Cloudflare & Tailscale đều dùng CA phổ biến nằm trong bộ gọn `DEFAULT_CMN`, và `CONFIG_MBEDTLS_SSL_KEEP_PEER_CERTIFICATE=y` giữ lại peer cert suốt vòng đời kết nối không cần thiết (TLS 1.3 không bật).
> - `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=512` làm các cấp phát nhỏ 256–512 B chảy vào Internal DRAM đang chật.

> [!warning]+ Nguyên nhân 5 — Xung đột TLS Keep-Alive từ `nuc_sync` & Bug vòng lặp `BIT_WS_RECOVER_TURN` lúc đang `Connecting`
> - **NUC TLS Keep-Alive:** Commit `1e7e105` đã thêm `s_sync_http.invalidate()` trong `nuc_hub_intercom_start()` ([nuc_hub_client.cc:873](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/lab_door/nuc_hub_client.cc#L873)), nhưng `xiaozhi` khi mở WSS **chưa gọi `nuc_hub_release_idle_sync_socket()`** để trả socket TLS rảnh & RAM trước khi handshake.
> - **Bug `BIT_WS_RECOVER_TURN`:** Tại [xiaozhi_client.cc:688](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc#L688) và [733](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc#L733), khi đang `Connecting` (chưa từng kết nối được), cờ `pre_roll_active == true` vẫn kích hoạt `BIT_WS_RECOVER_TURN` → dòng [1230](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc#L1230) đặt ngược UI về `XiaozhiState::Idle` rồi mở lại WSS thêm 1 vòng timeout nữa; đồng thời `open_audio_channel()` chưa kiểm tra `wifi_dual_is_sta_connected()` ngay đầu hàm để báo lỗi tức thì khi mất Wi-Fi.

---

## 4. Kế Hoạch Sửa Chi Tiết Theo 4 Chặng

```mermaid
flowchart TD
    P1["Chặng 1 (Ưu tiên cao nhất)\nSửa Timeout WSS/TLS, Pre-roll, OTA nền & Xả NUC TLS"]
    P2["Chặng 2 (Tối ưu RAM & Cache)\nThu hồi ~55 KB Internal DRAM + Tinh chỉnh sdkconfig"]
    P3["Chặng 3 (Dập bão vẽ lại UI)\nCache LVGL text/style + Nhường bus lúc Connecting"]
    P4["Chặng 4 (Nâng cao / Tùy chọn)\nPre-warm thông minh + Kiểm tra Wi-Fi AP/Channel"]

    P1 --> P2
    P2 --> P3
    P3 --> P4
```

---

### Chặng 1 — Sửa Timeout WSS/TLS, Nhịp Xả Pre-roll, OTA Nền & Xả NUC TLS

> [!tip]+ 1.1. [xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc)
> - **Khôi phục timeout chuẩn cho WSS qua Cloudflare/Internet (dòng 45–54):**
>   - `WS_NETWORK_TIMEOUT_MS`: `3500` → **`12000`** (cho đủ thời gian DNS + TCP + TLS 1.2 + HTTP 101 mà không cắt oan khi có jitter).
>   - `WS_CONNECT_TIMEOUT_MS`: `12000LL` → **`18000LL`** (lớn hơn `WS_NETWORK_TIMEOUT_MS` + thời gian `hello ACK`).
>   - `WS_SEND_BIN_TIMEOUT_MS`: `1200` → **`4500`** (tránh `poll_write` trả `0` làm `esp_websocket_client` tự gọi `abort_connection()`).
>   - `WS_SEND_JSON_MTX_MS`: `1800` → **`5000`** (lớn hơn `WS_SEND_BIN_TIMEOUT_MS` để `listen: stop` / `abort` không trượt khóa mutex khi TX đang chờ mạng).
>   - `WS_WARM_IDLE_MS`: `180000LL` → **`90000LL`** (90 s — nằm gọn dưới ngưỡng cắt 100 s của Cloudflare và 120 s của server).
> - **Giãn nhịp xả Pre-roll tránh nghẽn TCP (dòng 281 & 924):**
>   - Giảm giới hạn burst pre-roll từ `140` → **`85` khung** (~5.1 s thoại đầu, đủ che cả cold connect chậm nhất) và tăng `vTaskDelay` trong nhánh `pre_roll_draining` từ `6 ms` → **`14 ms`**.
>   - Hạ `TX_PCM_RING_SAMPLES` từ `131072` (256 KB) về `98304` (192 KB, ~6.1 s — vẫn rất dư mà gọn cache hơn).
> - **Loại bỏ hoàn toàn độ trễ OTA lúc gọi Wake Word:**
>   - Thêm làm mới OTA nền trong `xiaozhi_worker_task`: khi đang `XiaozhiState::Idle`, `wifi_dual_is_sta_connected()`, không có `ws_connected`, và `(now_ms() - g_ctx.cached_ota_ms) >= 25 phút` → tự gọi `fetch_ota_config()` âm thầm trong nền. Lúc người dùng gọi `"Hi ESP"`, `cached_ws_url` + `cached_ws_token` luôn sẵn sàng `0 ms`.
> - **Kiểm tra Wi-Fi & xả NUC idle TLS trước khi mở WSS (`open_audio_channel`):**
>   - Ngay đầu `open_audio_channel()`: nếu `!wifi_dual_is_sta_connected()` → báo ngay `XiaozhiState::Error` với dòng `"Chưa kết nối Wi-Fi"` thay vì đợi timeout.
>   - Gọi hàm mới `nuc_hub_release_sync_socket()` (xả `s_sync_http` giống cách `nuc_hub_intercom_start()` đã làm) trước `esp_websocket_client_init(&cfg)` để giải phóng socket + buffer TLS trên Core 0.
> - **Sửa lỗi `BIT_WS_RECOVER_TURN` (dòng 688, 733, 1230):**
>   - Đổi `set_state_and_notify(XiaozhiState::Idle, ...)` tại dòng 1230 → `set_state_and_notify(XiaozhiState::Connecting, "Đang nối lại AI (giữ câu nói)...")` để không làm giật UI về Idle.
>   - Chỉ kích hoạt `BIT_WS_RECOVER_TURN` khi **đã từng kết nối thành công trong lượt (`hello_acked` trước đó) hoặc vẫn còn `wifi_dual_is_sta_connected()`**; nếu lỗi TLS xảy ra ngay khi chưa vào được server do mạng hỏng (ví dụ DNS fail / không có Internet) thì dừng sớm sau 1 lần thử, tránh treo 2 vòng timeout liên tiếp.
> - **Bổ sung log đo latency từng chặng (telemetry bắt buộc để nghiệm thu):**
>   - Ghi mốc `t_wake_ms`, `t_ws_start_ms`, `t_ws_conn_ms`, `t_hello_ack_ms` và in 1 dòng gọn: `Latency: ota=%lldms ws_tls=%lldms hello=%lldms total=%lldms free_int=%u largest_int=%u`.

> [!tip]+ 1.2. [nuc_hub_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/lab_door/nuc_hub_client.cc) & [nuc_hub_client.h](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/lab_door/nuc_hub_client.h)
> - Xuất hàm `void nuc_hub_release_sync_socket(void)` gọi `s_sync_http.invalidate()` (không đụng `s_cmd_http` để lệnh mở cửa vẫn tức thì, hoặc chỉ invalidate khi `s_sync_http.mtx` rảnh bằng `xSemaphoreTake(..., pdMS_TO_TICKS(50))` để **không bao giờ block `xz_worker`** nếu `nuc_sync` đang dở request!).

---

### Chặng 2 — Tối Ưu RAM Nội (Thu Hồi ~55 KB Internal DRAM), Cache & mbedTLS

> [!abstract]+ 2.1. Đưa các mảng BSS lớn & stack an toàn ra PSRAM (An toàn tuyệt đối với Flash/NVS cache-disabled!)
> - **[access_logger.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/lab_door/access_logger.cc#L26) & [dòng 95](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/lab_door/access_logger.cc#L95):**
>   - Thêm `#include "esp_attr.h"` và gắn `EXT_RAM_BSS_ATTR` cho cả `s_ring[LOG_MAX_ENTRIES]` và `snap[LOG_MAX_ENTRIES]` (lưu ý: `EXT_RAM_BSS_ATTR` chỉ áp dụng cho biến zero-initialized không có constructor phức tạp; `AccessLogEntry` là struct POD thuần gồm mảng `char`, hoàn toàn hợp lệ!).
>   - **Kiểm chứng an toàn Flash:** `log_flush_task` vẫn giữ **stack ở Internal DRAM** (`4096 B`); `persist_snapshot_async()` serialize `snap[i]` sang chuỗi JSON qua `cJSON` rồi gọi `std::fputs()` vào LittleFS, không truy cập `snap` trong lúc SPI Flash tắt cache.
>   - **Thu hồi:** **`+32,000 B` (~31.25 KB) Internal DRAM**.
> - **[box_audio_codec.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/boards/waveshare_4b/box_audio_codec.cc#L520):**
>   - Gắn `EXT_RAM_BSS_ATTR` cho `static int16_t s_tmp[1024 * 2]` (chỉ dùng CPU copy trong `ws4b_audio_read_pcm`, không đưa trực tiếp vào DMA).
>   - **Thu hồi:** **`+4,096 B` (4 KB) Internal DRAM**.
> - **[dns_captive_server.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/net_portal/dns_captive_server.cc#L210):**
>   - Đổi `xTaskCreate(dns_task, ...)` → `xTaskCreatePinnedToCoreWithCaps(dns_task, "dns_captive", 4096, nullptr, 3, &s_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)` (`dns_task` chỉ đọc/gửi UDP thuần túy, 0 thao tác Flash/NVS).
>   - **Thu hồi:** **`+4,096 B` (4 KB) Internal DRAM** (khi AP đang chạy).

> [!abstract]+ 2.2. Tinh chỉnh [sdkconfig.defaults](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/sdkconfig.defaults) & [sdkconfig.waveshare-4b](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/sdkconfig.waveshare-4b)
> - **Giảm Wi-Fi Static DMA Buffers về mức cân bằng cho Voice/REST (tiết kiệm ~19.2 KB Internal DMA SRAM):**
>   - `CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM=10` (từ `16`, giữ `DYNAMIC_RX=32`)
>   - `CONFIG_ESP_WIFI_STATIC_TX_BUFFER_NUM=10` (từ `16`, giữ `CACHE_TX=32`)
>   - `CONFIG_ESP_WIFI_RX_BA_WIN=8` (từ `16`, đảm bảo nhỏ hơn `STATIC_RX_BUFFER_NUM=10` theo chuẩn ESP-IDF)
> - **Giảm phân mảnh Internal DRAM & tăng tốc mbedTLS verify:**
>   - `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=256` (giảm từ `512` → đẩy các cấp phát 257–512 B như buffer chuỗi/cJSON/HTTP header sang PSRAM, giữ Internal DRAM sạch cho DMA & struct nhân nhỏ).
>   - `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_CMN=y` (thay cho `_FULL` 200 certs → rút gọn còn bộ CA phổ biến chứa Let's Encrypt, Google Trust Services, DigiCert mà Cloudflare & Tailscale sử dụng; giảm thời gian quét CA khi handshake và tiết kiệm RODATA trong PSRAM).
>   - `# CONFIG_MBEDTLS_SSL_KEEP_PEER_CERTIFICATE is not set` (giải phóng bộ nhớ giữ peer cert ngay sau khi handshake xong; tương thích hoàn toàn với TLS 1.2 + `MBEDTLS_DYNAMIC_BUFFER=y`).
> - **Bước 2B — Nâng Cache có kiểm chứng (chỉ bật SAU KHI đã xác nhận `free_int >= 95 KB` từ bước 2.1 + 2.2):**
>   - **Ưu tiên 1 (an toàn cao):** Bật `CONFIG_ESP32S3_INSTRUCTION_CACHE_32KB=y` (tốn `16 KB` DRAM do IRAM tràn thêm vào SRAM1 → `free_int` vẫn còn **`~80 KB`**, gấp đôi hiện tại!). Vì firmware đang bật `CONFIG_SPIRAM_FETCH_INSTRUCTIONS=y`, nhân đôi ICache từ `16 KB → 32 KB` giảm rất mạnh instruction cache miss khi chạy đồng thời mbedTLS + LVGL + Wi-Fi trên Core 0.
>   - **Ưu tiên 2 (thử nghiệm A/B nếu vẫn dư RAM):** Bật `CONFIG_ESP32S3_DATA_CACHE_64KB=y` (tốn `32 KB` DRAM → `free_int` còn **`~65 KB`** nếu giữ ICache 16 KB, hoặc **`~50 KB`** nếu bật cả hai — khuyến nghị chỉ chọn **ICache 32 KB + DCache 32 KB** hoặc **ICache 16 KB + DCache 64 KB**, đo thực tế `t_ws_tls` và `free_int` trên `COM25` để chọn phương án nhanh và an toàn nhất!).
>   - *Lưu ý kiểm chứng:* Khi đổi `sdkconfig.defaults`, phải đồng bộ hoặc xóa `sdkconfig.waveshare-4b` để PlatformIO/CMake tái sinh sạch, tránh tình trạng file `sdkconfig.waveshare-4b` cũ ghi đè cấu hình mới.

---

### Chặng 3 — Dập Tắt Bão Vẽ Lại LVGL Sau Nâng Cấp UI (`screen_eyes.cc` & `ui_lcd.cc`)

> [!info]+ 3.1. Cache trạng thái cho 3 hàm bị gọi mỗi `45 ms` trong [screen_eyes.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/screen_eyes.cc)
> - **`update_state_pill()` (dòng 417–445):**
>   - Thêm biến cache `s_pill_last_dot_hex` và `s_pill_last_txt` (so sánh con trỏ hằng hoặc `strcmp`). Chỉ gọi `lv_obj_set_style_bg_color()` và `lv_label_set_text()` khi màu chấm hoặc chuỗi trạng thái **thực sự đổi** → cắt 100% việc vẽ lại pill đè lên ảnh 3D tóc `s_hair_img` 22 lần/giây!
> - **`update_context_chip()` (dòng 447–485):**
>   - Thêm biến cache `s_ctx_last_mode` (`0=hidden, 1=tool, 2=stt, 3=act`) và `s_ctx_last_text[144]`. Chỉ đổi style và gọi `lv_label_set_text(s_lbl_ctx, ...)` khi nội dung thực sự đổi → cắt 100% `realloc` chuỗi PSRAM và vẽ lại chip `420×26` mỗi `45 ms`!
> - **`sync_chrome_visibility()` (dòng 557–620):**
>   - Thêm biến cache `s_sub_lbl_color_hex` để không gọi `lv_obj_set_style_text_color(s_lbl_sub, ...)` ở mỗi tick `45 ms` khi màu chữ không đổi → cắt 100% việc vẽ lại toàn bộ thẻ `s_sub_pill` (`444×56`, `LV_OPA_90`) 22 lần/giây!

> [!info]+ 3.2. Chế độ "Nhường Bus Kết Nối" khi `XiaozhiState::Connecting` ([screen_eyes.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/screen_eyes.cc) & [ui_lcd.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/ui_lcd.cc))
> - **Giảm nhịp vẽ mặt mắt khi đang bắt tay TLS (`anim_tick_cb`, [screen_eyes.cc:1788](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/screen_eyes.cc#L1788)):**
>   - Khi `s_xz_state == XiaozhiState::Connecting`: chỉ cập nhật animation ở **1 trong mỗi 4 tick** (`180 ms` ≈ 5.5 FPS thay vì 22 FPS), vẫn giữ kiểm tra `s_touch_down` (PTT) và `state_changed` bình thường.
> - **Tắt co giãn `s_halo` (`464×264`) & `mic_boost` trong lúc `Connecting` (và tối ưu trong `Listening`):**
>   - Tại [screen_eyes.cc:2063](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/screen_eyes.cc#L2063) và [2312](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/screen_eyes.cc#L2312):
>     - Khi `Connecting`: **không** thay đổi kích thước `s_halo` hay `w_l/h_l` theo `s_live_mic_level`; giữ hình học mắt ổn định và chỉ để thanh `s_prog_fill` (`444×4` = 1,776 px, nhỏ hơn `s_halo` tới **69 lần!**) + viền `AmbientEdge` phản hồi.
>     - Khi `Listening`: giữ kích thước `s_halo` **cố định** (không cộng `mic_pulse` làm invalidate vùng `464×264` đè lên 3D mắt mỗi khung hình), chỉ đổi màu viền `s_halo` theo `s_live_vad_speech` (xanh lá khi nhận giọng / xanh lơ khi chờ), còn độ nhạy Live Mic VU thể hiện siêu mượt qua thanh `s_prog_fill` (`444×4`) và 5-Bar EQ (`100×32`)!
> - **Bỏ hiệu ứng Fade-In toàn màn hình khi tự focus sang mặt Eyes ([ui_lcd.cc:217](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/ui_lcd.cc#L217)):**
>   - Đổi `switch_to_face(UiFace::Eyes, LV_SCR_LOAD_ANIM_FADE_IN, 140)` → `switch_to_face(UiFace::Eyes, LV_SCR_LOAD_ANIM_NONE, 0)` để mặt Mắt hiện tức thì và không ngốn 140 ms alpha-blending 480×480 đúng lúc bắt đầu mở WSS.

---

### Chặng 4 — Tùy Chọn Nâng Cao Để Đẩy Độ Trễ Xuống Cực Thấp & Kiểm Tra Mạng

> [!tip]+ 4.1. Kiểm tra cấu hình Wi-Fi vận hành (không cần sửa code, kiểm tra ngay trên `/admin`)
> - **Chế độ SoftAP (`ap_mode`):** Đảm bảo đặt `OfflineFallback` (`ap_mode = 2`, mặc định) hoặc `Off` (`ap_mode = 1`) khi đã nối Wi-Fi Lab. Nếu để `AlwaysOn` (`ap_mode = 0`), SoftAP cố định kênh `6` ([wifi_dual_manager.cc:23](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/net_portal/wifi_dual_manager.cc#L23)) sẽ ép radio 2.4 GHz nhảy kênh liên tục nếu router STA không ở kênh 6 → mất gói TLS và tăng độ trễ gấp 3–5×.
> - **Sóng Wi-Fi (`rssi`):** Theo dõi log `rssi=` trên Serial. Nếu `rssi < -75 dBm`, cân nhắc đặt lại vị trí panel hoặc nối AP gần bàn hơn.
> - **Kiểm tra endpoint OTA vs WS:** Hiện `DEFAULT_OTA_URL` đi qua Tailscale Funnel (`aclab-3.tail700392.ts.net`), còn `ws_url` từ OTA đi qua Cloudflare (`xiaozhi.blong.id.vn`). Nếu server Xiaozhi nằm trong **cùng mạng LAN** với Waveshare 4B, cấu hình `ws_url` LAN nội bộ (hoặc không qua 2 lớp proxy Internet) sẽ giảm TLS + RTT từ `~1.0–1.5 s` xuống **`< 150 ms`**.

> [!info]+ 4.2. Tùy chọn giảm Cold-Connect xuống ~0.4s (nếu sau Chặng 1–3 vẫn muốn nhanh hơn nữa)
> - **Pre-warm khi chạm màn hình:** Trong `screen_eyes.cc`, nếu người dùng vừa đánh thức màn hình hoặc bấm giữ PTT, gửi thông báo mở kênh WSS trước ngay ở `LV_EVENT_PRESSED` (trước khi đủ `400 ms` hold).
> - **TLS Session Resumption thực sự (nâng cao):** Vì `espressif__esp_websocket_client` chưa gọi `esp_transport_ssl_session_ticket_operation()`, nếu cần resume TLS 1.2 session sau khi đóng kênh 90 s thì phải thay/patch bước `esp_transport_ssl_init()` hoặc tự giữ `esp_tls_client_session_t*` ở lớp transport riêng. Chỉ nên làm bước này **nếu sau Chặng 1–3 thời gian Cold Connect thực đo vẫn > 1.8 giây**.

---

## 5. Bộ Chỉ Số Đo & Tiêu Chí Nghiệm Thu (`COM25`)

Sau khi áp dụng lần lượt Chặng 1 → Chặng 2 → Chặng 3, nạp firmware và đo trực tiếp trên Serial Monitor (`115200 baud`):

> [!abstract]+ Chỉ tiêu kỹ thuật bắt buộc đạt sau sửa lỗi
> - **Internal DRAM lúc Boot & Standby (`free_int` / `largest_int`):**
>   - Trước sửa: `free_int ≈ 44–48 KB`.
>   - Mục tiêu sau Chặng 2 (trước khi bật ICache 32 KB): **`free_int >= 90 KB`**, `largest_int >= 45 KB`.
>   - Mục tiêu sau Chặng 2B (nếu bật ICache 32 KB): **`free_int >= 75 KB`**, `largest_int >= 35 KB`.
> - **Độ trễ kết nối sau Wake Word (`Latency: ota=... ws_tls=... hello=... total=...`):**
>   - **Cold connect (lần đầu hoặc sau > 90 s rảnh):** `ota = 0 ms` (đã làm mới nền), `ws_tls + hello` mục tiêu **`<= 1.2 – 2.0 s`** (không còn vọt 6–12 s hay timeout 3.5 s).
>   - **Warm connect (trong vòng 90 s từ lượt trước):** **`< 50 ms`** (gần như tức thì).
> - **Độ ổn định mạng khi trò chuyện liên tục:**
>   - Test gọi `"Hi ESP"` 10 lượt liên tiếp (cả lúc đang ở mặt `Eyes`, `Clock`, và `Dashboard`): **0 lần** `WS tcp error`, **0 lần** `Opus TX stalled/failed`, **0 lần** `esp_transport_write() returned 0`.
>   - Test nói câu dài `10–15 s` ngay sau tiếng chime khi đang Cold Connect: Pre-roll xả sạch toàn bộ câu nói không rớt socket, không mất chữ đầu.
> - **Độ ổn định hệ thống:**
>   - Không crash/panic khi kéo thanh trượt độ sáng/âm lượng (ghi NVS), khi lưu log cửa (`access_logger` LittleFS), hoặc khi chuyển qua lại Intercom 2 chiều.
>   - Giữ nguyên bất biến RGB LCD (`# CONFIG_LCD_RGB_ISR_IRAM_SAFE is not set`, `# CONFIG_LCD_RGB_RESTART_IN_VSYNC is not set`) — không lệch hình, không sọc màn hình.
