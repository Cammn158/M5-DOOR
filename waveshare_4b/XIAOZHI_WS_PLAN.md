# Hoạch Định Kết Nối Xiaozhi WebSocket Ổn Định (`waveshare_4b`)

Tài liệu đặc tả lại cơ chế kết nối Xiaozhi cho **Waveshare ESP32-S3-Touch-LCD-4B** theo đúng chuẩn kiến trúc **`78/xiaozhi-esp32` (On-Demand Audio Channel)** kết hợp tối ưu khóa WS, phân nhân CPU Core 0/1 và bộ nhớ ESP32-S3.

> [!important] Bất biến hệ thống bắt buộc giữ nguyên
> - **Tách biệt bảo mật AI & Cửa:** `waveshare_4b/main/xiaozhi/` chỉ dùng MCP **chỉ đọc / bấm chuông**, tuyệt đối không gọi trực tiếp điều khiển Relay hoặc API mở khóa trong `main/lab_door/`.
> - **Server hiện tại:**
>   - OTA & AI IoT Console (Tailscale Funnel): `https://aclab-3.tail700392.ts.net/xiaozhi/ota/` (`https://aclab-3.tail700392.ts.net/#/home`)
>   - WebSocket Audio Gateway (OTA trả về, qua Cloudflare): `wss://xiaozhi.blong.id.vn/xiaozhi/v1/`

---

## 1. Vì sao mô hình cũ bị vòng lặp rớt kết nối liên tục

> [!warning] Sai khác cốt lõi so với `78/xiaozhi-esp32` chuẩn
> 1. **Giữ WebSocket luôn mở (Always-On) khi rảnh:**
>    - Firmware hiện tại (`xiaozhi_client.cc`) mở WSS ngay lúc boot và mỗi khi nhận `WEBSOCKET_EVENT_DISCONNECTED` / `CLOSED` / `ERROR` đều đặt `ota_pending_retry = true` sau `6000 ms` — lặp lại vô hạn.
>    - Trong khi đó, `xiaozhi-esp32-server` có cơ chế `close_connection_no_voice_time` (mặc định ~120s) chủ động đóng socket khi không có giọng nói, và proxy Cloudflare/NAT cũng cắt các kết nối rảnh hoặc nghẽn.
>    - Hệ quả: cứ rớt (hoặc hết thời gian rảnh) là thiết bị hủy WS → đợi 6s → gọi lại HTTPS OTA sang Tailscale Funnel → mở lại WSS TLS sang Cloudflare → tốn RAM nội (`free_int ≈ 47 KB`), spam server và rơi vào vòng lặp lỗi vĩnh viễn.
> 2. **Nguyên nhân rớt ngay giữa lúc đang nói (`Error transport_poll_write`, `esp_transport_write() returned 0`):**
>    - `CONFIG_ESP_WS_CLIENT_SEPARATE_TX_LOCK` đang **tắt**: luồng RX/PING và luồng gửi Opus (`xiaozhi_opus_tx_task`) tranh nhau 1 khóa `client->lock`. Tăng timeout `send_bin` lên `3000 ms` làm TX giữ khóa quá lâu, chặn RX đọc PONG/STT/TTS; khi `poll_write` hết 3s trả `0` (`errno=0`), `esp_websocket_client` tự gọi `abort_connection()`.
>    - `send_hello_message()` gọi bên trong callback `WEBSOCKET_EVENT_CONNECTED` (đang giữ `client->lock` rồi xin `g_ctx.tx_mtx`) gây ngược thứ tự khóa với các luồng TX.
>    - `websocket_task` (`tskNO_AFFINITY`, prio `5`) và `xiaozhi_opus_tx_task` (Core 1, prio `4`) đè `afe_feed` (Core 1, prio `3`), cộng với `app_lvgl` chạy `15 ms` (~66 FPS) cùng RGB LCD DMA (`10 MHz` PSRAM) gây `W AFE: Ringbuffer of AFE is empty` và kéo dài TLS handshake lên `6–10 s` (trong khi cùng endpoint đo từ PC chỉ `251 ms`).
>    - `CONFIG_LWIP_IPV6=y` bật dư thừa trên tên miền có 2 bản ghi `AAAA` (`xiaozhi.blong.id.vn`), và `CONFIG_MBEDTLS_DYNAMIC_BUFFER` đang tắt.

