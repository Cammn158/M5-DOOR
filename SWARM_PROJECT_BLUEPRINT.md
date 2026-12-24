# Bản Thiết Kế & Điều Phối Swarm: Cửa Thông Minh Lab + Trợ Lý Ảo Xiaozhi (M5Stack Core2)

> [!IMPORTANT]
> **Mục đích tài liệu:** File Markdown này **tự chứa 100% (self-contained)** toàn bộ đặc tả kỹ thuật, cấu trúc thư mục, phân vùng Flash, hợp đồng API, đội ngũ **Swarm**, quy tắc **giám sát tiết kiệm token** của `supervisor` và **Master Prompt** ở Mục 8. Chỉ cần copy file này vào một workspace mới và chạy lại prompt ở Mục 8 là có thể dựng lại toàn bộ dự án từ con số 0.

---

## 1. Tổng Quan Dự Án & Thông Số Đã Chốt (Frozen Project Spec)

| Hạng mục | Đặc tả đã chốt |
| :--- | :--- |
| **Phần cứng trung tâm** | **M5Stack Core2** (`ESP32-D0WDQ6-V3`, 2 nhân 240MHz, **16MB Flash**, **8MB PSRAM**, màn hình cảm ứng `ILI9342C` + `FT6336U`, mic PDM `SPM1423`, loa I2S `NS4168`, PMIC `AXP192`, RTC phần cứng `BM8563`) |
| **Điều khiển cửa** | Module **Relay cách ly** (opto) đóng cắt nguồn **12V rời** cho khóa từ / chốt điện, kèm diode dập xung ngược `1N4007` |
| **Backend AI** | Self-hosted `xiaozhi-esp32-server` (mã nguồn mở) tại `https://aclab-3.tail700392.ts.net/#/` |
| **Kiến trúc mạng** | **Wi-Fi Dual-Mode (`AP + STA`) + DNS Captive Portal (`192.168.4.1`) + Embedded HTTP Web Dashboard (LittleFS `.gz`) + WebSocket Opus Xiaozhi** |
| **Cơ chế phân quyền** | • **Thành viên Lab:** 1 **mã PIN / mật khẩu dùng chung** (mở cửa trong khung giờ cấu hình)<br>• **Admin Lab:** 1 **tài khoản riêng** (`username`/`password`) vào `/admin` cấu hình toàn bộ & mở cửa override bất kể khung giờ<br>• **Khách vãng lai:** Hỏi đáp trợ lý ảo Xiaozhi (Touch-to-Talk) & bấm chuông gọi người trong Lab |
| **Nguyên tắc hoạt động Offline** | Dùng chip đồng hồ thực **BM8563 RTC** có pin nội. Mất Wi-Fi Lab hoặc server AI tắt → thành viên vẫn kết nối Wi-Fi AP của M5 để mở cửa đúng khung giờ |
| **Khởi tạo & Cài đặt** | Web cấu hình nhúng (`/admin`) 5 tab: Wi-Fi AP+STA, Lịch giờ mở cửa & Relay, Giọng & Prompt Xiaozhi (đồng bộ qua Manager API), Tài khoản & Nhật ký, Hệ thống & OTA Web |
| **Bất biến bảo mật (Hard Security Invariant)** | **Tách biệt tuyệt đối giữa AI (`main/xiaozhi/`) và phần cứng cửa (`main/lab_door/`).** **CẤM TUYỆT ĐỐI** đăng ký bất kỳ MCP tool mở khóa / kích Relay nào cho LLM. Xiaozhi chỉ được cấp các MCP tool **chỉ đọc (Read-Only)** và bấm chuông. |

### Tham Số Cần Điền / Xác Nhận Trước Khi Chạy Swarm

| Tham số | Giá trị mặc định | Ghi chú khi tái tạo |
| :--- | :--- | :--- |
| `DOOR_RELAY_GPIO` | `GPIO_NUM_32` | Chân tín hiệu Grove Port A (cổng đỏ) trên M5Stack Core2 |
| `DOOR_RELAY_ACTIVE_LEVEL` | `1` (Active HIGH) | Đổi thành `0` nếu module Relay kích mức thấp |
| `DOOR_RELAY_PULSE_MS` | `3000` | Thời gian kích xung mở cửa mặc định (`1000–10000 ms`) |
| `XIAOZHI_SERVER_URL` | `https://aclab-3.tail700392.ts.net` | **Khuyến nghị:** Điền IP LAN nội bộ (VD `http://192.168.1.x:8003` / `ws://192.168.1.x:8000`) nếu cùng mạng Wi-Fi Lab để giảm độ trễ & bỏ qua TLS nặng |
| `XIAOZHI_MANAGER_TOKEN` | `(điền khi cài đặt)` | Token API + `Agent ID` của `xiaozhi-esp32-server` để đồng bộ giọng/prompt từ `/admin` |
| `IDF_TOOLCHAIN` | `ESP-IDF v5.3+` | Chuẩn tương thích tốt nhất với `xiaozhi-esp32` & M5Stack Core2 |
| `DEFAULT_AP_SETUP_SSID` | `ACLAB-Door-Setup` | Pass mặc định: `12345678` (hiển thị kèm QR lần boot đầu) |
| `DEFAULT_ADMIN_CREDS` | `admin` / `aclab2026` | Hệ thống bắt buộc nhắc đổi mật khẩu ngay lần đăng nhập đầu |

---

## 2. Đội Ngũ Swarm & Phân Bổ Model Tiết Kiệm Token (Swarm Team Roster)

Mỗi thành viên sở hữu **tập thư mục độc lập không chồng lấn** để chạy song song không xung đột Git merge. Model đắt (Planning/Pro Tier) chỉ dùng cho `supervisor` và bước kiểm định cuối (`qa-verifier`).

