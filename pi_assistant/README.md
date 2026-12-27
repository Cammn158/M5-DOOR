# Trợ lý giọng nói Xiaozhi trên Raspberry Pi

```text
Taiji Pi S3 ──USB──► Raspberry Pi ──Wi-Fi──► server Xiaozhi
wakeword, chạm,       chương trình này        nhận giọng nói, AI, giọng đọc
màn hình tròn              │
                      USB: loa tích hợp mic
```

## Cài đặt
1. Nạp firmware Taiji Pi (cắm vào máy tính): trong `taiji_pi_s3/` chạy `pio run`, rồi `scripts/flash_all.ps1 -Port COMx`.
2. Cắm Taiji Pi và loa vào cổng USB của Raspberry Pi.
3. Chép thư mục này sang Pi rồi chạy `./install.sh` (cần mật khẩu sudo). Chương trình tự chạy mỗi khi bật Pi.
4. Lần đầu, màn hình hiện mã 6 số: vào trang Xiaozhi → chọn trợ lý → thêm thiết bị → nhập mã.

## Cách dùng
| Thao tác | Khi đang chờ | Khi đang nghe | Khi đang trả lời |
|---|---|---|---|
| Nói "Jarvis" | Bắt đầu nói chuyện | – | Ngắt lời, nghe câu mới |
| Chạm màn hình | Bắt đầu nói chuyện | Kết thúc | Ngắt lời, nghe câu mới |

Im lặng 20 giây thì tự về màn hình chờ.

**Nhạc YouTube:** nói "bật bài Lạc Trôi", "mở nhạc Sơn Tùng"... Pi tự tìm trên YouTube và phát thẳng, không lưu file.
Chạm màn hình để dừng hẳn. Gọi "Jarvis" thì nhạc tạm dừng để nghe lệnh, xong sẽ phát tiếp đúng chỗ cũ. Hết bài, máy tự phát
thêm 5 bài liên quan (`autoplay_songs = 0` để tắt). YouTube hay thay đổi nên Pi tự cập nhật yt-dlp mỗi tuần; nếu vẫn không mở
được bài nào thì chạy `.venv/bin/pip install -U "yt-dlp[default]" deno` trong thư mục này.

### Các câu lệnh khác
| Việc | Nói ví dụ |
|---|---|
| Điều khiển nhạc | "Bài khác", "Tắt nhạc", "Phát tiếp", "Thêm bài Chìm Sâu vào hàng chờ" |
| Âm lượng | "To lên", "Nhỏ lại", "Âm lượng 40%" |
| Hẹn giờ, báo thức | "Hẹn giờ 5 phút", "Báo thức 7 giờ sáng mai", "Báo thức 7 giờ sáng các ngày trong tuần" |
| Nhắc việc | "Nhắc tôi 10 phút nữa tắt bếp", "Nhắc tôi 8 giờ tối nay nộp bài" |
| Hẹn giờ đèn, nhạc | "30 phút nữa tắt nhạc", "Mỗi ngày lúc 22 giờ 30 tắt đèn", "7 giờ sáng mai bật nhạc Sơn Tùng" |
| Hủy hẹn | "Hủy báo thức", "Xóa hết lời nhắc" |
| Hỏi thông tin | Thời tiết, tin tức, tình trạng Raspberry Pi, cửa lab, "có những lời nhắc nào?" |

- Các lệnh trong bảng (trừ hỏi thông tin) do Pi tự hiểu: máy kêu "ting" và hiện kết quả lên màn hình, không đọc thành tiếng.
  Nói kiểu khác thì AI xử lý qua công cụ.
- Chuông báo reo 60 giây; chạm màn hình hoặc gọi "Jarvis" để tắt. Đang nói chuyện thì chuông đợi nói xong mới reo.
- Lời nhắc được lưu trên Pi nên không mất khi khởi động lại hay mất điện, và vẫn reo khi server Xiaozhi bị sập.
- Muốn hỏi được tình trạng cửa thì đặt `hub_url`. Chỉ xem được: trợ lý trên Pi không mở được cửa.

**Tự nghe:** máy luôn đo độ ồn của phòng. Khi có người nói to hơn hẳn mức bình thường, máy tự bắt đầu nghe, không cần
"Jarvis" hay chạm. Lúc này máy chỉ trả lời nếu được gọi "Trung ơi" hoặc nghe thấy lệnh rõ ràng (đèn, nhạc, hẹn giờ, âm lượng);
trả lời rồi thì nói tiếp không cần gọi tên. Muốn máy trả lời mọi câu như trước: `auto_needs_name = false`. Âm thanh chỉ được gửi lên server từ lúc đó. Tắt bằng `auto_listen = false` trong file cấu hình;
hay bị kích hoạt nhầm thì tăng `auto_above_normal`. Nếu liên tiếp chỉ nghe thấy tiếng ồn, máy tạm ngưng tự nghe 5 giây rồi
lâu dần tới 1 phút; "Jarvis" và chạm vẫn dùng được trong lúc đó.

## Cấu hình (không bắt buộc)
Tạo `~/.config/xiaozhi-assistant/config.toml`; các mục và giá trị mặc định nằm trong `assistant/config.py`. Ví dụ:
```toml
idle_timeout_s = 30
hub_url = "http://192.168.1.50:8080"   # NUC Hub, để hỏi tình trạng cửa
end_silence_ms = 1000     # tăng nếu hay bị cắt giữa câu, giảm nếu chờ lâu (mặc định 800)
audio_device = "plughw:CARD=USB,DEV=0"
```
Sửa xong chạy `sudo systemctl restart xiaozhi-assistant`.

## Khi có lỗi
- Xem log: `journalctl -u xiaozhi-assistant -f`
- Pi có nhận loa không: `arecord -l` và `aplay -l` đều phải liệt kê loa USB.
- Pi có nhận Taiji Pi không: `ls /dev/ttyACM*`

## Chạy test
`pip install -r requirements.txt pytest`, rồi `python -m pytest tests`. Không cần phần cứng.
