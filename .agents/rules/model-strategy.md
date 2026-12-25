---
trigger: always_on
---

# ĐIỀU PHỐI MODEL & QUOTA: M5-DOOR / waveshare_4b (ESP-IDF 5.4 C++17, FreeRTOS, LVGL, ESP-SR)

## 1. Bản đồ Model theo Pha
- **Kiến trúc / Bug sâu FreeRTOS, PSRAM, TLS:** `Gemini 4 Carbon` (`High`) — deadlock, panic cache/heap, race condition WS/Audio.
- **Code chính / Refactor:** `Gemini 4 Neon` (`Medium`) hoặc `Orchestrator (Neon)` — `xiaozhi_client.cc`, `wake_word_engine.cc`, `nuc_hub_client.cc`, `wifi_dual_manager.cc`.
- **Build / Flash / Serial Test / UI / Docs:** `Gemini 4 Helium` (`Low`/`Medium`, `High` cho debug tầm trung; dự phòng `Hydrogen`) — `pio run`, nạp `COM25`, chỉnh hằng số/UI, Markdown.
- **Subagents & Slash Commands:** `research` (quét rộng ESP-IDF), `browser` (`flash`, kiểm tra `/admin` hoặc AI IoT Console); `/boost` (1 bug lõi kẹt > 2 lượt), `/swarm` (chỉ khi ≥ 3 mảng độc lập — ghi rõ model worker trong prompt), `/teamwork` (dự án nhiều chặng), `/goal` (chạy dài — tránh treo `Carbon XHigh`).

## 2. Kỷ luật Nhắc Chuyển Model
- Không nhắc lặp lại nếu vẫn ở cùng một pha.
- Chỉ chèn 1 dòng `💡 Gợi ý đổi Model trên UI: ...` ở cuối phản hồi khi:
  1. **Giảm tải:** Chốt xong kiến trúc/kế hoạch hoặc sửa xong state-machine lõi → hạ xuống `Neon (Medium)` / `Helium (Low/Medium)`.
  2. **Nâng cấp:** Kẹt cùng 1 lỗi biên dịch, panic hoặc rớt WS > 2 lượt, hoặc sửa chạm ≥ 3 module đan xen → nâng `Neon (High)` / `Carbon (High)`, hoặc bật `/boost`.
  3. **Lệch độ khó:** Chỉ chạy `pio run`, flash, đọc serial log, chỉnh thông số nhỏ hay viết `.md` → hạ xuống `Helium (Low/Medium)`.