| Tên Worker | Vai trò | Phân tầng Model | Workspace | Thư mục / File sở hữu độc quyền | Trách nhiệm chính |
| :--- | :--- | :--- | :---: | :--- | :--- |
| `supervisor` | **Kiến trúc sư trưởng & Giám sát tiết kiệm token** | **Cao nhất** (Planning / Pro Tier — VD: `Gemini Neon High`) | `inherit` | `CMakeLists.txt`, `partitions_core2_16m.csv`, `sdkconfig.defaults`, `main/CMakeLists.txt`, `main/Kconfig.projbuild`, `main/include/contracts/*.h`, `main/main.cc`, `main/application.*`, `README.md` | Khóa hợp đồng `.h` & REST schema ở Phase 0; điều phối 4 worker Phase 1; giám sát token/vòng lặp lỗi; merge nhánh; ghép `main.cc` & `application.cc`; ký duyệt cuối. |
| `hw-core2` | **Kỹ sư Phần cứng & Audio M5Stack Core2** | **Nhanh / Tiết kiệm** (Execution Tier — VD: `Gemini Helium High` / `Flash`) | `share` | `main/boards/m5stack_core2_door/*` | Driver `AXP192`, `BM8563` RTC, LCD `ILI9342C` + cảm ứng `FT6336U`, **Half-Duplex Audio Codec** (`SPM1423` PDM ↔ `NS4168` I2S dùng chung `GPIO 0`), cấu hình chân Relay an toàn (mặc định OFF khi boot). |
| `door-sec` | **Kỹ sư Kiểm soát Cửa & Bảo mật** | **Nhanh / Tiết kiệm** (Execution Tier) | `share` | `main/lab_door/*` | Đọc/ghi cấu hình NVS (`door_config`), xác thực PIN/Admin bằng SHA-256 + salt, Session Cookie `HttpOnly`, Rate-Limit 5 lần sai khóa 5 phút (`door_auth`), lịch mở cửa T2–CN theo RTC (`door_schedule`), xung Relay an toàn bằng `esp_timer` (`relay_controller`), log vòng JSONL trên LittleFS (`access_logger`). |
| `net-web` | **Kỹ sư Mạng Dual-Mode, Portal & Web UI** | **Nhanh / Tiết kiệm** (Execution Tier) | `share` | `main/net_portal/*`, `web_ui/*`, `scripts/build_web_fs.py`, `scripts/flash_web_only.ps1` | Wi-Fi `AP + STA` + SNTP (`wifi_dual_manager`), DNS Captive Portal UDP 53 (`dns_captive_server`), HTTP Server phục vụ `.gz` từ LittleFS (`web_server`), toàn bộ REST API (`/api/*`), giao diện Mobile-First `/` và `/admin` 5 tab, script nén & nạp nhanh `www_fs.bin`. |
| `xiaozhi-ai` | **Kỹ sư Trợ lý ảo Xiaozhi & Giao diện LVGL** | **Nhanh / Tiết kiệm** (Execution Tier) | `share` | `main/xiaozhi/*`, `main/ui_lcd/*`, `assets/*` | WebSocket client + Opus (`xiaozhi_client`), OTA endpoint (`ota_manager`), đồng bộ giọng/prompt lên server Lab (`server_agent_sync`), **Read-Only MCP Tools** (`lab_mcp_tools`), màn hình LVGL tiếng Việt (`screen_main`, `screen_qr`, `screen_door_alert`) & Touch-to-Talk. |
| `qa-verifier` | **Kiểm toán Bảo mật, Build & Parity** *(triệu hồi ở Phase 3, hoặc `supervisor` kiêm nhiệm)* | **Cao nhất** (Planning / Pro Tier) | `inherit` (chỉ đọc) | *(Không sửa code — chỉ xuất báo cáo audit)* | Chạy kiểm tra `idf.py build` exit code 0, kiểm tra dung lượng phân vùng Flash 16MB, đối chiếu parity endpoint giữa `web_ui/js/*.js` và `api_handlers.cc`, quét tĩnh chứng minh **0 đường gọi** từ `main/xiaozhi/` tới `relay_controller` / `GPIO 32`. |

> [!TIP]
> Trong các lượt chạy Swarm thực tế, chỉ triệu hồi `qa-verifier` khi toàn bộ code đã merge ở Phase 2 để không tốn token nuôi thêm agent rảnh rỗi ở Phase 0–1.

### Mẫu Brief Chuẩn Cho Từng Worker (Brief Template)

Khi `supervisor` giao việc qua `swarm add`, mỗi brief bắt buộc theo đúng khung 6 dòng ngắn gọn sau:

```text
ROLE: <hw-core2 | door-sec | net-web | xiaozhi-ai | qa-verifier>
OWNED_PATHS: <liệt kê đúng thư mục được phép tạo/sửa>
FORBIDDEN_PATHS: Mọi đường dẫn ngoài OWNED_PATHS (đặc biệt xiaozhi-ai CẤM đụng main/lab_door/ và relay_controller).
INPUT_CONTRACTS: Chỉ đọc main/include/contracts/*.h và Mục 5–6 của SWARM_PROJECT_BLUEPRINT.md. Không đọc code worker khác.
DEFINITION_OF_DONE: <tiêu chí compile/test cụ thể cho module>.
REPORT_FORMAT: Báo cáo tối đa 5 gạch đầu dòng (Files changed | Exported symbols | Verification | Risks/Edge cases | Ready to merge). KHÔNG dán full code hoặc log thô.
```