---

## 2. Kiến Trúc Kết Nối Chuẩn `78/xiaozhi-esp32` (On-Demand Audio Channel)

```mermaid
flowchart TD
    BOOT["Boot & STA Got IP"] --> OTA["OTA Check 1 lần\nPOST /xiaozhi/ota/"]
    OTA --> ACT{"Có activation\ncode (act=1)?"}
    ACT -- "Có" --> WAIT_ACT["Hiện mã 6 số + MAC\nPoll OTA mỗi 10s"]
    WAIT_ACT --> OTA
    ACT -- "Không (act=0, ws=1)" --> CACHE["Lưu cache ws_url + ws_token\nDừng poll OTA, KHÔNG mở WS"]
    CACHE --> IDLE["Idle / Standby\n(Socket đóng, RAM trống, WakeNet chạy)"]

    IDLE -- "Wake Word / Chạm màn hình" --> OPEN["OpenAudioChannel()\nKết nối WSS bằng cache"]
    OPEN --> OPEN_OK{"WSS + hello\nACK OK?"}
    OPEN_OK -- "Lỗi 401/403 hoặc\nchưa có cache" --> RE_OTA["Refresh OTA 1 lần\nThử lại WSS 1 lần"]
    RE_OTA --> OPEN_OK
    OPEN_OK -- "Vẫn thất bại" --> FAIL_IDLE["Báo lỗi ngắn trên UI\nDừng hẳn -> về Idle (KHÔNG lặp)"]
    OPEN_OK -- "OK" --> CONV["Phiên hội thoại\nListening -> Thinking -> Speaking"]

    CONV --> FOLLOW["Cửa sổ Follow-up\n(giữ WS mở theo follow_up_sec)"]
    FOLLOW -- "Có giọng nói (VAD)" --> CONV
    FOLLOW -- "Hết giờ / Hủy / Server đóng" --> CLOSE["CloseAudioChannel()\nĐóng sạch WS & giải phóng TLS"]
    CLOSE --> IDLE
```

### Quy tắc vòng đời kết nối (State Lifecycle Rules)

> [!info]+ Nguyên tắc chặn tuyệt đối vòng lặp lỗi
> - **Không auto-reconnect khi ở `Idle`:** Khi socket đóng hoặc hết `follow_up_sec`, đóng hẳn `esp_websocket_client` (`stop` + `destroy`), không đặt timer reconnect.
> - **Chỉ poll OTA định kỳ trong 1 trường hợp duy nhất:** Khi thiết bị **chưa kích hoạt** (`act=1`, cần người dùng nhập mã 6 số trên `https://aclab-3.tail700392.ts.net/#/home`), chu kỳ `10 s`. Khi OTA đã trả `act=0, ws=1`, tắt poll OTA hoàn toàn.
> - **Nếu OTA thất bại lúc mới có Wi-Fi:** Thử lại có giới hạn (tối đa `3` lần, backoff `5 s → 15 s → 30 s`), sau đó dừng; khi người dùng gọi Wake Word / chạm màn hình hoặc bấm nút làm mới ở `/admin` sẽ thử lại 1 lượt.
> - **Tái sử dụng cache `ws_url` + `ws_token`:** Khi gọi `OpenAudioChannel()`, kết nối thẳng tới `wss://xiaozhi.blong.id.vn/xiaozhi/v1/` bằng token đã lưu (bỏ qua 1–3s gọi Tailscale Funnel). Chỉ làm mới OTA nếu handshake trả HTTP `401`/`403`, token quá `30 phút`, hoặc đổi cấu hình ở `/admin`.
> - **Ngữ nghĩa hiển thị UI (`xiaozhi_is_connected()`):**
>   - `ota_ready` (`ws_url` hợp lệ & không còn `activation_code`) biểu thị thiết bị đã đăng ký và sẵn sàng trên badge UI (`• AI` / `Trực tuyến`), tránh hiểu nhầm "Ngoại tuyến" khi kênh audio đang đóng ở trạng thái Standby.
>   - Trạng thái thực của phiên audio thể hiện qua `XiaozhiState` (`Idle`, `Listening`, `Thinking`, `Speaking`, `Error`).

