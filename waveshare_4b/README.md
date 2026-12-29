# Panel để bàn (Waveshare ESP32-S3-Touch-LCD-4B)

Màn hình cảm ứng kiêm trợ lý giọng nói của lab. Panel làm được mọi việc của bộ Raspberry Pi + Taiji Pi
(xem `pi_assistant/`), cộng thêm phần cửa: chuông, đàm thoại, trạng thái cửa.

```text
Panel ──Wi-Fi──► server Xiaozhi    nhận giọng nói, AI, giọng đọc
      ──Wi-Fi──► NUC Hub           cửa, nhạc YouTube, tin tức
      ──ESP-NOW─► đèn
```

## Cách dùng
| Thao tác | Khi đang chờ | Khi đang nghe | Khi đang trả lời |
|---|---|---|---|
| Nói "Jarvis" | Bắt đầu nói chuyện | – | Ngắt lời, nghe câu mới |
| Chạm đôi mắt | Bắt đầu nói chuyện | Kết thúc | Ngắt lời, nghe câu mới |

### Câu lệnh panel tự hiểu
Panel làm ngay, kêu "ting" và hiện kết quả lên màn hình, không đọc thành tiếng. Nói kiểu khác thì AI xử lý.

| Việc | Nói ví dụ |
|---|---|
| Mở nhạc YouTube | "Mở bài Lạc Trôi", "Mở nhạc Sơn Tùng" |
| Điều khiển nhạc | "Bài khác", "Tắt nhạc", "Phát tiếp", "Thêm bài Chìm Sâu vào hàng chờ" |
| Âm lượng | "To lên", "Nhỏ lại", "Âm lượng 40%" |
| Hẹn giờ, báo thức | "Hẹn giờ 5 phút", "Báo thức 7 giờ sáng mai", "Báo thức 7 giờ sáng các ngày trong tuần" |
| Nhắc việc | "Nhắc tôi 10 phút nữa tắt bếp", "Nhắc tôi 8 giờ tối nay nộp bài" |
| Hẹn giờ đèn, nhạc | "30 phút nữa tắt nhạc", "Mỗi ngày lúc 22 giờ 30 tắt đèn" |
| Hủy hẹn | "Hủy báo thức", "Xóa hết lời nhắc" |
| Đèn | "Bật đèn", "Bật đèn màu đỏ", "Tắt đèn" |

Hỏi AI: thời tiết, tin tức, tình trạng cửa, "có những lời nhắc nào?"...

### Nhạc
- Chỉ có tiếng, không có hình. NUC tìm bài trên YouTube, panel phát ra loa.
- Hết bài thì tự phát tiếp vài bài liên quan.
- Khi đang có nhạc, vuốt ngang để tới màn hình nhạc: tạm dừng, bài tiếp, tắt nhạc.
- Âm thanh ra loa được xử lý cho loa nhỏ (`speaker_sound.h`): thêm tiếng trầm, nén và chặn đỉnh để to mà không rè.
- Nói chuyện, chuông báo, chuông cửa và đàm thoại làm nhạc tạm dừng, xong thì phát tiếp đúng chỗ cũ.

### Chế độ điện thoại
Màn hình chính thành các ô màu kiểu Nokia X, thay cho đôi mắt. Bật: vuốt từ dưới lên, chạm **Điện thoại**.
Tắt: ô **Cài đặt**. Panel nhớ chế độ này sau khi mất điện.

| Ô | Việc |
|---|---|
| Gọi cửa | Đàm thoại với người ngoài cửa |
| Cửa lab, Trợ lý, Đồng hồ | Các màn hình sẵn có của panel |
| Đèn | Bật, tắt, chọn màu, độ sáng |
| Báo thức | Thêm, xóa; số trên ô là số lời nhắc đang chờ |
| Tin tức | 5 tin mới nhất |
| YouTube | Gõ tên bài (không dấu cũng được) hoặc chọn gợi ý; chỉ phát tiếng |
| Máy tính, Bấm giờ, Rắn | Chạy trên panel, không cần mạng |
| Ô lớn | Giờ, ngày, bài đang phát, lời nhắc gần nhất, tình trạng cửa; chạm để mở |

Nút micro ở giữa để nói chuyện, `<` hoặc vuốt sang phải để quay lại. Nói "Jarvis" và mọi câu lệnh vẫn dùng được.
Panel không cài được file APK (cần Android) và không gọi điện, nhắn tin qua SIM được (không có phần di động).

### Báo thức và lời nhắc
- Chuông reo 60 giây; chạm màn hình hoặc nói "Jarvis" để tắt. Đang nói chuyện thì chuông đợi nói xong mới reo.
- Lưu trong panel nên không mất khi mất điện, và vẫn reo khi mất mạng. Lời nhắc gần nhất hiện ở màn hình đồng hồ.

### Tự nghe
Nút trong bảng kéo nhanh lần lượt chuyển qua ba chế độ:
- **Tự nghe** (mặc định): nghe thấy tiếng nói là trả lời.
- **Gọi tên**: chỉ trả lời khi được gọi "Trung ơi" hoặc nghe thấy lệnh rõ ràng. Nên dùng khi phòng đông người.
- **Nghe: tắt**: chỉ nghe khi nói "Jarvis" hoặc chạm.

## Build và nạp
```powershell
cd waveshare_4b
pio run
.\scripts\flash_all.ps1 -Port COM17
```
Cài đặt, Wi-Fi và lời nhắc được giữ nguyên. Nhạc và tin tức cần NUC Hub bản mới (xem `nuc_hub/README.md`); với hub cũ,
panel báo "NUC Hub chưa có phần nhạc", các phần khác vẫn chạy.

## Khi có lỗi
- Không mở được bài nào: NUC Hub có đang chạy không? YouTube hay thay đổi, nên thử tải lại image của hub để có yt-dlp mới.
- Nhạc bị ngắt quãng: panel trữ sẵn khoảng 15 giây nên mạng khựng ngắn không sao. Xem log `music`: dòng "loading at N KB/s"
  phải hơn 32; "The sound ran out" là mạng tới NUC quá chậm.
- Hẹn giờ báo "chưa có giờ đúng": panel cần Wi-Fi ít nhất một lần để lấy giờ.
- Log: `pio device monitor -p COM17`, tìm `assist` và `music`.

## Cấu trúc
- `main/assist/`: nhạc, lời nhắc và câu lệnh tiếng Việt. Câu lệnh phải hiểu giống hệt `pi_assistant/assistant/`;
  sửa một bên thì sửa cả hai, `tests/panel_assist` so sánh chúng với nhau.
- `main/xiaozhi/`: nối với server Xiaozhi. Không file nào ở đây hoặc trong `main/assist/` được mở cửa.
- `main/lab_door/`: cửa và NUC Hub. `main/ui_lcd/`: màn hình; chế độ điện thoại là
  `screen_phone.cc`, các ứng dụng của nó ở `phone_apps.cc`.

Test trên máy tính, không cần panel: `python -m pytest tests/panel_assist` (cần g++ và gói Python của `nuc_hub`).