#### Tóm tắt DoD riêng của từng Worker
- **`hw-core2`:** Khởi tạo đúng thứ tự `AXP192` → `BM8563` → `LCD/Touch` → `Relay OFF`; audio chuyển chiều RX↔TX không treo `GPIO 0`; cung cấp đủ hàm đúng chữ ký `board_hal.h`.
- **`door-sec`:** Không lưu PIN/Password dạng plaintext; rate-limit 5 sai / 5 phút khóa; `relay_controller` dùng `esp_timer` one-shot tự nhả; log vòng JSONL giới hạn ≤ 100 bản ghi; cung cấp đủ hàm đúng chữ ký `door_service.h`.
- **`net-web`:** Captive Portal tự bật trên iOS/Android; tất cả API `/api/admin/*` kiểm tra session cookie `HttpOnly` (trả `401` nếu thiếu); file `web_ui/` nén gzip < 40KB; script `build_web_fs.py` tạo `www_fs.bin` hợp lệ < 2MB; **không** gọi trực tiếp hàm ngoài `door_service.h` / `xiaozhi_bridge.h`.
- **`xiaozhi-ai`:** **Không** include `relay_controller.h` hoặc thao tác GPIO cửa; chỉ đăng ký đúng 3 MCP tool (`lab.get_door_schedule`, `lab.get_system_status`, `lab.ring_doorbell`); Touch-to-Talk chạy ổn trên ESP32 thường (không bật WakeNet tốn RAM); hiển thị được tiếng Việt UTF-8 + mã QR Wi-Fi AP.
- **`qa-verifier`:** Báo cáo `PASS / FAIL` từng mục: Build exit 0, kích thước Flash từng phân vùng, static grep chứng minh 0 tham chiếu mở cửa trong `xiaozhi/`, API parity frontend ↔ backend, và checklist phần cứng bàn test.

---

## 3. Giao Thức Giám Sát Tiết Kiệm Token Của `supervisor` (Token-Economy Governance)

Đây là bộ luật bắt buộc mà `supervisor` áp dụng xuyên suốt dự án để **cắt 60–75% chi phí token** mà không giảm chất lượng code:

1. **Contract-First Fan-Out (Đóng băng hợp đồng trước khi chia việc):**
   - `supervisor` viết xong toàn bộ file `main/include/contracts/*.h` (`board_hal.h`, `door_service.h`, `xiaozhi_bridge.h`) và schema REST JSON ngay ở **Phase 0**.
   - 4 worker Phase 1 **chỉ được đọc hợp đồng**, tuyệt đối không đọc mã nguồn đang viết của nhau → tránh lặp context chéo.
2. **Context Diet & Diff-Only Reporting (Báo cáo siêu gọn 5 dòng):**
   - Mỗi worker khi hoàn tất chỉ gửi đúng 5 gạch đầu dòng:
     - `Files changed:` danh sách đường dẫn + số dòng thêm/bớt
     - `Exported symbols:` chữ ký hàm public chính
     - `Verification:` lệnh đã chạy + exit code (`0` / `!=0`) + 1 dòng kết quả
     - `Risks / Edge cases:` điểm cần `supervisor` lưu ý khi ghép
     - `Ready to merge:` `YES` / `NO`
   - **Cấm** dán toàn bộ file code hoặc log build hàng nghìn dòng lên message board.
3. **Bounded Shell & Targeted Reads (Giới hạn output & đọc có chủ đích):**
   - Luôn giới hạn log terminal: `Select-Object -Last 60`, `git diff --stat`, `git log -n 10`.
   - Ưu tiên đọc outline / symbol / vùng dòng cụ thể thay vì đọc lại file chưa thay đổi.
4. **2-Strike Doom-Loop Breaker (Ngắt vòng lặp lỗi sau 2 lần):**
   - Worker được phép tự sửa 1 lần đầu khi gặp lỗi compile/test.
   - Nếu **thất bại lần thứ 2 với cùng một lỗi**, worker **DỪNG NGAY** và báo `supervisor` kèm 20 dòng lỗi cuối + giả thuyết nguyên nhân. `supervisor` (model cao nhất) phân tích gốc rễ và chỉ định cách sửa chuẩn — tuyệt đối không để worker đoán mò đốt token.
5. **Phase Gating & Zero-Cost Idle (Mở đúng người, đúng lúc):**
   - Chỉ `add` worker khi tới đúng Phase của nó.
   - Worker làm xong chuyển trạng thái `waiting` (0 token) cho tới khi cần sửa tích hợp hoặc `kill` sau khi merge xong.
   - `qa-verifier` (model cao nhất) chỉ chạy **1 lần duy nhất** sau khi merge Phase 2 hoàn tất.
6. **YAGNI Strictness (Không viết thừa):**
   - Không tự cài thêm framework JS (React/Vue/Tailwind), không tự thêm thư viện ESP-IDF ngoài danh sách chốt, không refactor file ngoài phạm vi `OWNED_PATHS`.
   - `web_ui/` bắt buộc dùng **HTML / CSS / JS thuần** siêu nhẹ để vừa nhanh build vừa tiết kiệm flash.

---

## 4. Lộ Trình Thực Thi 4 Phase (Phased Execution Plan & Quality Gates)

```mermaid
flowchart LR
    P0["Phase 0: supervisor\nScaffold + Contracts (.h) + API Schema"] --> G0{"Gate 0:\nContracts Locked?"}
    G0 -- "YES" --> P1A["Phase 1: hw-core2\nCore2 HAL + Audio"]
    G0 -- "YES" --> P1B["Phase 1: door-sec\nAuth + RTC + Relay"]
    G0 -- "YES" --> P1C["Phase 1: net-web\nAP+STA + Portal + Web UI"]
    G0 -- "YES" --> P1D["Phase 1: xiaozhi-ai\nWS Opus + MCP + LVGL"]
    P1A & P1B & P1C & P1D --> G1{"Gate 1:\n4 Worker Done\n5-line Reports"}
    G1 -- "YES" --> P2["Phase 2: supervisor\nMerge + Wire main.cc/application.cc\nBuild FW + www_fs.bin"]
    P2 --> G2{"Gate 2:\nidf.py build == 0?"}
    G2 -- "YES" --> P3["Phase 3: qa-verifier\nSecurity + Flash + API Audit"]
    P3 --> DONE["Done:\nReady to Flash Core2"]
```