---

## 3. Phân Bổ Nhân CPU, Ưu Tiên & Cấu Hình `sdkconfig`

### 3.1. Phân bổ Core 0 (Mạng/TLS) vs Core 1 (Audio/UI)

> [!abstract]+ Sơ đồ tài nguyên sau tối ưu
> - **Core 0 — Network, TLS & Control:**
>   - `wifi` (IDF mặc định, prio `23`)
>   - `tiT` lwIP TCPIP (`CONFIG_LWIP_TCPIP_TASK_AFFINITY_CPU0=y`, prio `18`)
>   - `websocket_task` (`task_core_id_set = true`, `task_core_id = 0`, prio `5`, stack `16384` PSRAM)
>   - `nuc_cmd` (prio `5`) · `xz_worker` (prio `4`) · `nuc_sync` (prio `3`) · `app_status` (prio `3`)
> - **Core 1 — Realtime Audio & LCD:**
>   - ST7701 RGB LCD GDMA ISR
>   - `audio_out` (prio `6`)
>   - `afe_feed` (**nâng từ prio `3` → `5`** — đọc I2S TDM 32ms/lần rồi sleep, chấm dứt `AFE: Ringbuffer empty`)
>   - `afe_sr` (prio `3`) · `afe_fetch` (prio `3`)
>   - `xz_opus_tx` (**hạ từ prio `4` → `3`**, kiểm tra mã lỗi TX & xả khung cũ khi nghẽn)
>   - `app_lvgl` (prio `3`, giảm chu kỳ từ `15 ms` → `30 ms` ≈ 33 FPS để giảm 50% tải PSRAM)

### 3.2. Thay đổi `sdkconfig.defaults` & `sdkconfig.waveshare-4b`

> [!tip]+ Danh sách Kconfig đã xác minh tồn tại trong ESP-IDF 5.4 & `esp_websocket_client`
> - `CONFIG_ESP_WS_CLIENT_SEPARATE_TX_LOCK=y`
> - `CONFIG_ESP_WS_CLIENT_TX_LOCK_TIMEOUT_MS=2000`
> - `CONFIG_LWIP_IPV6=n`
> - `CONFIG_LWIP_TCPIP_TASK_AFFINITY_CPU0=y`
> - `CONFIG_MBEDTLS_DYNAMIC_BUFFER=y`
> - `CONFIG_MBEDTLS_DYNAMIC_FREE_CONFIG_DATA=y`
> - `CONFIG_MBEDTLS_DYNAMIC_FREE_CA_CERT=y`

---

## 4. Chi Tiết Thay Đổi Theo Từng File

1. [waveshare_4b/sdkconfig.defaults](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/sdkconfig.defaults) & [waveshare_4b/sdkconfig.waveshare-4b](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/sdkconfig.waveshare-4b):
   - Áp dụng 7 tùy chọn Kconfig ở Mục 3.2.
