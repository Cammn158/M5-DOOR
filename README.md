# Door_M5 — Hệ Thống Cửa Thông Minh Lab 3 Node (M5 Core2 + Intel NUC Funnel + AtomS3R-Cam)

Kiến trúc phân tán 3 thiết bị đồng bộ hoàn toàn:

```text
 [Điện thoại / PC từ xa]                    [Tại bàn trong Lab]
           │                                   M5Stack Core2
   Tailscale Funnel                         (Đầu não tại bàn:
   (HTTPS công khai)                         nút Mở cửa 1 chạm +
           │                                 Xiaozhi AI chỉ đọc)
           └──────────────► ┌─────────────┐ ◄────┘  Wi-Fi LAN HTTP
                            │  Intel NUC  │        (X-Device-Token)
                            │ (ngay cửa)  │
                            │  nuc_hub/   │  <- Trung tâm đồng bộ lịch, PIN, log
                            └──────┬──────┘
                         Cáp USB-C trực tiếp
                        (USB Serial/JTAG CDC)
                            ┌──────▼──────┐
                            │ AtomS3R-Cam │  <- Nhận diện khuôn mặt (esp-dl)
                            │ (ngay cửa)  │     + Kiểm tra lịch giờ nội bộ (NVS)
                            └──────┬──────┘     + Tự kích xung Relay 3s rồi tự ngắt
                     Grove Port A (Dây Vàng = GPIO 2)
                            ┌──────▼──────┐
                            │ M5 Relay    │  <- Đóng cắt khóa cửa 12V (nguồn rời
                            │ Unit (U023) │     + diode 1N4007 dập xung)
                            └─────────────┘
```

---

## 1. Đấu nối phần cứng

### Tại cửa chính (AtomS3R-Cam + Intel NUC + Relay)
1. **NUC ↔ AtomS3R-Cam:** Cắm cáp **USB-C** trực tiếp từ NUC vào AtomS3R-Cam (vừa cấp nguồn 5V ổn định vừa truyền lệnh Serial CDC — không phụ thuộc Wi-Fi).
2. **AtomS3R-Cam ↔ M5Stack Mini 3A Relay Unit (U023):** Cắm thẳng cáp **Grove 4-pin** vào cổng **Grove Port A** trên AtomS3R-Cam:
   - Đen: `GND` | Đỏ: `5V` | **Vàng: `GPIO 2` (chân kích Relay mặc định, Active HIGH)** | Trắng: `GPIO 1` (dự phòng).
   - Cơ chế **Strictly One-Shot Pulse (`3000 ms` mặc định)**: kích đóng 3 giây rồi **tự động nhả OFF** bằng `esp_timer` (không giữ HIGH/LOW liên tục), khởi tạo Safe OFF khi boot.
3. **An toàn điện:** Dùng nguồn **12V rời** cho khóa cửa + mắc ngược diode `1N4007` song song cuộn dây khóa.

### Tại bàn trong Lab (M5Stack Core2)
- Chỉ cần cấp nguồn USB-C và kết nối Wi-Fi Lab (`STA`).
- Màn hình cảm ứng hiển thị đồng hồ, trạng thái `NUC+Atom: OK`, nút **`Mở cửa`** 1 chạm (gửi lệnh tới NUC → Atom kích xung 3s), thông báo realtime khi có người mở cửa / bấm chuông, và trợ lý ảo **Xiaozhi AI** (giữ bất biến bảo mật: chỉ đọc trạng thái & lịch, không có quyền mở khóa).

---

## 2. Build & Triển khai từng thành phần

### A. Nạp firmware AtomS3R-Cam (`atoms3r_cam/`)
```powershell
cd atoms3r_cam
pio run -t upload
```

### B. Chạy NUC Hub & bật Tailscale Funnel (`nuc_hub/`)
- **Linux NUC (Ubuntu/Debian):**
  ```bash
  cd nuc_hub
  chmod +x scripts/setup_funnel.sh
  ./scripts/setup_funnel.sh
  tailscale funnel status
  ```
- **Windows NUC:**
  ```powershell
  cd nuc_hub
  .\scripts\run_nuc_hub.ps1 -Port 8080 -EnableFunnel
  ```
- Đăng nhập quản trị tại `https://<link-funnel>/admin` (hoặc `http://<IP-NUC>:8080/admin`) bằng tài khoản `admin` và mật khẩu ban đầu mà Hub in ra log ở lần chạy đầu (đổi ngay), cài mã PIN thành viên, đăng ký khuôn mặt, chỉnh lịch giờ T2–CN và lấy `Device Token` cho M5.

### C. Nạp firmware & Web UI cho M5Stack Core2 (`main/` + `web_ui/`)
```powershell
# 1. Build & flash firmware Core2
pio run -t upload

# 2. Nén & nạp Web UI (LittleFS www_fs)
py scripts/build_web_fs.py
.\scripts\flash_web_only.ps1 -Port COM13
```
- Vào `/admin` của M5 Core2 → **Tab 2 (Cửa & Lịch)** → mục **Kết nối NUC Hub & AtomS3R-Cam**:
  - Bật **Chế độ NUC Hub**
  - Nhập URL LAN của NUC (VD `http://192.168.1.50:8080`)
  - Nhập `Device Token` lấy ở trang `/admin` của NUC → **Lưu NUC Hub**.

### D. Nạp panel để bàn Waveshare 4B (`waveshare_4b/`)
Trợ lý giọng nói, nhạc YouTube, báo thức, chuông cửa: xem [waveshare_4b/README.md](waveshare_4b/README.md).

---

## 3. Kiểm thử tự động
```powershell
.\tests\run_all.ps1
```
Chạy đủ: kiểm tra gzip Web UI (< 40KB), test C++ `door_sec` + `xiaozhi_and_cam`, kiểm toán bảo mật tĩnh Xiaozhi & REST parity, test `nuc_hub` (`HubStore` + `AtomSerialBridge` + nhạc) và test trợ lý của panel.