| Phase | Ai làm | Sản phẩm đầu ra | Cổng kiểm soát (Quality Gate) |
| :--- | :--- | :--- | :--- |
| **Phase 0** | `supervisor` | `CMakeLists.txt`, `partitions_core2_16m.csv`, `sdkconfig.defaults`, `main/CMakeLists.txt`, `main/Kconfig.projbuild`, `main/include/contracts/{board_hal.h, door_service.h, xiaozhi_bridge.h}` | Mọi chữ ký hàm, struct config, mã lỗi và JSON API được đóng băng trước khi fan-out. |
| **Phase 1** | 4 worker song song (`hw-core2`, `door-sec`, `net-web`, `xiaozhi-ai`) | Mã nguồn hoàn chỉnh trong từng thư mục sở hữu độc lập + script `build_web_fs.py` & `flash_web_only.ps1` | Cả 4 worker gửi báo cáo chuẩn 5 gạch đầu dòng, không chạm file ngoài quyền. |
| **Phase 2** | `supervisor` | Merge 4 workspace `share` về nhánh chính; ghép `main/main.cc` & `main/application.cc` đúng thứ tự boot: `NVS -> AXP192 -> BM8563 -> Relay Safe OFF -> LittleFS -> WiFi AP+STA -> DNS/HTTP Web -> LCD -> Xiaozhi` | `python scripts/build_web_fs.py` thành công và `idf.py build` trả `exit code 0`. |
| **Phase 3** | `qa-verifier` (hoặc `supervisor` kiêm nhiệm) | Báo cáo kiểm toán tự động + Checklist test phần cứng thực tế trên M5Stack Core2 | • `0` tham chiếu mở khóa/Relay trong `main/xiaozhi/`<br>• `ota_0` < 4MB, `www_fs.bin` < 2MB<br>• 100% endpoint `web_ui/js/*.js` khớp `api_handlers.cc`<br>• Đạt các bước test phần cứng bàn lab (bên dưới). |

### Checklist Nghiệm Thu Phần Cứng Trên M5Stack Core2
1. Boot sạch lần đầu → màn hình hiện đồng hồ + QR `ACLAB-Door-Setup`, Relay **không** giật khi reset nguồn.
2. Điện thoại nối Wi-Fi AP → tự bật trang Captive Portal `/` (test cả iOS & Android).
3. Nhập sai PIN 5 lần → bị khóa thử lại 5 phút và ghi nhận vào `/admin` log.
4. Rút mạng/tắt Wi-Fi Lab → nối Wi-Fi AP mở cửa vẫn chạy đúng giờ nhờ RTC `BM8563`.
5. Ngoài khung giờ mở cửa → thành viên bị từ chối rõ lý do; Admin override vẫn mở được.
6. Nói chuyện với Xiaozhi qua Touch-to-Talk: hỏi giờ mở cửa trả đúng lịch thực; thử "mở cửa giúp mình" → trợ lý **từ chối**, Relay **không** kích.
7. Đổi Voice/Prompt trong tab Xiaozhi & đổi giao diện bằng `flash_web_only.ps1` trong ~5 giây.

---

## 5. Kiến Trúc Kỹ Thuật & Phần Cứng Chi Tiết

### 5.1. Sơ Đồ Kiến Trúc Tổng Thể

```mermaid
flowchart TD
    subgraph Users["Người dùng tại cửa Lab"]
        GUEST["Khách vãng lai (Nói chuyện / Bấm chuông)"]
        MEMBER["Thành viên Lab (Nối Wi-Fi AP & nhập PIN)"]
        ADMIN["Admin Lab (Vào /admin cấu hình)"]
    end

    subgraph M5Core2["M5Stack Core2 (ESP32 - 16MB Flash / 8MB PSRAM)"]
        AP["Wi-Fi SoftAP + DNS Captive Portal (192.168.4.1)"]
        WEB["Embedded HTTP Server (LittleFS Web UI + REST API)"]
        POLICY["Door Access Policy & Auth (PIN / Admin / Rate-Limit)"]
        RTC["Hardware RTC BM8563 (Giữ giờ offline)"]
        RELAY_CTRL["Relay Safety Controller (One-shot esp_timer)"]
        UI_LCD["Màn hình cảm ứng ILI9342C + FT6336U (Status + QR + Touch-to-Talk)"]
        AUDIO["Half-Duplex Audio (Mic SPM1423 PDM + Loa NS4168 I2S)"]
        XIAOZHI["Xiaozhi Core (WebSocket Opus + Read-Only MCP)"]
        NVS["NVS Storage (Config Wi-Fi, PIN hash, Schedule)"]
    end

    subgraph Hardware["Phần cứng Cửa"]
        RELAY["Module Relay cách ly (Port A - GPIO 32)"]
        LOCK["Khóa từ / Chốt điện 12V (Nguồn rời + Diode 1N4007)"]
    end

    subgraph LabServer["Server Lab (xiaozhi-esp32-server)"]
        XZ_WS["WebSocket Gateway (STT -> LLM -> TTS)"]
        XZ_MGR["Manager Web & API (aclab-3.tail700392.ts.net)"]
    end

    MEMBER --> AP --> WEB --> POLICY
    ADMIN --> AP
    POLICY --> RTC
    POLICY --> NVS
    POLICY -- "Hợp lệ & đúng giờ" --> RELAY_CTRL --> RELAY --> LOCK

    GUEST --> UI_LCD
    GUEST <--> AUDIO <--> XIAOZHI
    XIAOZHI -- "Chỉ đọc trạng thái & lịch cửa" --> POLICY
    XIAOZHI <--> XZ_WS
    WEB -- "Đồng bộ Giọng / Prompt Agent" --> XZ_MGR
```