2. [waveshare_4b/main/xiaozhi/xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc):
   - Tách rõ `fetch_ota_config()` (chỉ lấy URL/token hoặc mã kích hoạt) và `open_audio_channel()` / `close_audio_channel()` (mở/đóng WSS theo nhu cầu).
   - Loại bỏ hoàn toàn vòng lặp tự reconnect sau `WEBSOCKET_EVENT_DISCONNECTED` / `CLOSED` / `ERROR`.
   - Đưa `send_hello_message()` ra khỏi `WEBSOCKET_EVENT_CONNECTED` sang bit `BIT_SEND_HELLO` trên `xiaozhi_worker_task`.
   - Bật `task_core_id_set = true`, `task_core_id = 0`, `keep_alive_enable = true` (`15/5/3`), `ping_interval_sec = 25`, `pingpong_timeout_sec = 60`, `network_timeout_ms = 12000`, `disable_auto_reconnect = true`.
   - Trong `xiaozhi_opus_tx_task`: hạ prio xuống `3`, giới hạn backlog `tx_ring` (bỏ khung cũ nếu tồn > 3 khung), đặt `send_bin` timeout `1200 ms`, kiểm tra giá trị trả về `<= 0` để dừng stream sạch sẽ thay vì dồn gói vào socket nghẽn.
   - Đóng kênh WS tự động khi hết `follow_up_until_ms` hoặc quá `15 s` Thinking timeout hoặc người dùng bấm dừng.
   - Sửa log `WEBSOCKET_EVENT_ERROR` chỉ in `tls/sock_errno` khi `error_type == WEBSOCKET_ERROR_TYPE_TCP_TRANSPORT` kèm `wifi RSSI` & `free_int`.
3. [waveshare_4b/main/xiaozhi/wake_word_engine.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/wake_word_engine.cc):
   - Nâng priority `afe_feed_task` từ `3` → `5` trên Core 1.
4. [waveshare_4b/main/application.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/application.cc):
   - Chỉnh `LVGL_LOOP_PERIOD_MS` từ `15` → `30`.

---

## 5. Tiêu Chí Nghiệm Thu (Verification Checklist)

1. **Build:** `pio run` trong `waveshare_4b/` trả `exit code 0`.
2. **Standby không lỗi:** Sau khi boot & OTA `HTTP 200 (ws=1, act=0)`, để yên 5–10 phút **không có bất kỳ dòng `WS error` / `WS disconnected` / OTA spam nào**; `free_int` cao hơn rõ rệt so với mức `47 KB` hiện tại.
3. **Mở phiên nhanh:** Gọi Wake Word hoặc chạm màn hình → kết nối WSS + `hello ACK` hoàn tất trong ~1–2 giây, phát chime và bắt đầu stream Opus.
4. **Không rớt giữa câu nói:** Nói liên tục 10–15 giây → không còn `W AFE: Ringbuffer of AFE is empty`, không còn `E transport_ws: Error transport_poll_write`, nhận STT + phát TTS trọn vẹn.
5. **Tự đóng sạch sau hội thoại:** Sau `follow_up_sec` không nói tiếp → log đóng kênh audio sạch và về `Idle` sẵn sàng cho lần gọi kế tiếp.
6. **Kiểm toán bảo mật:** 0 tham chiếu tới `relay_controller` / mở cửa trong `waveshare_4b/main/xiaozhi/`.

---

## 6. Hoạch Định Pha 2: Tăng Âm Lượng Loa, Giảm Trễ Wake Word & Local VAD Tự Nhận Nói/Dừng

### 6.1. Nguyên nhân gốc & phương án 3 hạng mục

