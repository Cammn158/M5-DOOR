# Nhật Ký Triển Khai & Sửa Lỗi Pha 2 (`waveshare_4b`)

Tài liệu tổng hợp toàn bộ nguyên nhân gốc (root cause), cách khắc phục và bài học kỹ thuật cho **Waveshare ESP32-S3-Touch-LCD-4B** (ESP-IDF 5.4, FreeRTOS, LVGL, ESP-SR, Xiaozhi WSS) trong đợt triển khai Pha 2.

> [!important] Bất biến bảo mật đã xác minh
> - `waveshare_4b/main/xiaozhi/` giữ nguyên chế độ **chỉ đọc / bấm chuông** (`SECURITY_HITS=0`, 0 tham chiếu tới `relay_controller`, `lab_door`, mở cửa/GPIO relay).

---

## 1. Luồng Xử Lý Sau Khi Sửa Lỗi

```mermaid
flowchart TD
    WW["Wake Word / Chạm màn hình"] --> PR["Bật Pre-roll 4s (PSRAM) + Nổ chuông"]
    PR --> CHK{"WS đang ấm & handle != nullptr?"}
    CHK -- "Có (4 ms)" --> LIS["Gửi listen: start -> Stream Opus"]
    CHK -- "Chưa" --> WSS["Mở WSS Core 0 (TLS Session Ticket, HT20)"]
    WSS --> HELLO["Gửi hello -> Nhận hello ACK"]
    HELLO --> DRAIN["Xả Pre-roll có giãn nhịp (15 ms/khung)"]
    DRAIN --> LIS
    LIS --> VAD{"Local VADNet1 (edge + level check)"}
    VAD -- "Im lặng ~1.4s (992ms + 450ms)" --> STOP["Gửi listen: stop -> Thinking -> TTS"]
    VAD -- "Không nói quá 5s" --> WARM["Về Idle (giữ WS ấm 75s)"]
    STOP --> FU["Follow-up 8s (VAD tự mở lượt mới)"]
    FU -- "Hết 8s" --> WARM
    WARM -- "Hết 75s" --> CLOSE["close_audio_channel() -> destroy() -> reset cờ"]
```

---

## 2. Năm Lỗi Gốc Đã Gặp & Cách Phòng Tránh

> [!danger]+ 1. Race condition giữa `esp_websocket_client_destroy()` và `WEBSOCKET_EVENT_CONNECTED` (Treo `preroll=1`)
> - **Biểu hiện trên log:** `Audio channel closed` → 1 ms sau báo `Failed to send hello message (sent=-1, ws_connected=1)` → các lần gọi `"Hi ESP"` tiếp theo chỉ hiện `Pre-roll buffering started` mà không mở lại WSS.
> - **Nguyên nhân gốc:** `close_audio_channel()` đặt `ws_connected = false` và `g_ctx.ws = nullptr` **trước** khi gọi `esp_websocket_client_destroy(old_ws)`. Trong ~1 s chờ task WS dừng, task cũ kịp hoàn tất bắt tay và bắn `WEBSOCKET_EVENT_CONNECTED`, bật ngược `ws_connected = true` trên một handle đã bị hủy.
> - **Cách khắc phục ([xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc)):**
>   1. Reset lại toàn bộ cờ (`ws_connecting`, `ws_connected`, `hello_acked`, `mic_streaming`) **sau** khi `esp_websocket_client_destroy(old_ws)` trả về.
>   2. Bỏ qua `WEBSOCKET_EVENT_CONNECTED` và `BIT_SEND_HELLO` nếu `g_ctx.ws == nullptr`.
>   3. Trong `start_listening_turn()`, luôn kiểm tra thêm `g_ctx.ws == nullptr` để mở lại WSS khi handle đã đóng.
> - **Bài học:** Với mọi client đa luồng có callback bất đồng bộ, chỉ xóa/chốt cờ trạng thái sau khi task con đã dừng hẳn, và luôn xác thực con trỏ handle bên trong callback.