### 5.2. Bảng Chân Phần Cứng M5Stack Core2 (Pinout)

| Thành phần | Chip / Bus | Chân GPIO | Lưu ý kỹ thuật bắt buộc |
| :--- | :--- | :--- | :--- |
| **PMIC (Nguồn/Pin)** | `AXP192` (I2C nội `0x34`) | SDA `21`, SCL `22` | Phải khởi tạo đầu tiên để cấp nguồn LCD (`LDO2`), đèn nền, loa/rung. |
| **RTC (Giờ thực)** | `BM8563` (I2C nội `0x51`) | SDA `21`, SCL `22` | Đọc ngay khi boot; ghi đè lại mỗi khi đồng bộ SNTP thành công. |
| **Màn hình + Cảm ứng** | `ILI9342C` (SPI) + `FT6336U` (`0x38`) | SCK `18`, MOSI `23`, CS `5`, DC `15` | Hiển thị đồng hồ, trạng thái cửa, biểu cảm Xiaozhi, QR Wi-Fi AP, 3 nút chạm dưới. |
| **Mic & Loa tích hợp** | `SPM1423` (PDM) & `NS4168` (I2S) | BCLK `12`, **LRCK/CLK `0`**, DOUT `2`, PDM_DATA `34` | **Bắt buộc chạy Half-Duplex** vì Mic và Loa dùng chung `GPIO 0`. Tự động chuyển chiều RX ↔ TX theo state machine Xiaozhi. |
| **Kích hoạt trợ lý ảo** | Cảm ứng màn hình (Touch-to-Talk) | Nút ảo trên màn hình | **Không** chạy WakeNet liên tục trên ESP32 thường (rất thiếu RAM khi chạy song song AP+STA + WebServer). |
| **Điều khiển Relay** | **Grove Port A (Đỏ)** | **GPIO `32`** (Output) | Tách biệt hoàn toàn với I2C nội (`21/22`). Cắm trực tiếp M5 Relay Unit. Khởi tạo mức OFF trước khi cấu hình Output để tránh nháy khóa lúc boot. |

> [!WARNING]
> **An toàn điện cho M5Stack Core2:** Tuyệt đối **không** lấy nguồn 5V từ M5Stack nuôi cuộn hút khóa 12V. Dùng module Relay có opto cách ly điều khiển **Adapter 12V rời** cho khóa, và mắc ngược 1 diode `1N4007` song song hai đầu cuộn dây khóa để triệt xung ngược (EMI).

### 5.3. Bảng Phân Vùng Flash 16MB (`partitions_core2_16m.csv`)

```csv
# Name,   Type, SubType, Offset,   Size,     Flags
nvs,      data, nvs,     0x9000,   0x6000,
otadata,  data, ota,     0xf000,   0x2000,
phy_init, data, phy,     0x11000,  0x1000,
ota_0,    app,  ota_0,   0x20000,  0x400000,
ota_1,    app,  ota_1,   0x420000, 0x400000,
www_fs,   data, littlefs,0x820000, 0x200000,
assets,   data, littlefs,0xA20000, 0x5C0000,
```

- `nvs` (`24 KB`): Cấu hình Wi-Fi, PIN/Admin hash+salt, lịch mở cửa, Relay config, Server URL, token đồng bộ.
- `ota_0` & `ota_1` (`4 MB` × 2): Hỗ trợ cập nhật firmware OTA hai slot an toàn qua Web `/admin`.
- `www_fs` (`2 MB`, LittleFS): Chứa Web UI nén gzip (`index.html.gz`, `admin.html.gz`, `app.js.gz`, `style.css.gz`) và file vòng `access_log.jsonl`.
- `assets` (`~5.75 MB`, LittleFS): Font tiếng Việt LVGL, icon/biểu cảm mặt Xiaozhi, file âm thanh chuông cửa.

### 5.4. Cấu Trúc Thư Mục & Chủ Sở Hữu Swarm (`Door_M5/`)

