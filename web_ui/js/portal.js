(function () {
  const $ = (id) => document.getElementById(id);
  const XZ_STATES = ["Rảnh", "Đang nghe", "Đang nói", "Lỗi"];

  function fmtHhmm(v) {
    const h = String(Math.floor(v / 100)).padStart(2, "0");
    const m = String(v % 100).padStart(2, "0");
    return h + ":" + m;
  }

  function showMsg(id, ok, text) {
    const el = $(id);
    el.className = "msg show " + (ok ? "ok" : "err");
    el.textContent = text;
  }

  async function refreshStatus() {
    try {
      const r = await fetch("/api/status");
      if (!r.ok) return;
      const d = await r.json();

      $("rtc-clock").textContent = d.rtc_iso ? d.rtc_iso.replace("T", " ") : "--";

      const badge = $("door-badge");
      if (d.lockdown) {
        badge.className = "badge b-err";
        badge.textContent = "KHÓA KHẨN CẤP";
      } else if (!d.pin_configured) {
        badge.className = "badge b-warn";
        badge.textContent = "CHƯA CÀI PIN";
      } else if (d.latched_open) {
        badge.className = "badge b-info";
        badge.textContent = "ĐANG GIỮ MỞ";
      } else if (d.allowed) {
        badge.className = "badge b-ok";
        badge.textContent = "ĐANG MỞ CỬA";
      } else {
        badge.className = "badge b-err";
        badge.textContent = "NGOÀI GIỜ";
      }
      if ($("lock-pin-btn")) {
        $("lock-pin-btn").classList.toggle("hide", !d.latched_open);
      }

      const t = d.schedule_today;
      $("today-hours").textContent = t && t.enabled
        ? fmtHhmm(t.open_hhmm) + " – " + fmtHhmm(t.close_hhmm)
        : "Đóng cửa cả ngày";

      const xzTxt = XZ_STATES[d.xiaozhi_state] || "Rảnh";
      $("xz-status").textContent = (d.xiaozhi_connected ? "Trực tuyến" : "Ngoại tuyến") + " (" + xzTxt + ")";
      $("net-status").textContent = d.sta_connected ? ("STA: " + d.sta_ip) : ("AP: " + (d.ap_ip || "192.168.4.1"));

      const fc = d.face_cam || {};
      $("cam-status").textContent = (fc.online ? "Sẵn sàng" : "Mất kết nối") + " (" + (fc.enrolled_count || 0) + " mặt)";

      if (d.rate_lock_remaining_sec > 0) {
        showMsg("pin-msg", false, "Tạm khóa PIN còn " + d.rate_lock_remaining_sec + " giây.");
      }
    } catch (_) {}
  }

  async function submitPinAction(action) {
    const pin = $("pin-input").value.trim();
    if (!pin) {
      showMsg("pin-msg", false, "Vui lòng nhập mã PIN.");
      return;
    }
    $("pin-btn").disabled = true;
    if ($("lock-pin-btn")) $("lock-pin-btn").disabled = true;
    try {
      const payload = action === "lock" ? { pin, action: "lock" } : { pin };
      const r = await fetch("/api/door/unlock", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(payload)
      });
      const d = await r.json().catch(() => ({}));
      if (r.ok && d.ok) {
        showMsg("pin-msg", true, action === "lock"
          ? "Đã khóa cửa lại!"
          : (d.latched_open ? "Đã mở cửa (giữ mở tới hết giờ)!" : "Mở cửa thành công!"));
        $("pin-input").value = "";
      } else if (d.error === "pin_not_configured") {
        showMsg("pin-msg", false, "Chưa cấu hình mã PIN. Vui lòng liên hệ Quản trị viên.");
      } else if (r.status === 429) {
        showMsg("pin-msg", false, "Nhập sai quá nhiều lần. Khóa trong " + (d.lockout_sec || 300) + " giây.");
      } else {
        showMsg("pin-msg", false, d.message || "Không thể thực hiện.");
      }
      refreshStatus();
    } catch (_) {
      showMsg("pin-msg", false, "Lỗi kết nối thiết bị.");
    } finally {
      $("pin-btn").disabled = false;
      if ($("lock-pin-btn")) $("lock-pin-btn").disabled = false;
    }
  }

  $("pin-form").addEventListener("submit", (e) => {
    e.preventDefault();
    submitPinAction("unlock");
  });
  if ($("lock-pin-btn")) {
    $("lock-pin-btn").addEventListener("click", () => submitPinAction("lock"));
  }

  $("bell-btn").addEventListener("click", async () => {
    $("bell-btn").disabled = true;
    try {
      const r = await fetch("/api/door/bell", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ message: $("bell-note").value.trim() })
      });
      const d = await r.json().catch(() => ({}));
      if (r.ok && d.ok) {
        showMsg("bell-msg", true, "Đã rung chuông cửa!");
        $("bell-note").value = "";
      } else {
        showMsg("bell-msg", false, d.message || "Vui lòng đợi 15 giây trước khi bấm lại.");
      }
    } catch (_) {
      showMsg("bell-msg", false, "Lỗi kết nối.");
    } finally {
      $("bell-btn").disabled = false;
    }
  });

  refreshStatus();
  setInterval(refreshStatus, 5000);
})();
