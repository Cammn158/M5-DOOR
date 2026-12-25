# Kế Hoạch Nâng Cấp Trọn Bộ UI & UX — AC Lab Companion v2 (`waveshare_4b`)

Bản thiết kế trọn gói nâng cấp đồng thời **Giao diện (UI)** và **Trải nghiệm tương tác (UX)** cho **Waveshare ESP32-S3-Touch-LCD-4B** (480×480 IPS RGB, cảm ứng GT911, LVGL 8.4 trên Core 0, Audio/ESP-SR trên Core 1).

> [!important] Bất biến kỹ thuật bắt buộc giữ nguyên (Zero Regression)
> - **Tách cứng 2 Core:** Toàn bộ LVGL (`app_lvgl`, Prio 2) chạy trên **Core 0**; RGB LCD GDMA, `audio_out` (Prio 6), `afe_feed` (Prio 5), `afe_fetch` / AFE internal (Prio 4), `xz_opus_tx` (Prio 3) giữ nguyên trên **Core 1**.
> - **Chi phí vẽ O(1) — cấm blur CPU:** Tuyệt đối không dùng `lv_obj_set_style_shadow_width > 0` hay canvas toàn màn hình; chỉ dùng `outline`, `border`, `radius`, `bg_opa` và dirty-rect nhỏ.
> - **An toàn RGB LCD:** Giữ `# CONFIG_LCD_RGB_RESTART_IN_VSYNC is not set` (tránh lệch trái cố định) và tắt `CONFIG_LCD_RGB_ISR_IRAM_SAFE` / `CONFIG_GDMA_ISR_IRAM_SAFE` / `CONFIG_I2S_ISR_IRAM_SAFE` để GDMA bounce-buffer không đọc PSRAM khi tắt cache ghi Flash/NVS (`esp_lcd_panel_rgb.c:820`).
> - **Tách biệt bảo mật AI & Cửa:** `main/xiaozhi/` tuyệt đối không include header điều khiển relay/mở cửa trong `main/lab_door/`.
> - **Ngân sách RAM nội:** Giữ `free_int >= 44 KB` sau khi khởi tạo toàn bộ màn hình UI mới (không cấp phát thêm draw buffer lớn trong internal SRAM).

---

## 1. Bản Đồ Điều Hướng & Kiến Trúc Tương Tác Tổng Thể

```mermaid
flowchart TD
    EYES["Mặt 1: Mắt AI (Mặc định)\n5-Bar EQ • Ambient Edge • Now Playing"]
    CLOCK["Mặt 2: Đồng Hồ Bàn (Ambient Clock)\nGiờ RTC to • Trạng thái cửa • Mini Eyes"]
    DASH["Mặt 3: Dashboard Cửa & Lab\nStatus Pills • 3 Log gần nhất • Mở cửa thông minh"]
    DRAWER["Quick Control Drawer (Overlay)\nĐộ sáng • Âm lượng • Focus 30p • Mở cửa • QR"]
    QR["QR Thông Minh (Overlay)\n/admin (STA) hoặc SoftAP (Offline)"]
    ALERT["Popup Sự Kiện Cửa / Chuông (Overlay)\nTự đánh thức độ sáng • Thanh đếm ngược • Intercom"]

    EYES <-->|"Vuốt Trái / Phải"| CLOCK
    CLOCK <-->|"Vuốt Trái / Phải"| DASH
    DASH <-->|"Vuốt Trái / Phải"| EYES

    EYES -->|"Vuốt Lên từ mép dưới"| DRAWER
    CLOCK -->|"Vuốt Lên từ mép dưới"| DRAWER
    DASH -->|"Vuốt Lên từ mép dưới"| DRAWER

    EYES -->|"Chạm đúp 2 mắt"| EYES
    EYES -->|"Giữ tay > 400ms (PTT)"| EYES
    DASH -->|"Chạm badge Wi-Fi / IP"| QR
    DRAWER -->|"Bấm nút QR"| QR
    ALERT -.->|"Ưu tiên cao nhất trên mọi mặt"| EYES
```

---

## 2. Chi Tiết 4 Trụ Cột Nâng Cấp UI + UX

