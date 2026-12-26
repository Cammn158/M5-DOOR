# Kế Hoạch Tối Ưu Toàn Diện AI Voice Pipeline (`waveshare_4b`)

Tài liệu thiết kế chi tiết khắc phục triệt để **4 vấn đề cốt lõi** trên **Waveshare ESP32-S3-Touch-LCD-4B** (ESP-IDF 5.4, FreeRTOS, LVGL, ESP-SR, Xiaozhi WSS):
1. Kết nối server vẫn chậm (`11–13 s` lượt đầu) và chưa ổn định trên mạng Wi-Fi 2.4 GHz có rớt gói.
2. Đang nói (màu xanh lá `Listening`) bị rớt về màu vàng (`Connecting`) hoặc nhảy sớm sang `Thinking` (Suy nghĩ).
3. Nhận biết chính xác **khi nào người dùng nói xong** (Smart End-of-Speech / Endpointing).
4. Nhận biết **đúng giọng người ra lệnh trong môi trường đông người** (Dual-Mic Beamforming + Near-Field Anchor + Server Speaker Verification).

> [!important] Trạng thái hiện tại đã xác minh từ log thực tế & mã nguồn
> - **RAM nội bộ đã thông suốt:** `free_int ≈ 110–113 KB`, `largest_int = 31.7 KB` (không còn là nút thắt).
> - **Lỗi rớt WS giữa câu (`transport_poll_write` / `PING lock`) đã giảm về 0** sau khi hạ TX power xuống `15 dBm` và tắt `AMPDU_TX`, nhưng **4 lỗi kiến trúc & cấu hình** bên dưới vẫn đang làm trải nghiệm kém.
> - **Bất biến bảo mật giữ nguyên:** [waveshare_4b/main/xiaozhi/](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc) tuyệt đối không include header từ `main/lab_door/` hay GPIO relay; mọi thao tác cửa chỉ đi qua callback trong [xiaozhi_bridge.h](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/include/contracts/xiaozhi_bridge.h).

---

## 1. Kiến Trúc Mục Tiêu Sau Khi Tối Ưu

```mermaid
flowchart TD
    MIC["ES7210 TDM 4-ch: MIC1 + MIC2 + AEC Ref"] --> AFE["ESP-SR AFE: MMR + AEC + Dual-Mic SE/BSS + NSNet2"]
    AFE --> WN["WakeNet9: Phat hien Hi ESP + Luu wake_rms_ref"]
    AFE --> VAD["VADNet1 (VAD_MODE_3, min_noise=700ms)"]
    WN --> WARM{"WSS da Pre-warm san?"}
    WARM -- "Co (< 20 ms)" --> LIS["Listening (Xanh la) - Gui mode=manual"]
    WARM -- "Chua (Fallback)" --> CONN["Connecting (Vang) + Pre-roll PSRAM + Khoa nuc_sync"]
    CONN --> LIS
    LIS --> GATE["Near-Field SNR Gate + Adaptive Hangover Endpoint"]
    GATE -- "Dang noi / nghi lay hoi" --> LIS
    GATE -- "Im lang du nguong dong" --> STOP["Gui listen: stop -> Thinking -> Server ASR"]
    STOP --> SPK["Tang Server (Tuy chon): Speaker Embedding vs Wake Voiceprint"]
    SPK --> TTS["TTS Reply (Xanh la) -> Follow-up co loc on phong"]
```

---

## 2. Trụ Cột 1 — Tối Ưu Kết Nối Server (Đưa Thời Gian Chờ Từ `13 s` Xuống `< 50 ms`)

### 2.1. Ba nguyên nhân gốc còn sót lại (đã chứng minh từ serial log)