> [!warning]+ 2. Pre-roll bị xóa nhầm hoặc làm nghẽn TCP/TLS khi xả khung
> - **Nguyên nhân gốc:**
>   - `open_audio_channel()` gọi `close_audio_channel(false)` ngay đầu hàm, vô tình xóa `pre_roll_active` và flush `tx_ring` vừa thu được lúc nổ chuông.
>   - `tx_ring_pop_frame()` cắt tồn đọng ở ngưỡng `TX_MAX_BACKLOG_FRAMES = 3` (180 ms) nên vứt sạch 4 s Pre-roll ngay khung đầu tiên.
>   - Xả 4 s Pre-roll không giãn nhịp (`0 ms`/khung) làm dồn 60+ bản ghi TLS vào bộ đệm TCP cùng lúc.
> - **Cách khắc phục ([xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc)):**
>   - Mở rộng `TX_PCM_RING_SAMPLES = 65536` (~4 s PSRAM).
>   - Chỉ đóng handle cũ trong `open_audio_channel()` nếu `g_ctx.ws != nullptr` và giữ nguyên trạng thái `pre_roll_active`.
>   - Thêm cờ `pre_roll_draining` (tạm bỏ ngưỡng drop backlog, giãn nhịp `15 ms/khung`, giới hạn tối đa `70` khung để không chặn Local VAD).
> - **Bài học:** Tách bạch 2 chế độ **burst drain** (xả bộ đệm đầu phiên) và **steady-state** (bỏ khung trễ theo thời gian thực).

> [!warning]+ 3. Local VAD không tự cắt câu & thời gian chờ suy nghĩ quá lâu
> - **Nguyên nhân gốc:**
>   - `on_afe_vad_change(bool)` ([wake_word_engine.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/wake_word_engine.cc)) là **edge-triggered**. Nếu trạng thái đã là `SILENCE` trước khi vào `Listening`, callback không bắn lại → bộ đếm im lặng không chạy.
>   - Model `vadnet1_medium` đã có sẵn `min noise = 992 ms` nội bộ trước khi báo `SILENCE`. Cộng thêm `1200 ms` ở tầng app thành `~2.2 s` im lặng thừa trước khi gửi `listen: stop`.
>   - Tiếng gọi Wake Word (`"Hi ESP"`) làm `vad_speaking = true` ngay lúc mở lượt nghe; nếu gán ngay `heard_speech_in_turn = vad_speaking` sẽ nhận nhầm tiếng Wake Word là câu hỏi.
> - **Cách khắc phục ([xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc)):**
>   - Kết hợp edge callback + kiểm tra mức (level check) mỗi `100 ms` trong `xiaozhi_worker_task`.
>   - Lọc `600 ms` đầu sau khi bắt đầu nghe trước khi chốt `heard_speech_in_turn = true`.
>   - Giảm `LOCAL_VAD_SILENCE_STOP_MS` từ `1200 ms` → `450 ms` (tổng im lặng thực tế `~1.4 s`).
>   - Tự hủy sau `5000 ms` nếu không có tiếng nói, giữ WS ấm `75 s`.
> - **Bài học:** Luôn đọc thông số `min speech` / `min noise` của model VAD khi cộng timeout và kết hợp kiểm tra mức định kỳ để tránh hụt cạnh (missed edge).

