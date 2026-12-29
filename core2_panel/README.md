# Panel nhỏ (M5Stack Core2)

M5Stack Core2 với các chức năng của panel để bàn: trợ lý giọng nói, nhạc YouTube, báo thức, đèn, cửa, chế độ điện thoại.
Phần lớn mã nguồn dùng chung với `../waveshare_4b/main`; thư mục này chỉ có phần cứng, màn hình 320×240 và từ đánh thức.
Câu lệnh, cách nghe nhạc, báo thức: xem [../waveshare_4b/README.md](../waveshare_4b/README.md).

## Khác với panel
| | Panel | Core2 |
|---|---|---|
| Từ đánh thức | "Jarvis", tự đặt được | "Hi ESP", chọn trong `/admin` |
| Đang trả lời hoặc đang phát nhạc | Gọi tên hoặc chạm để ngắt | Chỉ chạm được: loa và micro dùng chung một đường, mỗi lúc chạy một thứ |
| Đàm thoại với cửa | Nói và nghe cùng lúc | Mỗi lúc một bên nói |
| Đôi mắt | Đủ kiểu | Kiểu 5 trở đi vẽ đơn giản hơn |

## Ba vòng tròn dưới màn hình
| | Trái | Giữa | Phải |
|---|---|---|---|
| Bình thường | Màn hình trước | Nói chuyện | Màn hình sau |
| Đang nói chuyện | Hủy, hoặc giảm âm lượng | Gửi, hoặc dừng | Tăng âm lượng |
| Chế độ điện thoại | Quay lại | Nói chuyện | Màn hình chính |

Mở cửa: giữ nút **Mở cửa** gần 1 giây khi nút hiện "Giữ để mở".

## Cài đặt lần đầu
1. **Wi-Fi**: vào mạng `ACLAB-Core2-Setup` do máy phát, mở `/admin`, chọn Wi-Fi. Máy chỉ nhớ một mạng, băng tần 2,4 GHz.
2. **Trợ lý**: máy hiện mã 6 số. Nhập mã ở https://xiaozhi.blong.id.vn để thêm thiết bị.
3. **NUC Hub**: trong `/admin`, mục NUC Hub, nhập `https://aclab-1.tail700392.ts.net` và Device Token (xem ở `/admin` của Hub) rồi lưu. Cửa, nhạc và tin tức cần phần này.
4. **Mật khẩu**: mật khẩu ban đầu của Wi-Fi máy phát và của `admin` là một, máy tự sinh và hiện ở màn hình QR. Đổi mật khẩu quản trị, nhất là khi máy dùng Wi-Fi ai cũng vào được.

Trên Wi-Fi không có mật khẩu, hãy dùng địa chỉ `https://` như trên. Với `http://<IP của NUC>:8080`, người cùng mạng đọc được
mã thiết bị và dùng nó để mở cửa.

## Build và nạp
```powershell
cd core2_panel
pio run -e core2-panel
python scripts/flash.py --port COM12
```
- Lần đầu thay firmware Arduino cũ: thêm `--first`. Wi-Fi và mã thiết bị cũ được giữ lại.
- Chỉ nạp lại chương trình: thêm `--app-only`.
- Sửa `sdkconfig.defaults` thì xóa `sdkconfig.core2-panel` trước khi build.

## Thử qua cổng USB
Bản `core2-panel-test` nhận lệnh chạm, chụp màn hình và đo đạc qua cổng USB. Ai cắm được cáp cũng điều khiển được máy, nên chỉ
dùng khi thử, xong thì nạp lại bản `core2-panel`.
```powershell
pio run -e core2-panel-test
python scripts/flash.py --env core2-panel-test --app-only
python scripts/ui_test.py --port COM12 --out shots "phone 1" "wait 1" "png home"
```
Khi đã nối NUC Hub, chạm hoặc giữ nút **Mở cửa** trong lúc thử là mở cửa thật.

## Khi có lỗi
- Nhạc bị ngắt quãng: xem log `music`, dòng "loading at N KB/s" phải hơn 32.
- Hiện "USB" thay cho phần trăm pin: máy không đo được pin, rút cáp là tắt.
- Log: `pio device monitor -p COM12`.