> [!abstract]+ Trụ cột 1 — Điều hướng cử chỉ & Quick Control Drawer (Mới)
> - **Cử chỉ vuốt mượt (Gesture Router trong `ui_lcd.cc`):**
>   - Bắt `LV_EVENT_GESTURE` (`LV_DIR_LEFT` / `LV_DIR_RIGHT`) để xoay vòng 3 mặt: **Mắt AI ↔ Đồng hồ bàn ↔ Dashboard** bằng hiệu ứng trượt nhanh (`140 ms`, `LV_SCR_LOAD_ANIM_MOVE_LEFT/RIGHT`).
>   - Bắt `LV_DIR_TOP` (vuốt từ cạnh dưới lên) để mở **Quick Control Drawer** dạng bottom-sheet (`440×250 px`, nền `#0F172A`, viền `#334155`, không blur).
> - **Nội dung Quick Control Drawer (`screen_quick_drawer.cc`):**
>   - **Slider Độ sáng** (`10%..100%`) gọi trực tiếp `board_lcd_set_brightness()` tức thì khi kéo, lưu NVS khi thả tay (`LV_EVENT_RELEASED`).
>   - **Slider Âm lượng** (`0%..100%`) gọi `board_audio_set_volume()`, phát 1 tiếng beep cực ngắn (`880 Hz / 25 ms`) khi thả tay để người dùng nghe thử mức loa.
>   - **Hàng 3 nút hành động nhanh:**
>     - `Họp 30p` (**Focus / Quiet Mode**): tắt Wake Word + tắt tiếng chuông cửa trong 30 phút (chỉ nháy viền vàng hổ phách khi có khách bấm chuông), bấm lại để tắt sớm.
>     - `Mở cửa`: kích hoạt mở cửa nhanh (tôn trọng luật giữ 0.8s khi Lockdown).
>     - `QR Admin`: mở ngay `screen_qr_show()` cho URL `/admin` hiện tại.
> - **Chống đá văng về màn Mắt:** Đóng băng bộ đếm `idle_return_sec` khi tay đang chạm/kéo slider, đang mở Drawer, đang mở QR, hoặc Intercom đang hoạt động.

> [!info]+ Trụ cột 2 — Voice UX v2 & Màn Mắt Sống Động (`screen_eyes.cc`, `xiaozhi_client.cc`)
> - **Push-to-Talk cho phòng ồn (Giữ để nói — Thả là gửi):**
>   - Nối `xiaozhi_on_touch_press()` / `xiaozhi_on_touch_release()` trong [xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc):
>     - Chạm ngắn (`< 400 ms`) = hành vi hội thoại `mode="auto"` (hoặc barge-in khi đang nói).
>     - Giữ tay (`>= 400 ms`) = bắt đầu thu âm cưỡng bức `mode="manual"` (bỏ qua cắt sớm Local VAD), hiện chữ `"Đang giữ để nói — thả ra để gửi"`; nhả tay ra lập tức gọi `stop_listening_turn()`.
> - **Earcon phản hồi tức thì (`board_audio_play_tone`):**
>   - Khi Local VAD chốt xong câu và gửi `listen: stop`, phát 1 tiếng *"tích"* rất êm (`1100 Hz / 30 ms`) — người dùng biết ngay máy đã thu xong và đang đợi server.
> - **Chạm đúp vào 2 con mắt (Playful Micro-Interaction):**
>   - Chạm đúp (`<= 350 ms`) trong vùng mắt khi `Idle` → kích hoạt ngẫu nhiên `Happy` / `Winking` / `Laughing` trong `2.2 s` + chime vui, tạo cảm giác trợ lý có hồn.
> - **5-Bar Equalizer (thay 1 thanh ngang đơn):**
>   - 5 cột nhỏ `12 px` rộng, cách nhau `10 px` (tổng vùng vẽ chỉ `100×32 px`, siêu nhẹ Core 0):
>     - `Speaking`: 5 cột nhún lệch pha theo `board_audio_get_playback_level()`.
>     - `Listening`: sóng sin êm màu `listen_color`.
>     - `Thinking`: 3 chấm/cột chạy đuổi màu `think_color`.
> - **Viền trạng thái quanh màn hình (`Ambient Edge Frame`, dày `3 px`):**
>   - Ẩn khi `Idle` bình thường; bật màu theo ngữ cảnh: Xanh lơ (`Listening`), Tím (`Thinking`), Xanh lá (`Vừa mở cửa` / `Đang giữ mở`), Vàng hổ phách nhấp nháy (`Khách bấm chuông` hoặc `Focus Mode`), Đỏ (`Intercom đang bật` / `Mất kết nối`).
> - **Now Playing Bar khi phát nhạc:**
>   - Khi `TTS sentence` khớp từ khóa phát nhạc (`"Bây giờ là bài"`, `"Sắp phát bài"`), giữ tiêu đề bài hát chạy ngang gọn ở đáy màn hình và đổi nút đỏ `"Ngắt lời AI"` thành `"Dừng nhạc"`.
> - **Gợi ý xoay vòng thông minh (Contextual Hints):**
>   - Khi `Idle` > 15s, xoay vòng 4 câu gợi ý thực dụng mỗi 20s (*`"Vuốt lên: Âm lượng & Độ sáng"`*, *`"Giữ tay để nói khi phòng ồn"`*, *`"Vuốt ngang: Đồng hồ & Cửa Lab"`*, *`"Gọi \"Hi ESP\" để hỏi giờ mở cửa"`*).