> [!warning]+ 4. Rớt WebSocket giữa câu nói (`Error transport_poll_write`, `returned 0`)
> - **Nguyên nhân gốc:** `esp_websocket_client` coi `poll_write` trả `0` (hết timeout, `errno=0`) là lỗi nghiêm trọng và gọi ngay `abort_connection()`. Timeout `send_bin = 1200 ms` quá ngắn đối với Wi-Fi 2.4 GHz (`rssi ≈ -68..-70 dBm`) đi qua Cloudflare; đồng thời tác vụ `nuc_sync` polling HTTPS mỗi `4 s` chạy TLS song song với WSS.
> - **Cách khắc phục:**
>   - [xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc): Đặt `send_bin` timeout `5000 ms` (kèm log `Opus TX slow >= 250 ms`), `WS_CONNECT_TIMEOUT_MS = 20000 ms`, `network_timeout_ms = 18000 ms`, gửi `abort` khi gọi Wake Word chồng lúc đang `Listening`.
>   - [nuc_hub_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/lab_door/nuc_hub_client.cc): Giãn `SYNC_INTERVAL_MS` từ `4000` → `8000 ms` và tạm dừng `nuc_sync` khi `xiaozhi_is_session_busy()` (giữ nguyên `nuc_cmd` mở cửa).
>   - [wifi_dual_manager.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/net_portal/wifi_dual_manager.cc): Ép `WIFI_BW_HT20` và `esp_wifi_set_max_tx_power(80)` (20 dBm) cho STA.
>   - [sdkconfig.defaults](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/sdkconfig.defaults) & [sdkconfig.waveshare-4b](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/sdkconfig.waveshare-4b): Bật `CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS=y`.
> - **Bài học:** Với WSS qua Internet trên ESP32, tách khóa TX (`CONFIG_ESP_WS_CLIENT_SEPARATE_TX_LOCK=y`), để timeout `send_bin` ≥ `4–5 s`, tránh chồng chéo 2 phiên TLS nặng cùng lúc.

> [!tip]+ 5. Loa rè do chồng gain & Màn hình giật do ưu tiên task LVGL
> - **Nguyên nhân gốc:**
>   - **Loa rè:** `es8311` trong `esp_codec_dev` tự động cộng bù `hw_gain` (`+3.6 dB` với PA 5 V / DAC 3.3 V). Đặt đường cong DAC `+15 dB` cộng thêm soft-boost `1.6x` (`+4.1 dB`, cắt cứng) tạo tổng gain `+22.7 dB` → quá tải mạch công suất PA.
>   - **Màn hình giật:** `app_lvgl` chạy `30 ms` ở priority `3` ngang hàng với `afe_sr` và `xz_opus_tx` trên Core 1, bị chen ngang và lệch nhịp với animation `50 ms`.
> - **Cách khắc phục:**
>   - [box_audio_codec.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/boards/waveshare_4b/box_audio_codec.cc): Hạ đường cong ES8311 xuống `1%..100%` → `-45..+6 dB` (`80% = +2 dB`, `100% = +6 dB`); đổi soft-boost TTS sang `1.2x` kèm **soft-limiter** nén mềm trên ngưỡng `24000` (giữ nguyên âm lượng chime).
>   - [application.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/application.cc): Giảm `LVGL_LOOP_PERIOD_MS` từ `30` → `16 ms` và nâng priority `app_lvgl` từ `3` → `4` trên Core 1 (dưới `audio_out=6` và `afe_feed=5`).
> - **Bài học:** Luôn cộng đủ toàn chuỗi khuếch đại (DAC + `hw_gain` + software gain) và dùng nén mềm thay vì hard clamp; trên ESP32-S3 phân tầng priority rõ cho Audio > AFE Feed > UI > SR/TX.

---

## 3. Lưu Ý Cấu Hình Vận Hành
- **Độ nhạy Wake Word (`/admin`):** Tránh đặt `100%` (`thr = 0.40`) vì dễ kích nhầm `"Hi ESP"` theo tiếng phòng; mức khuyến nghị **55–65%** (`thr ≈ 0.58`).
- **Lệnh nạp & theo dõi log nhanh (`COM25`):**
  ```powershell
  & "$env:USERPROFILE\.platformio\penv\Scripts\pio.exe" run -t upload --upload-port COM25; if ($LASTEXITCODE -eq 0) { & "$env:USERPROFILE\.platformio\penv\Scripts\pio.exe" device monitor -p COM25 -b 115200 }
  ```