> [!abstract]+ 1. Loa rất nhỏ dù đã kéo 100% trên Web ([box_audio_codec.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/boards/waveshare_4b/box_audio_codec.cc))
> - **Nguyên nhân đã xác minh (`es8311.c` + `esp_codec_dev_vol.c`):**
>   - `ES8311_DAC_REG32` hỗ trợ dải `-95.5 dB .. +32.0 dB` (`0x00 .. 0xFF`).
>   - Tuy nhiên `esp_codec_dev_set_out_vol(100)` mặc định chỉ ánh xạ tối đa tới `0 dB` (cộng bù `hw_gain` `-3.6 dB` → khoảng `+3.6 dB`), bỏ phí hơn `+28 dB` headroom DAC phần cứng, trong khi âm thanh TTS (`AIVISION TTS`) có biên độ RMS khá thấp.
> - **Phương án xử lý:**
>   1. Cấu hình bảng đường cong âm lượng (`esp_codec_dev_set_vol_curve`) cho `s_output_dev` ánh xạ `1%..100%` → `-45 dB .. +15 dB` (mức `80%` ≈ `+9 dB`, `100%` ≈ `+15 dB` phần cứng ES8311, đủ to và không vỡ tiếng/làm quá tải AEC).
>   2. Thêm khuếch đại mềm PCM (`1.6x` kèm clamp `int16_t` chống méo) riêng cho luồng phát TTS trong `audio_playback_task` (giữ nguyên biên độ tiếng chime để không bị chói tai).

> [!abstract]+ 2. Kết nối WS mỗi lần gọi Wake Word mất ~3.4 s ([xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc) & `sdkconfig`)
> - **Nguyên nhân:** Đóng WS ngay sau `8 s` (`follow_up_sec`), nên lần gọi Wake Word kế tiếp phải bắt tay lại toàn bộ TCP + TLS 1.2 + HTTP 101 qua Cloudflare (`~3.4 s`).
> - **Phương án 3 lớp (giảm độ trễ cảm nhận về gần `0 ms`, không gây vòng lặp lỗi):**
>   1. **Pre-roll Audio Buffer (`4.0 s` trên PSRAM):** Mở rộng `TX_PCM_RING_SAMPLES` từ `8192` (`0.5 s`) → `65536` (`4.0 s` ≈ 128 KB PSRAM). Ngay khi Wake Word nổ chuông, **thu âm ngay vào `tx_ring` song song với quá trình mở WSS trên Core 0** — người dùng nói ngay lập tức mà không bị mất chữ đầu; khi `hello ACK` về, `xz_opus_tx` xả nhanh các khung đệm lên server.
>   2. **Tách `follow_up_sec` (`8 s`) khỏi `WS_WARM_IDLE_MS` (`75 s`):** Hết `8 s` follow-up thì tắt tự nghe VAD (về `Idle` bình thường, phải gọi Wake Word mới nghe), nhưng **giữ socket WS ấm thêm `75 s`** (dưới ngưỡng 100 s Cloudflare & 120 s server). Trong `75 s` này, gọi Wake Word lại sẽ mở lượt nghe trong **`0 ms`**. Quá `75 s` không dùng mới đóng sạch WS (không auto-reconnect).
>   3. **Bật TLS Session Tickets:** Thêm `CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS=y` (mbedTLS đã bật sẵn `CONFIG_MBEDTLS_CLIENT_SSL_SESSION_TICKETS=y`) giúp rút ngắn thời gian TLS handshake khi mở lại sau 75 s ngủ.

> [!abstract]+ 3. Local VAD (`VADNet1`) tự nhận diện lúc bắt đầu nói & nói xong ([xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc))
> - **Nguyên nhân:** `on_afe_vad_change()` hiện bỏ qua hoàn toàn `speaking == false`, nên mạch đẩy khung Opus im lặng liên tục chờ server tự cắt.
> - **Phương án xử lý:**
>   1. Theo dõi `vad_speaking`, `heard_speech_in_turn`, `listen_started_ms`, `silence_since_ms`.
>   2. **Bắt đầu nói (`VAD_SPEECH`):** Đánh dấu `heard_speech_in_turn = true`, xóa bộ đếm im lặng. Trong cửa sổ `follow_up_sec`, tự động bắt đầu lượt nghe mới mà không cần gọi lại Wake Word.
>   3. **Nói xong (`VAD_SILENCE` liên tục `1200 ms` sau khi đã có tiếng nói):** Tự động gọi `stop_listening_turn()` (`listen: stop`) → chuyển sang `Thinking` ngay, server trả STT/LLM/TTS nhanh hơn và tiết kiệm băng thông Wi-Fi.
>   4. **Gọi nhầm / không nói (`5000 ms` không thấy `VAD_SPEECH`):** Tự động dừng nghe (`listen: stop`) và về `Idle` (giữ WS ấm 75 s), chấm dứt tình trạng bơm 100+ khung nhiễu phòng.