> [!tip]+ Trụ cột 3 — Mặt Đồng Hồ Bàn & Auto Night Mode (`screen_clock.cc`, `application.cc`)
> - **Mặt 2: Đồng hồ bàn làm việc (`screen_clock.cc`):**
>   - Giờ lớn `HH:MM` chính giữa (dùng font lớn sạch, cập nhật 1 lần/phút khi đổi phút — gần như 0% CPU).
>   - Dòng ngày/thứ tiếng Việt (`T5, 25/12`) lấy từ `board_rtc_get()`.
>   - 1 cặp **mắt mini** (`28×32 px`) góc trên phản ánh nhanh trạng thái AI + badge **trạng thái cửa** (`Lab đang mở • đến 21:00` hoặc `Đang đóng cửa`).
>   - Thanh đáy 4 viên trạng thái gọn (`Wi-Fi`, `NUC`, `AI`, `Pin %`).
> - **Auto Night Mode thông minh (theo RTC `PCF85063`):**
>   - Từ `22:00` đến `06:30` (hoặc khi lab đóng cửa theo lịch, có công tắc bật/tắt):
>     - Tự hạ độ sáng xuống `25%` (lưu giữ độ sáng ban ngày của người dùng để tự khôi phục lúc `06:30`).
>     - Chuyển mắt sang tông dịu ít chói và tự pha trạng thái hơi lim dim (`Sleepy` nhẹ).
>   - **Auto-Wake on Event:** Hễ có khách bấm chuông, quét mặt, hoặc người dùng chạm màn hình / gọi Wake Word → lập tức bật sáng `85%`, sau `12 s` không tương tác tự dịu về `25%`.

> [!warning]+ Trụ cột 4 — Smart Door, Visitor Flow & Zero-Friction QR (`screen_dashboard.cc`, `screen_door_alert.cc`)
> - **Dashboard v2 (`screen_dashboard.cc`):**
>   - **4 Status Pills trực quan ở top bar:** `Wi-Fi` (xanh/đỏ, chạm vào mở QR), `NUC` (online/offline, chạm vào ép sync lại), `AI` (sẵn sàng/chờ mã/offline), `Pin %` (`AXP2101`).
>   - **Banner nhắc giữ mở cửa:** Khi `DoorStatus::latched_open == true`, hiện dải xanh lá trên đầu `"Cửa đang giữ mở • Chạm để khóa ngay"`.
>   - **Card 3 sự kiện gần nhất:** Đọc 3 mục mới nhất từ `access_logger` (`HH:MM • Phương thức • Kết quả`) giúp người trực bàn biết ngay ai vừa ra vào mà không cần mở Web Admin.
>   - **Nút Mở Cửa thông minh chống bấm nhầm:**
>     - Khi `allowed_now && !lockdown`: chạm 1 lần mở ngay, nút đổi màu xanh lá hiện đếm ngược (`Đang mở • 3s...`).
>     - Khi ngoài giờ hoặc `lockdown == true`: yêu cầu **giữ 0.8 s** (có thanh tiến trình chạy đầy ngay trên nút) mới gửi lệnh mở cửa.
> - **Popup Chuông Cửa & Cảnh Báo v2 (`screen_door_alert.cc`):**
>   - Thêm **thanh đếm ngược 4 px** chạy mượt ở cạnh dưới popup.
>   - Khi bấm **`Nói chuyện` (Intercom)** trên popup chuông cửa: tự tạm dừng nhạc/Xiaozhi (`xiaozhi_set_mic_paused(true)` đã có sẵn), bật Intercom 2 chiều ngay, đóng popup nhưng giữ viền đỏ nhắc Intercom đang bật.
> - **QR 1 chạm theo ngữ cảnh:**
>   - Chạm badge `Wi-Fi / IP` (hoặc nút `QR Admin` trong Drawer):
>     - Nếu `sta_connected == true`: hiển thị QR mở thẳng `http://<sta_ip>/admin`.
>     - Nếu `sta_connected == false`: hiển thị QR kết nối Wi-Fi SoftAP cứu hộ (`DEFAULT_AP_SETUP_SSID` / `http://192.168.4.1`).

---

## 3. Lộ Trình Thực Hiện 4 Chặng (An Toàn & Kiểm Chứng Từng Chặng)

