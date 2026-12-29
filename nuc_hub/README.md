# ACLAB NUC Door Hub (Tailscale Funnel + AtomS3R-Cam USB Bridge + M5 Desk Sync)

Service trung tâm chạy trên **Intel NUC đặt ngay cửa chính Lab**:
1. Kết nối trực tiếp **USB-C** tới **AtomS3R-Cam** (tự dò cổng ESP32-S3 VID `0x303A`, cấp nguồn luôn, tự động đồng bộ giờ & lịch mở cửa xuống Atom, nhận sự kiện nhận diện khuôn mặt và gửi lệnh kích xung Relay 3 giây tự ngắt).
2. Phát giao diện Web mở cửa từ xa qua **Tailscale Funnel** (`https://<ten-nuc>.tail700392.ts.net/` và `/admin`).
3. Cung cấp **LAN Sync API** (`/api/device/*` bảo vệ bằng `X-Device-Token`) để **M5Stack Core2 đặt tại bàn** mở cửa 1 chạm và nhận thông báo realtime khi có người ra vào / bấm chuông.

---

## Đấu nối tại cửa chính

1. **NUC ↔ AtomS3R-Cam:** Cắm cáp **USB-C** trực tiếp từ NUC vào cổng USB-C của AtomS3R-Cam.
2. **AtomS3R-Cam ↔ M5Stack Mini 3A Relay Unit (U023):** Cắm cáp **Grove 4-pin chuẩn** vào cổng **Grove Port A** của AtomS3R-Cam:
   - Đen = `GND`, Đỏ = `5V`, **Vàng = `GPIO 2` (chân kích Relay mặc định, Active HIGH)**, Trắng = `GPIO 1` (dự phòng).
3. **Relay ↔ Khóa cửa:** Nguồn 12V rời + diode `1N4007` dập xung (chế độ xung one-shot 3 giây tự tắt, không giữ HIGH/LOW).

---

## Cài đặt & chạy nhanh

### Cách 1A: Pull trực tiếp Docker Image từ GHCR (Gọn nhất — không cần chép code lên NUC)
Khi đẩy repo lên GitHub, workflow `.github/workflows/publish-nuc-hub.yml` sẽ tự động đóng gói sẵn app + `esptool` + firmware AtomS3R-Cam thành 1 image `ghcr.io/<github-user>/door-nuc-hub:latest`.

Trên **Intel NUC** chỉ cần duy nhất 1 file `docker-compose.yml` (lấy từ `docker-compose.ghcr.yml`):
```bash
mkdir -p ~/door-hub && cd ~/door-hub
# Dán nội dung nuc_hub/docker-compose.ghcr.yml vào docker-compose.yml, rồi chạy:
export GITHUB_USER="<ten-github-cua-ban-viet-thuong>"
docker compose pull

# Nạp firmware AtomS3R-Cam v2.0 thẳng từ image qua cáp USB-C (giữ nguyên khuôn mặt NVS):
docker compose run --rm door-hub flash-atom

# Khởi chạy NUC Hub + bật Tailscale Funnel:
docker compose up -d
sudo tailscale funnel --bg 8080
tailscale funnel status
```

### Cách 1B: Build Docker Compose tại chỗ từ mã nguồn
```bash
cd nuc_hub
cp .env.example .env
# (Chỉnh sửa .env nếu muốn tự đặt DOOR_ADMIN_PASS, DOOR_DEVICE_TOKEN hoặc cổng)

# A. Nếu NUC đã cài Tailscale trên máy chủ (đơn giản nhất):
docker compose up -d --build
./scripts/flash_atom_from_nuc.sh
sudo tailscale funnel --bg 8080
tailscale funnel status

# B. Hoặc chạy cả Tailscale Funnel bên trong Docker (điền TS_AUTHKEY vào .env):
docker compose --profile funnel up -d --build
```
- Dữ liệu cấu hình (`config.json`) và nhật ký (`access_log.jsonl`) được lưu bền vững tại `./data`.
- Container gắn `/dev:/dev` + `device_cgroup_rules` (`c 166:* rmw`, `c 188:* rmw`) để **tự nhận lại AtomS3R-Cam** ngay cả khi rút/cắm lại cáp USB-C mà không cần restart container.

### Cách 2: Chạy trực tiếp bằng Python trên Linux NUC (Ubuntu/Debian)
```bash
cd nuc_hub
chmod +x scripts/setup_funnel.sh
./scripts/setup_funnel.sh
```
Kiểm tra link Tailscale Funnel công khai:
```bash
tailscale funnel status
```

### Trên Windows NUC
```powershell
cd nuc_hub
.\scripts\run_nuc_hub.ps1 -Port 8080 -EnableFunnel
```

---

## Nhạc và tin tức cho panel để bàn
Panel không tự chạy được `yt-dlp` và `ffmpeg`, nên hub tìm bài trên YouTube, giải mã rồi gửi tiếng (PCM 16 kHz) qua mạng LAN.
Không lưu file nào. Image Docker đã có sẵn mọi thứ; chạy bằng Python thì cài thêm `ffmpeg` và `deno`.

- Hub đang chạy bản cũ thì phải cập nhật: `docker compose pull && docker compose up -d` (hoặc `up -d --build`).
- `docker-compose` bản 1 (kiểm tra: `docker-compose version`) có thể báo `KeyError: 'ContainerConfig'` khi cập nhật và để hub tắt.
  Dữ liệu nằm ở `./data` nên cứ xóa container cũ rồi chạy lại: `docker rm -f <tên container của hub>`, `docker-compose up -d`.
- YouTube hay thay đổi. Tự nhiên không mở được bài nào thì build lại image để lấy `yt-dlp` mới: `docker compose build --no-cache`.
- API (cần `X-Device-Token`): `POST /api/device/music/find`, `GET /api/device/music/{track}?wait=`,
  `GET /api/device/music/{track}/pcm?start=&count=`, `POST /api/device/music/{track}/stop`, `GET /api/device/news`.

---

## Thông tin mặc định lần chạy đầu
- **Admin Web (`/admin`):** tài khoản `admin`, mật khẩu ngẫu nhiên in ra log một lần khi Hub tạo cấu hình: `docker compose logs | grep "First admin login"` *(đổi ngay ở Tab 3)*
- **Device Token đồng bộ M5:** chuỗi ngẫu nhiên, xem ở `/admin` Tab 3 *(dán vào M5 Core2 `/admin` kèm URL LAN của NUC, VD `http://192.168.1.50:8080`)*
- **Biến môi trường tùy chọn:** `DOOR_ADMIN_PASS` (từ 6 ký tự) và `DOOR_DEVICE_TOKEN` (từ 8 ký tự), chỉ dùng ở lần chạy đầu; `DOOR_HUB_PORT` (mặc định `8080`), `ATOM_PORT` (`auto` hoặc `/dev/ttyACM0` / `COM5`), `DOOR_TZ_OFFSET_MIN` (`420` = UTC+7).