### 6.2. Luồng hoạt động sau Pha 2

```mermaid
flowchart TD
    WW["Wake Word / 1 chạm"] --> PREROLL["Phát chime + Bật thu Pre-roll vào tx_ring (4s PSRAM)"]
    PREROLL --> CHECK{"WS đang ấm\n(trong 75s)?"}
    CHECK -- "Có (0 ms)" --> LISTEN["Gửi listen: start -> Stream Opus ngay"]
    CHECK -- "Chưa" --> CONN["Mở WSS song song Core 0 (TLS Session Ticket)"]
    CONN --> LISTEN
    LISTEN --> VAD{"Local VADNet1"}
    VAD -- "Có tiếng nói -> Im lặng 1.2s" --> STOP["Tự gửi listen: stop -> Thinking -> TTS"]
    VAD -- "Không nói quá 5s" --> IDLE_WARM["Về Idle (giữ WS ấm 75s)"]
    STOP --> FOLLOW["Cửa sổ Follow-up (8s): VAD tự mở lượt tiếp"]
    FOLLOW -- "Hết 8s không nói" --> IDLE_WARM
    IDLE_WARM -- "Quá 75s không tương tác" --> CLOSE["CloseAudioChannel() sạch, không lặp"]
```

### 6.3. Danh sách file sẽ sửa ở Pha 2
1. [waveshare_4b/main/boards/waveshare_4b/box_audio_codec.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/boards/waveshare_4b/box_audio_codec.cc): thêm đường cong âm lượng phần cứng ES8311 (`-45 .. +15 dB`) + soft-boost `1.6x` cho TTS PCM.
2. [waveshare_4b/main/xiaozhi/xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc): Pre-roll `4s` PSRAM + Warm-Idle `75 s` tách khỏi `follow_up_sec` + Local VAD auto-start / auto-stop (`1.2 s` im lặng, `5 s` no-speech timeout) + log rõ kết quả `send_hello_message()`.
3. [waveshare_4b/main/lab_door/nuc_hub_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/lab_door/nuc_hub_client.cc): tạm dừng `nuc_sync` polling khi Xiaozhi đang mở/stream phiên audio (không ảnh hưởng `nuc_cmd` mở cửa) và giãn chu kỳ poll HTTPS `4 s → 8 s` để tránh 2 phiên TLS chạy đè nhau.
4. [waveshare_4b/main/net_portal/wifi_dual_manager.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/net_portal/wifi_dual_manager.cc): đặt `WIFI_BW_HT20` và `esp_wifi_set_max_tx_power(80)` (20 dBm) cho STA để ổn định link 2.4GHz khi `rssi ≈ -72 dBm`.
5. [waveshare_4b/sdkconfig.defaults](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/sdkconfig.defaults) & [waveshare_4b/sdkconfig.waveshare-4b](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/sdkconfig.waveshare-4b): bật `CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS=y`.

### 6.4. Tiêu chí nghiệm thu Pha 2
1. `pio run` trả `exit code 0`, kiểm toán bảo mật `PASS`.
2. Âm lượng loa ở mức `80–100%` to rõ gấp nhiều lần trước, không bị rè/cắt tiếng và AEC vẫn ngắt lời được.
3. Gọi `Hi ESP` lần 1 nói ngay sau tiếng *ting* không bị mất chữ đầu; gọi lại trong vòng `75 s` kết nối **`0 ms`**.
4. Nói xong câu → mạch tự log `Local VAD end-of-speech (1.2s silence)` và chuyển `Thinking` ngay mà không bơm thừa khung Opus.