> [!danger]+ 1. SoftAP vẫn bật song song ở `HT40-` chồng kênh STA (`mode=3`)
> - Log boot cho thấy: `STA RF state: mode=3 ap_mode=0 ch=5 rssi=-59 tx_pwr=15.00dBm` và `ap:<5,2>, sta:<5,0>`.
> - Dù [door_config.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/lab_door/door_config.cc#L130) đặt mặc định `ap_mode = 2` (`OfflineFallback`), NVS trên board vẫn đang lưu `ap_mode = 0` (`Always`). Radio 2.4 GHz phải vừa phát beacon SoftAP 40 MHz mỗi `102.4 ms`, vừa truyền STA 20 MHz, làm tăng jitter và rớt gói.

> [!danger]+ 2. `nuc_sync` đụng độ TLS trực tiếp ngay lúc Wake Word
> - Trong log thực tế: `NUC Hub connected` tại `t = 27,036 ms`. Với `SYNC_INTERVAL_MS = 8,000 ms` trong [nuc_hub_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/lab_door/nuc_hub_client.cc#L48), chu kỳ HTTPS sync kế tiếp chạy đúng ở **`t = 35,036 ms`**.
> - Wake Word xảy ra ở **`t = 35,525 ms`** (chỉ sau `489 ms`). Khi [xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc) gọi `nuc_hub_release_sync_socket()` → `s_sync_http.invalidate(40)`, mutex `s_sync_http.mtx` đang bị `esp_http_client_perform()` giữ chặt (`timeout 6000 ms` × 2 lần retry = tối đa `12 s`!), nên lệnh giải phóng bị trượt hoàn toàn và 2 phiên TLS tranh chấp CPU0 + Wi-Fi TX cùng lúc.

> [!warning]+ 3. Kiến trúc On-Demand bắt người dùng gánh trọn Cold-Start TLS trên mạng có packet loss
> - Đo trực tiếp từ PC tới `wss://xiaozhi.blong.id.vn/xiaozhi/v1/` (TLS 1.2): Lần 1 = `426 ms`, Lần 2 = `1,948 ms` (mất gói TCP SYN), Lần 3 = `1,974 ms` (mất gói TLS).
> - Khi mở mới hoàn toàn lúc gọi `"Hi ESP"`, ESP32 phải trả giá `11–13 s` (`ws_tls = 11.1 s`, `hello = 1.96 s`). Ngược lại, ở lượt Follow-up khi WS đã ấm (`t = 69568`, `t = 79120`), thời gian mở nghe chỉ tốn **`4–5 ms`**.

### 2.2. Giải pháp chi tiết

> [!tip]+ P1.1 — Ép Radio Wi-Fi sạch & tắt tranh chấp SoftAP ([wifi_dual_manager.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/net_portal/wifi_dual_manager.cc))
> - Đổi `ap_mode` trong `/admin` (hoặc thêm nút/tự chuẩn hóa) sang **`2` (`OfflineFallback`)** để khi STA có IP thì tắt hẳn SoftAP (`mode = 1`).
> - Khi bắt buộc chạy `APSTA` (`ap_mode = 0`), ép băng thông SoftAP về `WIFI_BW_HT20` (`esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20)`) để chấm dứt xung đột `ap:<5,2>` (40 MHz) vs `sta:<5,0>` (20 MHz).
> - Thêm bộ đếm log `tx_err` / `sta_rssi` và thử nghiệm mức `STA_MAX_TX_POWER_QDBM` ở `60` (`15 dBm`) vs `68` (`17 dBm`) sau khi tắt SoftAP.

> [!tip]+ P1.2 — Khóa cứng `nuc_sync` không bao giờ tranh TLS với Xiaozhi ([nuc_hub_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/lab_door/nuc_hub_client.cc))
> - Giãn `SYNC_INTERVAL_MS` từ `8,000 ms` → **`20,000 ms`** (các lệnh mở/khóa cửa vẫn chạy trên `nuc_cmd` riêng, độ trễ 30–80 ms không đổi).
> - Trong `perform_hub_http()` (khi `pool == s_sync_http`):
>   - Kiểm tra `xiaozhi_is_session_busy()` **trước cả lần retry thứ 2** → nếu AI vừa thức dậy trong lúc lần 1 lỗi, **hủy ngay retry** thay vì khóa thêm 6 giây!
>   - Hạ `HTTPS_MIN_TIMEOUT_MS` cho riêng tác vụ nền `nuc_sync` xuống **`3,500 ms`** (giữ `6,000 ms` cho `nuc_cmd`).

> [!tip]+ P1.3 — Cơ chế **Smart Pre-Warm WebSocket** (Loại bỏ màn hình vàng `11–13 s` ở lượt đầu) ([xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc))
> - Thay vì đợi gọi `"Hi ESP"` mới bắt đầu DNS → TCP → TLS → WS → `hello`, thêm chế độ **Pre-Warm có kiểm soát** (bật/tắt được qua cấu hình):
>   1. Sau khi STA có IP + OTA thành công (hoặc sau khi `nuc_sync` lượt đầu xong), `xiaozhi_worker_task` chủ động mở sẵn 1 kết nối WSS nền ở trạng thái `Idle` (không phát chime, không bật mic, không đổi UI sang vàng).
>   2. Kéo dài `WS_WARM_IDLE_MS` từ `90 s` → **`300 s` (5 phút)** (hoặc giữ ấm liên tục với `ping_interval_sec = 45`).
>   3. **Chống lặp vô hạn khi server tự ngắt idle** (bài học từ `XIAOZHI_WS_PLAN.md`):
>      - Nếu server đóng kết nối lúc đang `Idle` (`close_code = 1000/1001` hoặc timeout), **KHÔNG reconnect ngay trong vòng lặp**.
>      - Chỉ pre-warm lại theo backoff dài (`60 s → 180 s → tắt pre-warm cho đến lượt tương tác kế tiếp`), và chỉ pre-warm khi `free_int >= 75 KB` + `is_sta_online()`.
>   4. **Khi người dùng gọi `"Hi ESP"`:** WS + `hello` đã sẵn sàng → gửi ngay `listen: start` → vào xanh lá trong **`< 20 ms`**!
>   5. **Chẩn đoán sâu nếu vẫn phải cold-start:** Thêm mốc thời gian tách biệt `tcp_tls_ms` và `ws_upgrade_ms` (hoặc đo `WS_CONNECT_SUBSTAGE`) để biết chính xác độ trễ nằm ở TLS hay HTTP 101 của server.

---

## 3. Trụ Cột 2 — Chống Rớt Màu Xanh Lá (`Listening`) Xuống Vàng (`Connecting`) Hoặc Nhảy Sớm Sang Suy Nghĩ (`Thinking`)

### 3.1. Giải mã chính xác hiện tượng màu sắc trên UI ([screen_eyes.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/screen_eyes.cc#L430-L438))

> [!info]+ Bản đồ màu & nguyên nhân chuyển trạng thái bất thường
> - **Xanh lá (`0x22C55E` / `0x34D399`) = `Listening`:** Mic đang mở và gửi giọng nói.
> - **Rớt xuống Vàng cam (`0xF59E0B`) = `Connecting`:** Xảy ra khi đang gửi Opus thì `esp_websocket_client_send_bin()` bị timeout (`4500 ms`) hoặc WS rớt → `BIT_WS_RECOVER_TURN` ép UI chuyển ngược từ xanh lá về vàng để nối lại.
> - **Nhảy sớm sang Suy nghĩ (`0xA3E635` / "Đang suy nghĩ") = `Thinking`:** Xảy ra do **4 lỗi đồng thời** trong [xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc):
>   1. **Đánh nhau giữa Client Local VAD và Server Auto VAD:** Client gửi `listen: start` với `mode = "auto"`, nhưng Client cũng tự chạy Local VAD. Khi Server thấy khoảng ngừng ngắn trên luồng pre-roll, Server trả sớm gói `{"type":"stt", ...}` → hàm `handle_ws_text_message()` tại dòng 597 lập tức gọi `set_state_and_notify(XiaozhiState::Thinking)` **ngay giữa lúc Client vẫn đang `Listening`** (mà không dừng mic chuẩn chỉnh!).
>   2. **Cắt câu quá gắt (`LOCAL_VAD_SILENCE_STOP_MS = 350 ms`):** Tổng im lặng chỉ `992 + 350 = 1.34 s` → người dùng ngừng lấy hơi giữa câu bị cắt ngay sang `Thinking` (log thực tế: cắt ở `t = 60622`, nhưng `t = 62400` người dùng vẫn đang nói!).
>   3. **Rò rỉ trạng thái VAD từ giai đoạn `Connecting` (`preroll=1`) sang `Listening`:** Trong lúc còn màu vàng, `on_afe_vad_change()` đã set sẵn `heard_speech_in_turn = true` và `silence_since_ms = t`. Khi vừa chuyển xanh lá và xả xong pre-roll, bộ đếm im lặng đã vượt quá `350 ms` nên nhảy thẳng sang `Thinking` chỉ sau tích tắc.
>   4. **Không có thời gian bảo vệ đầu lượt nghe (Minimum Turn Hold) & `TTS_GUARD_MS = 180 ms` quá ngắn:** Tiếng dội phòng ngay sau `TTS stop` tự kích `FollowUp` sang xanh lá rồi lại rớt sang `Thinking`.

### 3.2. Cách sửa dứt điểm máy trạng thái ([xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc))

> [!tip]+ P2.1 — Quy về 1 chủ quyền điều khiển lượt nghe (Chống đánh nhau Client vs Server)
> - Dùng **`mode = "manual"`** cho `listen: start` (giống luồng PTT đã chạy ổn định trên `xiaozhi.blong.id.vn`) để **ESP32 làm chủ hoàn toàn thời điểm kết thúc câu nói** bằng Smart Endpointing (Trụ cột 3), chỉ chốt câu khi Client gửi `listen: stop`.
> - Trong `handle_ws_text_message()` khi nhận `type == "stt"`:
>   - Nếu `g_ctx.state.load() == XiaozhiState::Listening` và vẫn đang `mic_streaming`: **chỉ cập nhật text phụ đề (live transcript)**, **TUYỆT ĐỐI không ép chuyển state sang `Thinking`** cho tới khi Client gửi `listen: stop` hoặc nhận `tts: start`!
> - Khi nhận `type == "tts"` (`state == "start"`): chỉ khi đó mới tắt `mic_streaming` và chuyển sang `Speaking`.

> [!tip]+ P2.2 — Khóa sạch trạng thái VAD khi chuyển `Connecting → Listening`
> - Ngay thời điểm `start_listening_turn()` chuyển vào `Listening`:
>   - Reset `silence_since_ms = 0` và đặt **`min_listen_hold_until_ms = now_ms() + 1200`** (nếu có xả pre-roll thì tính từ lúc **xả xong pre-roll**, không tính lúc đang nối mạng!).
>   - Không bao giờ cho phép `Local VAD end-of-speech` kích hoạt trước khi `pre_roll_draining == false` VÀ đã qua `min_listen_hold_until_ms`.

> [!tip]+ P2.3 — Hấp thụ nghẽn mạng ngắn mà không đá UI về màu vàng
> - Với lỗi `Opus TX` chậm 1 khung (`dt >= 250 ms`), chỉ **bỏ qua (drop) tối đa 2 khung cũ quá hạn** thay vì lập tức kích `BIT_WS_RECOVER_TURN` phá bỏ kết nối đang sống!
> - Chỉ kích reconnect (màu vàng) khi socket thực sự đóng (`WEBSOCKET_EVENT_DISCONNECTED`/`ERROR`) hoặc lỗi gửi liên tiếp **2 khung** (`consecutive_tx_fails >= 2`).
> - Tăng `TTS_GUARD_MS` từ `180 ms` → **`450 ms`** để tiếng vang loa / relay không kích nhầm lượt Follow-up.

---

## 4. Trụ Cột 3 — Nhận Biết Chính Xác Khi Nào Nói Xong (Smart End-of-Speech / Endpointing)

### 4.1. Tại sao bộ VAD hiện tại nhận biết sai thời điểm nói xong?
1. **`MIC_ENERGY_SPEECH_PEAK = 650` là ngưỡng tĩnh:** Khi phòng đông người ồn (`noise_floor = 700–1200`), `recent_energy` luôn `true` → máy không bao giờ chốt câu (treo xanh lá mãi). Ngược lại khi nói nhỏ, máy cắt ngang giữa câu.
2. **Hangover cố định `350 ms`:** Quá ngắn cho câu hỏi dài có dấu phẩy/ngắt nghỉ tự nhiên, nhưng nếu tăng cứng lên `2000 ms` thì câu ngắn (*"Mở cửa"*) lại phản hồi chậm.
3. **1 tiếng động đơn lẻ (gõ bàn, tiếng ho, kéo ghế) reset sạch `silence_since_ms`:** Làm bộ đếm im lặng quay về 0 liên tục.

### 4.2. Thiết kế thuật toán Smart Endpointing 2 tầng

> [!abstract]+ Tầng 1: Tinh chỉnh `vadnet1_medium` trong [wake_word_engine.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/wake_word_engine.cc)
> - Đổi `cfg->vad_mode` từ `VAD_MODE_2` → **`VAD_MODE_3`** (tăng khả năng phân biệt giọng nói thật với tạp âm phòng đông người; vẫn giữ `VAD_MODE_2` nếu người dùng chọn độ nhạy cao).
> - Đặt rõ trong `afe_config_t` (đã xác minh tồn tại trong `esp_afe_config.h:111-114`):
>   - `cfg->vad_min_speech_ms = 160` (lọc các tiếng lách tách `< 160 ms`).
>   - `cfg->vad_min_noise_ms = 650` (thay vì mặc định `992 ms`, giúp tín hiệu `SILENCE` bám sát thời điểm dứt tiếng hơn để tầng App tính hangover linh hoạt).
>   - `cfg->vad_delay_ms = 160` (giữ trọn âm đầu từ không bị cắt).

> [!abstract]+ Tầng 2: Adaptive Hangover + Dynamic SNR Gate trong [xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc)
> 1. **Ngưỡng năng lượng động lấy từ [ambient_audio_observer.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/ambient_audio_observer.cc):**
>    - Lấy `noise_floor` nền thực tế (đã được cập nhật liên tục ở chế độ Idle).
>    - Tính ngưỡng giọng nói động:
>      $$E_{\text{speech}} = \max\!\left(750,\; 2.6 \times \text{noise\_floor}\right)$$
>    - Khi đang trong lượt nói, **đóng băng (freeze)** cập nhật `noise_floor` để chính giọng người nói không làm tăng nền ồn giả.
> 2. **Điều kiện duy trì trạng thái đang nói (Anti-Spike Debounce):**
>    - Chỉ reset `silence_since_ms = 0` khi **một trong hai điều kiện sau đúng**:
>      - `vadnet1` đang báo `SPEECH` **VÀ** năng lượng khung $\ge 0.8 \times E_{\text{speech}}$, **HOẶC**
>      - Năng lượng vượt $E_{\text{speech}}$ **liên tiếp tối thiểu `120 ms` (4 khung 32 ms)** — loại bỏ hoàn toàn tiếng gõ bàn/đóng cửa.
> 3. **Hangover động theo thời lượng câu nói (`speech_active_ms`):**
>    - Nếu tổng thời lượng đã nói `< 1,500 ms` (lệnh ngắn: *"Mở cửa"*, *"Bật nhạc"*):
>      - `hangover_ms = 550 ms` → tổng thời gian im lặng thực tế `650 + 550 = 1.20 s` → phản hồi nhanh.
>    - Nếu tổng thời lượng đã nói từ `1,500 ms` đến `5,000 ms` (câu hỏi bình thường):
>      - `hangover_ms = 900 ms` → tổng `1.55 s` → không cắt ngang khi nghỉ lấy hơi.
>    - Nếu tổng thời lượng đã nói `> 5,000 ms` (câu phức tạp / đọc dài):
>      - `hangover_ms = 1,150 ms` → tổng `1.80 s`, kèm giới hạn an toàn tối đa `20 s`/lượt.
> 4. **Phản hồi UI "Đang chốt câu" ([screen_eyes.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/screen_eyes.cc)):**
>    - Khi `silence_since_ms > 0` và đã im lặng qua 40% thời gian hangover, thanh EQ hạ thấp và pill đổi nhẹ sang *"Đang chốt câu..."* (vẫn giữ màu xanh ngọc, chưa nhảy sang Thinking). Người dùng nhìn thấy ngay AI biết mình sắp nói xong — nếu muốn nói thêm, cứ nói tiếp sẽ lập tức hủy đếm ngược!

---

## 5. Trụ Cột 4 — Nhận Biết Đúng Giọng Người Ra Lệnh Khi Đông Người

### 5.1. Đánh giá trung thực khả năng phần cứng Waveshare 4B (Zero Hallucination)

> [!warning]+ Giới hạn kỹ thuật bắt buộc phải biết rõ
> - **ESP32-S3 (240 MHz, không NPU, đang gánh ST7701 RGB LCD + WakeNet9 + VADNet1 + AEC + Opus) KHÔNG thể chạy model Voiceprint/Speaker Embedding cỡ lớn** (ECAPA-TDNN / CAM++ / WeSpeaker) ở thời gian thực trên chip. Các thuật toán nhẹ kiểu MFCC/pitch thuần trên MCU có tỷ lệ nhận nhầm rất cao (> 30–40%) trong phòng đông người.
> - **Nhưng phần cứng Waveshare ESP32-S3-Touch-LCD-4B CÓ LỢI THẾ LỚN ĐANG BỊ BỎ PHÍ:**
>   - IC ADC **ES7210** trên board Waveshare 4B có **2 micro MEMS vật lý (Dual-Mic Array)** + kênh AEC loopback từ ES8311.
>   - Hiện tại [box_audio_codec.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/boards/waveshare_4b/box_audio_codec.cc#L453-L512) chỉ đặt gain cho `MIC1` (ch 0) và `MIC3` (ch 2), **vứt bỏ hoàn toàn `MIC2` (ch 1)**; và [wake_word_engine.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/wake_word_engine.cc#L156-L162) đang khởi tạo `"MR"` (1 mic) với **`cfg->se_init = false`** và **chưa bật `ns_init` (`nsnet2`)** dù model `nsnet2` đã nằm sẵn trong phân vùng `model` Flash!

### 5.2. Kiến trúc 3 tầng: Lọc hướng & khoảng cách trên ESP32-S3 + Khóa giọng nói (Voiceprint) trên Server/NUC

> [!tip]+ Tầng 1 (Trên ESP32-S3 — làm được ngay): Kích hoạt Dual-Mic Beamforming (`MMR`) + `SE` + `NSNet2`
> 1. **Bước xác minh phần cứng bắt buộc (trước khi bật `MMR`):**
>    - Thêm 1 hàm log khởi động ngắn (chỉ chạy 1 giây lúc boot) in RMS của cả 4 slot TDM `[ch0, ch1, ch2, ch3]` khi nói trước panel và khi phát chime loa → **xác nhận 100% đúng chỉ số kênh của MIC1, MIC2 vật lý và AEC Ref** trên đúng bản PCB bạn đang cầm.
> 2. **Nâng cấp [box_audio_codec.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/boards/waveshare_4b/box_audio_codec.cc) & [wake_word_engine.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/wake_word_engine.cc):**
>    - Bật gain cân bằng cho cả **MIC1 & MIC2** (`30 dB` mỗi kênh), xuất 3 kênh `[MIC1, MIC2, REF]` vào `ws4b_audio_read_ref_pcm()` (đổi format AFE từ `"MR"` → **`"MMR"`**).
>    - Bật **`cfg->se_init = true`** (ESP-SR 2-Mic Speech Enhancement / BSS / Beamforming — khuếch đại giọng phía trước panel, nén tiếng nói chuyện từ hướng khác và phòng đông).
>    - Bật **`cfg->ns_init = true`**, `cfg->afe_ns_mode = AFE_NS_MODE_NET` (dùng sẵn `nsnet2` đã có trong Flash để triệt ồn nền phi tuyến — cần đo CPU Core 1 thực tế sau khi bật; nếu `nsnet2` + `se_init` + `AEC` làm tải Core 1 > 85%, chuyển `afe_ns_mode = AFE_NS_MODE_WEBRTC` để nhẹ CPU mà vẫn giữ Dual-Mic Beamforming).

> [!tip]+ Tầng 2 (Trên ESP32-S3 — làm được ngay): Wake-Word Anchor Energy Lock & Crowd Mode
> 1. **Khóa khoảng cách theo giọng gọi Wake Word (`wake_rms_ref`):**
>    - Ngay khi WakeNet9 bắt được `"Hi ESP"`, lấy giá trị RMS đỉnh của đoạn `400 ms` chứa từ khóa làm mốc chuẩn `wake_rms_ref` (người đứng gần nói trực tiếp vào thiết bị có cường độ âm lớn hơn hẳn người đang trò chuyện cách 2–3 m).
>    - Trong lượt nghe hiện tại, thiết lập ngưỡng giữ lượt:
>      $$E_{\text{target}} = \max\!\left(E_{\text{speech}},\; 0.35 \times \text{wake\_rms\_ref}\right)$$
>    - Tiếng nói chuyện xa ở nền có năng lượng thấp hơn $E_{\text{target}}$ sẽ **không reset bộ đếm im lặng** và **không làm máy hiểu nhầm là người ra lệnh vẫn đang nói**.
> 2. **Tự động khóa Follow-up khi phòng đông/ồn (`Crowd Guard`):**
>    - Khi `ambient_audio_observer` đo thấy `noise_floor` cao liên tục (phòng đông người nói chuyện), tự động rút ngắn hoặc tạm tắt chế độ tự mở mic Follow-up 8 giây (người dùng gọi lại `"Hi ESP"` hoặc chạm/giữ PTT để nói tiếp), tránh 100% cảnh người xung quanh nói chuyện bị AI tự thu vào và trả lời lạc đề.

> [!abstract]+ Tầng 3 (Trên Xiaozhi Server / NUC Hub — nhận diện ĐÍCH DANH giọng nói khi nhiều người nói gần nhau)
> Khi nhiều người đứng **cùng khoảng cách** quanh thiết bị, chỉ có **Speaker Verification (Voiceprint)** trên Server/NUC mới tách được chính xác ai là người ra lệnh:
> - **Cơ chế A — Anchor-on-Wake (Khóa vào giọng người vừa gọi `"Hi ESP"`, không cần đăng ký trước):**
>   1. ESP32 gửi kèm đoạn `~1.0 s` chứa chính từ khóa `"Hi ESP"` ở đầu luồng (hoặc gắn metadata `wake_anchor_ms` trong gói `listen: start`).
>   2. Xiaozhi Server (hoặc microservice phụ trên NUC dùng `sherpa-onnx` + model nhẹ **3D-Speaker CAM++ / WeSpeaker ECAPA-TDNN**, chạy CPU mất `< 40 ms`!) trích xuất vector giọng nói $e_{\text{wake}}$ từ đoạn `"Hi ESP"`.
>   3. Khi chia đoạn câu lệnh bằng Silero-VAD trên server, mỗi đoạn nói được trích vector $e_i$ và so độ tương đồng Cosine:
>      $$\text{sim}_i = \frac{e_i \cdot e_{\text{wake}}}{\|e_i\|\,\|e_{\text{wake}}\|}$$
>   4. **Chỉ giữ lại các đoạn có $\text{sim}_i \ge 0.55$** đưa sang ASR/LLM; các đoạn do người khác nói chen vào bị loại bỏ trước khi AI hiểu lệnh.
> - **Cơ chế B — Enrolled Voiceprint (Phân quyền theo giọng cho lệnh nhạy cảm như Mở Cửa):**
>   - Đăng ký sẵn 3 mẫu giọng (3 s/mẫu) cho từng thành viên trên NUC Hub (kết hợp nhận diện khuôn mặt đã có trên NUC!).
>   - Trước khi cho phép AI thực thi MCP tool `unlock_door`, kiểm tra `speaker_id` khớp danh sách được cấp quyền.

---

## 6. Lộ Trình Triển Khai Đề Xuất (Từng Bước Có Kiểm Chứng Đo Đạc)

> [!info]+ Pha A — Sửa ngay trên Firmware ESP32-S3 (Tác động lớn nhất, rủi ro thấp)
> 1. **Wi-Fi & NUC Sync:** Ép `WIFI_BW_HT20` cho SoftAP, đổi `ap_mode = 2` (`OfflineFallback`), giãn `nuc_sync` lên `20 s` và hủy retry ngay khi `xiaozhi_is_session_busy()`.
> 2. **Smart Pre-Warm WS:** Tự mở ấm 1 phiên WS nền sau OTA (giữ ấm `300 s`, backoff an toàn khi server đóng idle) → kéo thời gian phản hồi lượt đầu từ `13 s` xuống **`< 50 ms`**.
> 3. **Fix máy trạng thái Xanh → Vàng / Suy nghĩ:** Chuyển `listen: start` sang `mode = "manual"`, cấm gói `stt` chen ngang ép state sang `Thinking` khi mic đang mở, bỏ đá về vàng khi mới trễ 1 khung Opus, tăng `TTS_GUARD_MS = 450 ms`.
> 4. **Smart Endpointing 2 tầng:** `VAD_MODE_3`, `vad_min_speech_ms = 160`, `vad_min_noise_ms = 650`, Adaptive Hangover (`550 / 900 / 1150 ms`) + ngưỡng động theo `noise_floor` + chống nhiễu spike `120 ms` + trạng thái UI *"Đang chốt câu..."*.
> 5. **Đo xác minh 4 kênh ES7210 TDM** (in RMS 4 kênh lúc boot) để chốt chính xác chân MIC1/MIC2/REF cho Pha B.

> [!info]+ Pha B — Kích hoạt Dual-Mic Array (`MMR`) & Crowd Isolation trên ESP32-S3
> 1. Sau khi log Pha A xác nhận đúng kênh MIC2 vật lý trên ES7210, nâng cấp `ws4b_audio_read_ref_pcm()` sang 3 kênh `[MIC1, MIC2, REF]`.
> 2. Chuyển AFE từ `"MR"` → **`"MMR"`**, bật `cfg->se_init = true` (2-Mic Beamforming/BSS) + thử `ns_init = true` (đo tải Core 1 và không để AFE underrun).
> 3. Thêm **Wake-Word Anchor Energy Lock** (`wake_rms_ref`) + **Crowd Guard** (tự khóa auto-follow-up khi phòng ồn).

> [!info]+ Pha C — Khóa Giọng Nói Đích Danh (Voiceprint / Speaker Verification) phía Server / NUC
> - Thực hiện sau khi Pha A + B chạy mượt trên board (cần xác nhận bạn có toàn quyền sửa code backend `xiaozhi.blong.id.vn` hay chạy dịch vụ phụ trên `aclab-1` NUC Hub).

---

## 7. Tiêu Chí Nghiệm Thu (Đo Trên Serial Log `COM25`)

> [!success]+ Các chỉ số mục tiêu sau Pha A + Pha B
> - **Độ trễ mở mic lượt đầu sau `"Hi ESP"`:** `< 50 ms` khi WS đã pre-warm (và `< 3 s` nếu buộc phải cold-start trên `mode=1 STA`).
> - **Tỷ lệ rớt từ Xanh lá → Vàng giữa câu:** `0%` trong điều kiện mạng bình thường.
> - **Tỷ lệ cắt ngang giữa câu khi nghỉ lấy hơi `0.8–1.0 s`:** `0%`.
> - **Thời gian chốt câu sau khi dứt lời:** `~1.2 s` (câu ngắn) và `~1.5–1.8 s` (câu dài), có hiển thị *"Đang chốt câu..."*.
> - **Môi trường đông người:** Giảm rõ rệt tiếng nói nền vào STT nhờ Dual-Mic `MMR` + `se_init` + `Wake Anchor Energy Lock`, không bị kích nhầm Follow-up.
> - **RAM nội bộ & ổn định:** Giữ `free_int >= 90 KB`, `0` panic cache, `0` AFE underrun, `SECURITY_HITS = 0`.