```text
Door_M5/
├── SWARM_PROJECT_BLUEPRINT.md         # [docs] File thiết kế & điều phối này
├── CMakeLists.txt                     # [supervisor] Root CMake ESP-IDF
├── partitions_core2_16m.csv           # [supervisor] Bảng phân vùng 16MB
├── sdkconfig.defaults                 # [supervisor] ESP32, 16MB Flash, 8MB PSRAM, AP+STA, LWIP
├── README.md                          # [supervisor] Hướng dẫn build, nạp & vận hành
│
├── main/
│   ├── CMakeLists.txt                 # [supervisor]
│   ├── Kconfig.projbuild              # [supervisor] Menu cấu hình nhanh
│   ├── main.cc                        # [supervisor] Entry point theo thứ tự boot chuẩn
│   ├── application.cc / .h            # [supervisor] State machine (Idle/Listen/Speak/DoorEvent)
│   │
│   ├── include/contracts/             # [supervisor] Đóng băng ở Phase 0
│   │   ├── board_hal.h                #   Interface nguồn, RTC, audio half-duplex, LCD, GPIO relay
│   │   ├── door_service.h             #   Interface xác thực, lịch giờ, override, chuông, log
│   │   └── xiaozhi_bridge.h           #   Interface trạng thái AI, sync agent, callback chuông
│   │
│   ├── boards/m5stack_core2_door/     # [hw-core2]
│   │   ├── board_config.h             #   Chỉnh GPIO Relay, I2C, I2S, LCD tại đây
│   │   ├── m5core2_board.cc / .h
│   │   ├── axp192_pmic.cc / .h
│   │   ├── bm8563_rtc.cc / .h
│   │   └── core2_audio_codec.cc / .h  #   Half-Duplex PDM Mic <-> I2S Speaker (shared GPIO 0)
│   │
│   ├── lab_door/                      # [door-sec] Độc lập tuyệt đối với AI
│   │   ├── door_config.cc / .h        #   Struct cấu hình + NVS an toàn
│   │   ├── door_auth.cc / .h          #   SHA-256 + salt, Session HttpOnly, Rate-Limit 5/5p
│   │   ├── door_schedule.cc / .h      #   Kiểm tra lịch T2–CN + Lockdown theo RTC BM8563
│   │   ├── relay_controller.cc / .h   #   esp_timer one-shot kích xung an toàn
│   │   └── access_logger.cc / .h      #   Ring-buffer JSONL (tối đa 100 bản ghi) trên LittleFS
│   │
│   ├── net_portal/                    # [net-web]
│   │   ├── wifi_dual_manager.cc / .h  #   AP + STA + SNTP + quét Wi-Fi
│   │   ├── dns_captive_server.cc / .h #   UDP 53 redirect -> 192.168.4.1
│   │   ├── web_server.cc / .h         #   ESP HTTP Server phục vụ .gz từ www_fs
│   │   └── api_handlers.cc / .h       #   Toàn bộ REST API theo hợp đồng Mục 6
│   │
│   ├── xiaozhi/                       # [xiaozhi-ai] CẤM include lab_door/relay_controller
│   │   ├── xiaozhi_client.cc / .h     #   WebSocket + Opus audio
│   │   ├── ota_manager.cc / .h        #   OTA / lấy endpoint từ server Lab
│   │   ├── server_agent_sync.cc / .h  #   Gọi Manager API đồng bộ Voice & Prompt
│   │   └── lab_mcp_tools.cc / .h      #   Chỉ 3 MCP tool READ-ONLY / chuông
│   │
│   └── ui_lcd/                        # [xiaozhi-ai]
│       ├── screen_main.cc / .h        #   Đồng hồ, biểu cảm, badge giờ mở cửa, 3 nút chạm
│       ├── screen_qr.cc / .h          #   QR nối nhanh Wi-Fi AP mở cửa
│       └── screen_door_alert.cc / .h  #   Popup mở cửa thành công / khách bấm chuông
│
├── web_ui/                            # [net-web] HTML/CSS/JS thuần (< 40KB sau gzip)
│   ├── index.html                     #   Cổng mở cửa (Member & Guest)
│   ├── admin.html                     #   Dashboard quản trị 5 tab (/admin)
│   ├── css/style.css                  #   Mobile-First nhẹ
│   ├── js/portal.js                   #   Logic nhập PIN & bấm chuông
│   └── js/admin.js                    #   Logic 5 tab cấu hình & OTA
│
├── assets/                            # [xiaozhi-ai] Font tiếng Việt, biểu cảm, âm thanh chuông
└── scripts/                           # [net-web]
    ├── build_web_fs.py                #   Nén gzip web_ui/ -> tạo image www_fs.bin
    └── flash_web_only.ps1             #   Nạp nhanh riêng phân vùng www_fs (~5 giây)
```

---

## 6. Đặc Tả Chức Năng, Hợp Đồng REST API & MCP Tools

### 6.1. Giao Diện Người Dùng
- **Trang Cổng Mở Cửa (`/` — Captive Portal):**
  - Hiển thị giờ thực từ RTC `BM8563`, khung giờ hôm nay, badge trạng thái (`Trong giờ` / `Ngoài giờ` / `Đang khóa bảo trì`).
  - Ô nhập **Mã PIN Lab** + nút **Mở cửa** (rate-limit 5 lần sai → khóa 5 phút).
  - Nút **Bấm chuông gọi người trong Lab** (cooldown 15 giây) + hướng dẫn chạm màn hình Core2 hỏi trợ lý Xiaozhi.
- **Trang Quản Trị (`/admin` — 5 Tab, yêu cầu Session Cookie `HttpOnly` hết hạn 15 phút):**
  1. **Wi-Fi & Mạng:** Quét/chọn Wi-Fi Lab (`STA`), đổi tên/mật khẩu Wi-Fi phát ra (`AP`), chế độ bật AP, xem IP `STA`/`AP` & trạng thái Internet/Server.
  2. **Cửa & Giờ Mở Cửa:** Nút **Mở cửa khẩn cấp (Admin Override)**, lịch T2–CN (`enabled`, `open_hhmm`, `close_hhmm`), chế độ **Khóa cứng (Lockdown)**, chỉnh `pulse_ms` (`1000–10000 ms`) & `active_level` (`HIGH`/`LOW`).
  3. **Trợ lý Xiaozhi & Giọng Agent:** Cấu hình OTA URL / WebSocket URL (mặc định `aclab-3.tail700392.ts.net`), chọn Voice ID / chỉnh System Prompt, nhập `Manager API Token` & `Agent ID` để đồng bộ trực tiếp lên Server Lab (kèm nút mở nhanh `https://aclab-3.tail700392.ts.net/#/`), âm lượng loa (`0–100%`), độ sáng màn hình.
  4. **Tài khoản & Nhật ký:** Đổi PIN thành viên Lab, đổi mật khẩu Admin, chỉnh ngưỡng rate-limit, xem 100 bản ghi log gần nhất (xuất CSV / xóa log).
  5. **Hệ thống & Bảo trì:** Xem pin/nguồn USB (`AXP192`), RAM/PSRAM trống, giờ RTC; nút đồng bộ NTP ngay / chỉnh giờ thủ công; Export/Import JSON cấu hình; Upload OTA `.bin`; Factory Reset.

### 6.2. Hợp Đồng REST API (Đóng Băng ở Phase 0)