```mermaid
flowchart TD
    S1["Chặng 1: Điều hướng 3 mặt + Quick Control Drawer + QR 1 chạm\n(UI nền tảng, không đụng audio)"]
    S2["Chặng 2: Voice UX v2 (PTT giữ-thả + Earcon + 5-Bar EQ + Now Playing + Edge Frame)\n(Nâng trải nghiệm AI)"]
    S3["Chặng 3: Mặt Đồng Hồ Bàn + Auto Night Mode + Focus Mode 30p\n(Tự thích nghi ngày/đêm & họp)"]
    S4["Chặng 4: Dashboard v2 (3 Log + Nút Mở Cửa giữ 0.8s + Banner Latch) & Alert Progress\n(Hoàn thiện UX Cửa Lab)"]

    S1 -->|"Build + Test COM25"| S2
    S2 -->|"Build + Test COM25"| S3
    S3 -->|"Build + Test COM25"| S4
```

### Danh sách file dự kiến tạo mới / chỉnh sửa

> [!info]+ Chặng 1 — Gesture Router + Quick Drawer + QR 1 chạm
> - **Tạo mới:** `waveshare_4b/main/ui_lcd/screen_quick_drawer.h`, `waveshare_4b/main/ui_lcd/screen_quick_drawer.cc`
> - **Chỉnh sửa:**
>   - [ui_lcd.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/ui_lcd.cc): quản lý điều hướng 3 mặt + gọi Drawer + đóng băng idle timer.
>   - [CMakeLists.txt](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/CMakeLists.txt): đăng ký file `.cc` mới.
>   - [screen_eyes.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/screen_eyes.cc) & [screen_dashboard.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/screen_dashboard.cc): gắn sự kiện vuốt trái/phải/lên và chạm badge mở QR.

> [!info]+ Chặng 2 — Voice UX v2 & Màn Mắt Sống Động
> - **Chỉnh sửa:**
>   - [xiaozhi_client.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/xiaozhi/xiaozhi_client.cc): hoàn thiện `xiaozhi_on_touch_press()` / `xiaozhi_on_touch_release()` cho Push-to-Talk (`mode="manual"`), thêm micro-earcon chốt câu (`board_audio_play_tone(1100, 30)`).
>   - [screen_eyes.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/screen_eyes.cc): 5-Bar Equalizer, Ambient Edge 3px, Now Playing bar, chạm đúp 2 mắt, giữ tay PTT, xoay vòng Contextual Hints.

> [!info]+ Chặng 3 — Desk Clock + Auto Night Mode + Focus Mode 30p
> - **Tạo mới:** `waveshare_4b/main/ui_lcd/screen_clock.h`, `waveshare_4b/main/ui_lcd/screen_clock.cc`
> - **Chỉnh sửa:**
>   - [application.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/application.cc): quản lý trạng thái Night Mode (đọc `board_rtc_get()` trong `Tick1s()`), tự nâng độ sáng khi có `OnDoorEvent` / tương tác, bộ đếm ngược Focus Mode 30p.
>   - [ui_lcd_bridge.h](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/include/contracts/ui_lcd_bridge.h) & [ui_lcd.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/ui_lcd.cc): thêm `ui_lcd_show_clock()`, `ui_lcd_set_focus_mode()`.

> [!info]+ Chặng 4 — Dashboard v2 & Door Alert v2
> - **Chỉnh sửa:**
>   - [screen_dashboard.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/screen_dashboard.cc): 4 Status Pills bấm được, card 3 log ra/vào gần nhất từ `door_get_logs()`, banner nhắc `latched_open`, nút Mở Cửa 1 chạm / giữ 0.8s khi Lockdown.
>   - [screen_door_alert.cc](file:///d:/01_Workspace/01_Personal/M5-DOOR/waveshare_4b/main/ui_lcd/screen_door_alert.cc): thanh progress bar 4px đếm ngược tự đóng, nút `Nói chuyện` đồng bộ Intercom mượt.

---

## 4. Tiêu Chí Nghiệm Thu Sau Mỗi Chặng

1. **Biên dịch sạch:** `pio run -d waveshare_4b` trả `exit code 0`, không cảnh báo lỗi mới.
2. **Không tụt RAM nội & không treo Watchdog:** Sau boot + mở đủ 3 mặt + kéo Drawer + phát nhạc 3 phút: `free_int >= 44 KB`, **0** cảnh báo `AFE(FEED) is full`, **0** lỗi `task_wdt`.
3. **Màn hình cân chuẩn:** Không lệch trái, không rách hình khi vuốt chuyển mặt trong lúc đang phát nhạc hoặc kết nối WSS.
4. **Kiểm tra UX thực tế trên `COM25`:**
   - Vuốt lên chỉnh sáng/âm lượng phản hồi ngay; vuốt ngang qua lại 3 mặt mượt.
   - Giữ tay 1 giây để nói câu lệnh rồi thả → log hiện `Listening stopped` ngay sau khi nhả tay.
   - Chạm badge Wi-Fi/IP → hiện QR quét mở được `/admin` bằng điện thoại.
   - Bật Lockdown → chạm nhẹ nút Mở Cửa không mở, giữ 0.8s thanh chạy đầy mới mở.