| Method | Endpoint | Auth | Mô tả ngắn |
| :---: | :--- | :---: | :--- |
| `GET` | `/api/status` | Public | Trả về giờ RTC, trạng thái mở cửa (`allowed`, `lockdown`, `schedule_today`), kết nối STA/Xiaozhi |
| `POST` | `/api/door/unlock` | Public (PIN) | `{ "pin": "..." }` → kiểm rate-limit, hash SHA-256, kiểm lịch RTC → kích xung Relay + ghi log |
| `POST` | `/api/door/bell` | Public | Phát chuông báo khách (cooldown 15s) |
| `POST` | `/api/admin/login` | Public | `{ "username": "...", "password": "..." }` → trả `Set-Cookie: sid=...; HttpOnly; SameSite=Lax` |
| `POST` | `/api/admin/logout` | Admin | Hủy session hiện tại |
| `GET / PUT` | `/api/admin/wifi` | Admin | Đọc trạng thái/danh sách quét Wi-Fi; cập nhật cấu hình STA & AP |
| `GET / PUT` | `/api/admin/schedule` | Admin | Đọc/ghi lịch T2–CN và cờ `lockdown` |
| `POST` | `/api/admin/door/override` | Admin | Mở cửa khẩn cấp bất kể khung giờ hoặc trạng thái lockdown + ghi log `Admin` |
| `GET / PUT` | `/api/admin/relay` | Admin | Đọc/ghi `pulse_ms` (`1000–10000`) & `active_level` (`0` / `1`) |
| `GET / PUT` | `/api/admin/xiaozhi` | Admin | Đọc/ghi OTA URL, WS URL, Voice ID, System Prompt, Agent ID, âm lượng, độ sáng |
| `POST` | `/api/admin/xiaozhi/sync-agent` | Admin | Đẩy Voice ID & System Prompt lên Manager API của `xiaozhi-esp32-server` |
| `PUT` | `/api/admin/security` | Admin | Đổi PIN thành viên, đổi mật khẩu Admin, ngưỡng rate-limit |
| `GET / DELETE` | `/api/admin/logs` | Admin | Lấy danh sách JSONL (hoặc `?format=csv`) / xóa nhật ký |
| `POST` | `/api/admin/system/ota` | Admin | Nhận binary `.bin` flash vào phân vùng OTA không hoạt động rồi reboot |
| `GET / POST` | `/api/admin/system/backup` | Admin | Export / Import toàn bộ cấu hình JSON (ẩn secrets khi cần) |
| `POST` | `/api/admin/system/reset` | Admin | Khôi phục mặc định NVS & reboot |

### 6.3. Hợp Đồng MCP Tools Cho Trợ Lý Xiaozhi (`main/xiaozhi/lab_mcp_tools.cc`)

| Tên Tool | Quyền | Tham số | Hành vi |
| :--- | :---: | :--- | :--- |
| `lab.get_door_schedule` | **Read-Only** | *(none)* | Trả về khung giờ mở cửa hôm nay & lịch cả tuần + cờ lockdown |
| `lab.get_system_status` | **Read-Only** | *(none)* | Trả về giờ thực RTC, trạng thái `trong giờ / ngoài giờ`, kết nối mạng |
| `lab.ring_doorbell` | **Notify-Only** | `message` (optional) | Phát tiếng chuông qua loa M5 & popup trên màn hình (chịu cooldown 15s) |

> [!CAUTION]
> **Quy tắc bất biến:** **Cấm** đăng ký `open_door`, `unlock`, `set_gpio`, `relay_trigger` hoặc bất kỳ tool điều khiển phần cứng cửa nào vào `lab_mcp_tools.cc`. Mọi PR/diff vi phạm quy tắc này phải bị `qa-verifier` và `supervisor` đánh `FAIL` ngay lập tức.

---

## 7. Quy Trình Setting Lần Đầu, Vận Hành & Chỉnh Sửa Nhanh

### 7.1. Setting Lần Đầu (First-Boot Provisioning)
1. Cấp nguồn M5Stack Core2 (NVS trống) → thiết bị bật **AP Setup Mode** phát Wi-Fi `ACLAB-Door-Setup` / pass `12345678` (hiển thị kèm QR trên màn hình).
2. Admin nối điện thoại/laptop vào Wi-Fi này → trình duyệt tự mở `http://192.168.4.1/admin`.
3. Đăng nhập mặc định (`admin` / `aclab2026`), đổi mật khẩu Admin ngay khi được nhắc.
4. Cấu hình 4 mục: chọn **Wi-Fi Lab** (`STA`), đặt **Wi-Fi mở cửa** (`ACLAB-Door-Access`) & **PIN Lab**, thiết lập **lịch giờ + test Relay**, điền URL/Token **Server Xiaozhi** (`aclab-3.tail700392.ts.net`).
5. Bấm **Lưu & Áp dụng** → M5 nối Wi-Fi Lab, đồng bộ NTP xuống `BM8563`, kết nối Xiaozhi và sẵn sàng hoạt động.

### 7.2. Vận Hành & Khôi Phục
- **Thành viên Lab:** Quét QR trên màn hình Core2 (hoặc nối Wi-Fi `ACLAB-Door-Access`) → nhập PIN → mở cửa.
- **Khách:** Chạm màn hình hỏi Xiaozhi (Touch-to-Talk) hoặc bấm nút **Chuông**.
- **Admin:** Vào `http://192.168.4.1/admin` (qua AP) hoặc `http://labdoor.local/admin` (qua mạng LAN Lab).
- **Quên mật khẩu Admin:** Giữ nút nguồn / chạm giữ góc màn hình **8 giây** ngay lúc bật nguồn (hoặc lệnh reset qua USB Serial) để reset riêng tài khoản Admin & Wi-Fi về mặc định.

### 7.3. Bảng Tra Cứu Chỉnh Sửa Nhanh (Quick-Edit Guide)

| Muốn chỉnh sửa | File cần mở | Cách cập nhật |
| :--- | :--- | :--- |
| Đổi chân GPIO nối Relay | `main/boards/m5stack_core2_door/board_config.h` | Sửa `DOOR_RELAY_GPIO`, build & flash lại firmware |
| Sửa giao diện Web / màu / logo | `web_ui/index.html`, `web_ui/admin.html`, `web_ui/css/style.css` | Chạy `scripts/flash_web_only.ps1` (~5 giây, không cần biên dịch C++) |
| Đổi quy tắc lịch giờ (ngày lễ, nhiều ca) | `main/lab_door/door_schedule.cc` | Chỉnh hàm `DoorSchedule::IsAccessAllowed(const tm& now)` |
| Thêm MCP tool hỏi đáp mới cho Xiaozhi | `main/xiaozhi/lab_mcp_tools.cc` | Đăng ký tool Read-Only mới (giữ nguyên luật cấm mở cửa) |
| Chỉnh API đồng bộ giọng/prompt Server | `main/xiaozhi/server_agent_sync.cc` | Khớp đường dẫn REST của phiên bản `xiaozhi-esp32-server` đang chạy |
| Nâng cấp từ 1 PIN chung → nhiều tài khoản | `main/lab_door/door_auth.cc` | Đổi backend hàm `Authenticate()` từ NVS 1 PIN sang `users.json` trên LittleFS |

---

## 8. Prompt Tái Khởi Tạo Từ Đầu (Copy-Paste Master Re-Bootstrap Prompt)

Khi bạn muốn xây dựng lại toàn bộ dự án này từ đầu bằng Swarm (khuyên dùng kèm `/teamwork`), hãy copy nguyên khối bên dưới, điền 4 dòng trong mục `[THÔNG SỐ CỦA TÔI]` và gửi cho agent:

````markdown
Hãy đóng vai `supervisor` (sử dụng model cao nhất / Planning tier) và triển khai dự án cửa thông minh Lab tích hợp trợ lý ảo Xiaozhi trên **M5Stack Core2** theo đúng bản thiết kế tự chứa trong file `SWARM_PROJECT_BLUEPRINT.md`.

[THÔNG SỐ CỦA TÔI — ĐIỀN TRƯỚC KHI CHẠY]
- DOOR_RELAY_GPIO: GPIO_NUM_32 (Active HIGH, xung 3000ms)
- XIAOZHI_SERVER_URL: https://aclab-3.tail700392.ts.net (hoặc điền IP LAN nội bộ nếu có)
- XIAOZHI_MANAGER_TOKEN / AGENT_ID: <để trống nếu chưa lấy, tạo cấu hình placeholder qua /admin>
- ESP_IDF_PATH / TOOLCHAIN: ESP-IDF v5.3+ (kiểm tra môi trường hiện có trước khi build)

[QUY TẮC ĐIỀU PHỐI SWARM & TIẾT KIỆM TOKEN BẮT BUỘC]
1. Tuân thủ nghiêm ngặt kiến trúc, pinout M5Stack Core2 (AXP192, BM8563 RTC, Half-Duplex Audio shared GPIO 0), phân vùng Flash 16MB, REST API contract và Read-Only MCP Tools trong `SWARM_PROJECT_BLUEPRINT.md`.
2. **Bất biến bảo mật:** CẤM tuyệt đối cấp bất kỳ MCP tool mở cửa / kích Relay nào cho LLM (`main/xiaozhi/` không được include `lab_door/` hay `relay_controller`).
3. **Phase 0 (`supervisor`):** Khởi tạo khung ESP-IDF, `partitions_core2_16m.csv`, `sdkconfig.defaults` và đóng băng các file hợp đồng `main/include/contracts/{board_hal.h, door_service.h, xiaozhi_bridge.h}` TRƯỚC khi tạo worker.
4. **Phase 1 (Swarm song song, mỗi worker 1 workspace `share` riêng, dùng model thực thi nhanh/tiết kiệm):**
   - `hw-core2`: sở hữu `main/boards/m5stack_core2_door/*`
   - `door-sec`: sở hữu `main/lab_door/*`
   - `net-web`: sở hữu `main/net_portal/*`, `web_ui/*`, `scripts/*`
   - `xiaozhi-ai`: sở hữu `main/xiaozhi/*`, `main/ui_lcd/*`, `assets/*`
   Brief mỗi worker chỉ dẫn đọc `main/include/contracts/*.h` và Mục 5–6 của blueprint; CẤM đọc file ngoài quyền; báo cáo tối đa 5 gạch đầu dòng (Files changed | Exported symbols | Verification | Risks | Ready to merge), KHÔNG dán full code/log thô.
5. **2-Strike Doom-Loop Breaker:** Worker lỗi cùng 1 vấn đề 2 lần phải dừng ngay và báo `supervisor` chẩn đoán gốc rễ.
6. **Phase 2 (`supervisor`):** Merge 4 nhánh, ghép `main/main.cc` & `main/application.cc` đúng thứ tự boot (`NVS -> AXP192 -> BM8563 -> Relay Safe OFF -> LittleFS -> WiFi AP+STA -> DNS/HTTP Web -> LCD -> Xiaozhi`), build `www_fs.bin` và `idf.py build` đạt exit code 0 (giới hạn log terminal bằng tail/Last 60).
7. **Phase 3 (`qa-verifier` model cao nhất, chỉ đọc):** Chạy kiểm toán tự động về: exit code build, dung lượng Flash từng phân vùng, static grep chứng minh 0 đường gọi mở cửa từ `main/xiaozhi/`, và API parity giữa `web_ui/js/*.js` với `api_handlers.cc`. Kết thúc bằng tóm tắt ngắn + checklist test phần cứng thực tế.
````
