(function () {
  const $ = (id) => document.getElementById(id);
  const DAYS = ["T2", "T3", "T4", "T5", "T6", "T7", "CN"];
  const esc = (s) => String(s ?? "").replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));

  function msg(id, ok, text) {
    const el = $(id);
    el.className = "msg show " + (ok ? "ok" : "err");
    el.textContent = text;
  }

  async function api(url, opt) {
    const r = await fetch(url, opt);
    if (r.status === 401 && url !== "/api/admin/login") {
      showLogin();
      throw new Error("401");
    }
    const ct = r.headers.get("Content-Type") || "";
    const data = ct.includes("json") ? await r.json().catch(() => ({})) : await r.text();
    if (!r.ok) throw new Error((data && data.message) || (data && data.error) || ("HTTP " + r.status));
    return data;
  }

  let hubTimer = null;

  function showLogin() {
    if (hubTimer) { clearInterval(hubTimer); hubTimer = null; }
    $("login-box").classList.remove("hide");
    $("dash-box").classList.add("hide");
    $("logout-btn").classList.add("hide");
  }

  function showDash(mustChange) {
    $("login-box").classList.add("hide");
    $("dash-box").classList.remove("hide");
    $("logout-btn").classList.remove("hide");
    $("pw-warn").classList.toggle("show", !!mustChange);
    loadAll();
    if (!hubTimer) hubTimer = setInterval(refreshHubStatus, 5000);
  }

  function hhmmToTime(v) {
    return String(Math.floor(v / 100)).padStart(2, "0") + ":" + String(v % 100).padStart(2, "0");
  }
  function timeToHhmm(s) {
    const p = (s || "00:00").split(":");
    return (parseInt(p[0], 10) || 0) * 100 + (parseInt(p[1], 10) || 0);
  }

  // Tabs
  document.querySelectorAll(".tab").forEach((b) => {
    b.addEventListener("click", () => {
      document.querySelectorAll(".tab,.pane").forEach((el) => el.classList.remove("active"));
      b.classList.add("active");
      $(b.dataset.tab).classList.add("active");
    });
  });

  // Auth
  $("login-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    try {
      const d = await api("/api/admin/login", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ username: $("lg-user").value.trim(), password: $("lg-pass").value })
      });
      $("lg-pass").value = "";
      showDash(d.must_change_password);
    } catch (err) {
      msg("lg-msg", false, err.message);
    }
  });

  $("logout-btn").addEventListener("click", async () => {
    await api("/api/admin/logout", { method: "POST" }).catch(() => {});
    showLogin();
  });

  // Tab 1: Wi-Fi
  async function loadWifi(scan) {
    try {
      const d = await api("/api/admin/wifi?scan=" + (scan ? "1" : "0"));
      $("w-sta-en").checked = !!d.sta_enabled;
      $("w-sta-ssid").value = d.sta_ssid || "";
      $("w-ap-ssid").value = d.ap_ssid || "";
      $("w-ap-mode").value = String(d.ap_mode ?? 0);
      $("wifi-info").textContent = "STA: " + (d.sta_connected ? d.sta_ip : "Chưa kết nối") + " | AP: " + (d.ap_ip || "Tắt");

      if (d.scan && d.scan.length) {
        let html = "<table><tr><th>SSID</th><th>RSSI</th><th></th></tr>";
        d.scan.forEach((ap) => {
          html += `<tr><td>${esc(ap.ssid)}</td><td>${ap.rssi} dBm</td><td><button type="button" class="btn-sec btn-sm pick-ssid" data-s="${esc(ap.ssid)}">Chọn</button></td></tr>`;
        });
        $("wifi-scan-list").innerHTML = html + "</table>";
        document.querySelectorAll(".pick-ssid").forEach((b) => {
          b.onclick = () => { $("w-sta-ssid").value = b.dataset.s; $("w-sta-en").checked = true; };
        });
      }
    } catch (e) { msg("wifi-msg", false, e.message); }
  }

  $("wifi-scan-btn").addEventListener("click", () => loadWifi(true));
  $("wifi-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    try {
      await api("/api/admin/wifi", {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          sta_enabled: $("w-sta-en").checked,
          sta_ssid: $("w-sta-ssid").value.trim(),
          sta_pass: $("w-sta-pass").value,
          ap_ssid: $("w-ap-ssid").value.trim(),
          ap_pass: $("w-ap-pass").value,
          ap_mode: parseInt($("w-ap-mode").value, 10)
        })
      });
      $("w-sta-pass").value = "";
      $("w-ap-pass").value = "";
      msg("wifi-msg", true, "Đã lưu & áp dụng cấu hình Wi-Fi.");
      loadWifi(false);
    } catch (err) { msg("wifi-msg", false, err.message); }
  });

  // Tab 2: Door & Schedule & Relay
  async function loadDoor() {
    const s = await api("/api/admin/schedule");
    $("s-lockdown").checked = !!s.lockdown;
    $("sched-rows").innerHTML = (s.days || []).map((d, i) => `
      <tr>
        <td>${DAYS[i]}</td>
        <td><input type="checkbox" class="s-en" data-i="${i}" ${d.enabled ? "checked" : ""}></td>
        <td><input type="time" class="s-op" data-i="${i}" value="${hhmmToTime(d.open_hhmm)}"></td>
        <td><input type="time" class="s-cl" data-i="${i}" value="${hhmmToTime(d.close_hhmm)}"></td>
      </tr>`).join("");

    const r = await api("/api/admin/relay");
    $("r-gpio").value = r.gpio_num;
    $("r-lvl").value = String(r.active_level);
    $("r-pulse").value = r.pulse_ms;
    $("r-latch").checked = !!r.latch_mode;
    $("latch-badge").className = "badge " + (r.latched_open ? "b-ok" : "b-info");
    $("latch-badge").textContent = r.latched_open ? "Cửa: Đang giữ mở" : "Cửa: Đang khóa";

    const h = await api("/api/admin/hub");
    $("h-en").checked = !!h.enabled;
    $("h-url").value = h.url || "";
    $("h-tok").value = "";
    $("hub-info").textContent = h.enabled
      ? ("NUC: " + (h.hub_online ? "Online" : "Offline") + " | AtomS3R-Cam: " + (h.atom_online ? "Online" : "Offline"))
      : "Đang dùng Relay cục bộ (tắt NUC Hub).";
  }

  async function refreshHubStatus() {
    if ($("dash-box").classList.contains("hide")) return;
    try {
      const h = await api("/api/admin/hub");
      $("hub-info").textContent = h.enabled
        ? ("NUC: " + (h.hub_online ? "Online" : "Offline") + " | AtomS3R-Cam: " + (h.atom_online ? "Online" : "Offline"))
        : "Đang dùng Relay cục bộ (tắt NUC Hub).";
    } catch (_) {}
  }

  $("hub-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    try {
      await api("/api/admin/hub", {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          enabled: $("h-en").checked,
          url: $("h-url").value.trim(),
          token: $("h-tok").value
        })
      });
      $("h-tok").value = "";
      msg("door-msg", true, "Đã lưu cấu hình NUC Hub. Đang kiểm tra kết nối...");
      await loadDoor();
      setTimeout(refreshHubStatus, 2500);
      setTimeout(refreshHubStatus, 5500);
    } catch (e) { msg("door-msg", false, e.message); }
  });

  $("override-btn").addEventListener("click", async () => {
    try {
      const d = await api("/api/admin/door/override", { method: "POST" });
      msg("door-msg", true, d.message || "Đã mở cửa!");
      loadDoor();
    } catch (e) { msg("door-msg", false, e.message); }
  });

  $("lock-btn").addEventListener("click", async () => {
    try {
      const d = await api("/api/admin/door/override", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ action: "lock" })
      });
      msg("door-msg", true, d.message || "Đã khóa cửa ngay!");
      loadDoor();
    } catch (e) { msg("door-msg", false, e.message); }
  });

  $("sched-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    const days = [];
    for (let i = 0; i < 7; i++) {
      days.push({
        enabled: document.querySelector(`.s-en[data-i="${i}"]`).checked,
        open_hhmm: timeToHhmm(document.querySelector(`.s-op[data-i="${i}"]`).value),
        close_hhmm: timeToHhmm(document.querySelector(`.s-cl[data-i="${i}"]`).value)
      });
    }
    try {
      await api("/api/admin/schedule", {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ lockdown: $("s-lockdown").checked, days })
      });
      msg("door-msg", true, "Đã lưu lịch mở cửa.");
    } catch (err) { msg("door-msg", false, err.message); }
  });

  $("relay-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    try {
      await api("/api/admin/relay", {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          gpio_num: parseInt($("r-gpio").value, 10),
          active_level: parseInt($("r-lvl").value, 10),
          pulse_ms: parseInt($("r-pulse").value, 10),
          latch_mode: $("r-latch").checked
        })
      });
      msg("door-msg", true, "Đã lưu cấu hình Relay.");
      loadDoor();
    } catch (err) { msg("door-msg", false, err.message); }
  });

  // Tab 3: Xiaozhi
  async function loadXiaozhi() {
    const x = await api("/api/admin/xiaozhi");
    $("xz-ota").value = x.ota_url || "";
    $("xz-ws").value = x.ws_url || "";
    $("xz-mgr").value = x.manager_url || "https://aclab-3.tail700392.ts.net";
    $("xz-tok").value = x.manager_token || "";
    $("xz-agent").value = x.agent_id || "";
    $("xz-voice").value = x.voice_id || "";
    if ($("xz-voice-preset")) $("xz-voice-preset").value = x.voice_id || "";
    $("xz-prompt").value = x.system_prompt || "";
    $("xz-vol").value = x.volume ?? 80;
    $("xz-bri").value = x.brightness ?? 90;
    if ($("xz-ww")) $("xz-ww").checked = x.wake_word_enabled !== false;
    if ($("xz-aec")) $("xz-aec").checked = x.aec_enabled !== false;
    if ($("xz-followup")) $("xz-followup").value = x.follow_up_sec ?? 8;
    if (x.manager_url) $("xz-mgr-link").href = x.manager_url.replace(/\/+$/, "") + "/#/";
  }

  if ($("xz-voice-preset")) {
    $("xz-voice-preset").addEventListener("change", () => {
      const v = $("xz-voice-preset").value;
      if (v) $("xz-voice").value = v;
    });
  }

  function readXzForm() {
    return {
      ota_url: $("xz-ota").value.trim(),
      ws_url: $("xz-ws").value.trim(),
      manager_url: $("xz-mgr").value.trim(),
      manager_token: $("xz-tok").value.trim(),
      agent_id: $("xz-agent").value.trim(),
      voice_id: $("xz-voice").value.trim(),
      system_prompt: $("xz-prompt").value,
      volume: parseInt($("xz-vol").value, 10),
      brightness: parseInt($("xz-bri").value, 10),
      wake_word_enabled: $("xz-ww") ? $("xz-ww").checked : true,
      aec_enabled: $("xz-aec") ? $("xz-aec").checked : true,
      follow_up_sec: $("xz-followup") ? parseInt($("xz-followup").value, 10) : 8
    };
  }

  $("xz-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    try {
      await api("/api/admin/xiaozhi", {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(readXzForm())
      });
      msg("xz-msg", true, "Đã lưu & áp dụng cấu hình Xiaozhi.");
      loadXiaozhi();
    } catch (err) { msg("xz-msg", false, err.message); }
  });

  $("xz-sync-btn").addEventListener("click", async () => {
    try {
      const payload = readXzForm();
      await api("/api/admin/xiaozhi", {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(payload)
      });
      await api("/api/admin/xiaozhi/sync-agent", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(payload)
      });
      msg("xz-msg", true, "Đã lưu & đồng bộ Voice/Prompt lên Xiaozhi Server!");
    } catch (err) { msg("xz-msg", false, err.message); }
  });

  // Tab 4: Security, Faces & Logs
  $("sec-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    try {
      const payload = {
        rate_limit_attempts: parseInt($("sec-att").value, 10),
        rate_limit_lockout_sec: parseInt($("sec-lock").value, 10)
      };
      if ($("sec-pin").value) payload.member_pin = $("sec-pin").value;
      if ($("sec-apw").value) payload.admin_password = $("sec-apw").value;
      await api("/api/admin/security", {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(payload)
      });
      $("sec-pin").value = "";
      $("sec-apw").value = "";
      $("pw-warn").classList.remove("show");
      msg("sec-msg", true, "Đã cập nhật cấu hình bảo mật.");
    } catch (err) { msg("sec-msg", false, err.message); }
  });

  async function loadFaces() {
    const d = await api("/api/admin/faces");
    $("cam-state").className = "badge " + (d.cam_online ? "b-ok" : "b-err");
    $("cam-state").textContent = d.cam_online ? "Cam: Trực tuyến" : "Cam: Ngoại tuyến";
    $("face-auto").checked = !!d.auto_unlock;
    $("face-any").checked = !!d.any_face_unlock;
    if (d.cam_rot !== undefined) $("face-rot").value = String(d.cam_rot);
    if (d.min_conf !== undefined) $("face-conf").value = Number(d.min_conf).toFixed(2);
    $("face-rows").innerHTML = (d.faces || []).map((f) => `
      <tr>
        <td>${f.id}</td><td>${esc(f.name)}</td><td>${esc(f.enrolled_at || "-")}</td>
        <td><button type="button" class="btn-err btn-sm del-face" data-id="${f.id}">Xóa</button></td>
      </tr>`).join("") || '<tr><td colspan="4" class="muted">Chưa có khuôn mặt</td></tr>';
    document.querySelectorAll(".del-face").forEach((b) => {
      b.onclick = async () => {
        try {
          await api("/api/admin/faces?id=" + encodeURIComponent(b.dataset.id), { method: "DELETE" });
          loadFaces();
        } catch (err) { msg("sec-msg", false, err.message); }
      };
    });
  }

  async function saveFaceCfg() {
    try {
      await api("/api/admin/faces", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          action: "set_config",
          cam_rot: parseInt($("face-rot").value, 10),
          min_conf: parseFloat($("face-conf").value)
        })
      });
      msg("sec-msg", true, "Đã cập nhật góc xoay & ngưỡng khớp khuôn mặt.");
    } catch (err) { msg("sec-msg", false, err.message); }
  }
  $("face-rot").addEventListener("change", saveFaceCfg);
  $("face-cfg-btn").addEventListener("click", saveFaceCfg);

  $("face-auto").addEventListener("change", async () => {
    try {
      await api("/api/admin/faces", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ action: "set_policy", auto_unlock: $("face-auto").checked })
      });
      msg("sec-msg", true, "Đã cập nhật chính sách mở cửa bằng khuôn mặt.");
    } catch (err) { msg("sec-msg", false, err.message); }
  });

  $("face-any").addEventListener("change", async () => {
    try {
      await api("/api/admin/faces", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ action: "set_policy", any_face_unlock: $("face-any").checked })
      });
      msg("sec-msg", true, $("face-any").checked
        ? "Đã bật: cứ phát hiện mặt người trong giờ hoạt động sẽ mở cửa."
        : "Đã tắt: chỉ khuôn mặt đã đăng ký mới được mở cửa.");
    } catch (err) { msg("sec-msg", false, err.message); }
  });

  let previewActive = false;
  let previewTimer = null;

  function stopPreviewPoll() {
    previewActive = false;
    if (previewTimer) { clearTimeout(previewTimer); previewTimer = null; }
    $("cam-prev-btn").textContent = "Xem cam";
    $("cam-prev-box").classList.add("hide");
  }

  function pollPreviewFrame() {
    if (!previewActive) return;
    const img = $("cam-prev-img");
    const nextUrl = "/api/admin/faces/preview.jpg?t=" + Date.now();
    const probe = new Image();
    probe.onload = () => {
      if (!previewActive) return;
      img.src = nextUrl;
      $("cam-prev-st").textContent = "Đang xem trực tiếp từ AtomS3R-Cam (cũng hiện trên LCD M5)";
      previewTimer = setTimeout(pollPreviewFrame, 120);
    };
    probe.onerror = () => {
      if (!previewActive) return;
      previewTimer = setTimeout(pollPreviewFrame, 300);
    };
    probe.src = nextUrl;
  }

  async function setPreview(on, label) {
    if (on) {
      previewActive = true;
      $("cam-prev-btn").textContent = "Tắt cam";
      $("cam-prev-box").classList.remove("hide");
      $("cam-prev-st").textContent = "Đang bật camera & màn hình M5...";
      await api("/api/admin/faces", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ action: "preview", enabled: true, label: label || "" })
      });
      pollPreviewFrame();
    } else {
      stopPreviewPoll();
      await api("/api/admin/faces", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ action: "preview", enabled: false })
      }).catch(() => {});
    }
  }

  $("cam-prev-btn").addEventListener("click", async () => {
    try {
      await setPreview(!previewActive, $("face-name").value.trim());
    } catch (err) {
      stopPreviewPoll();
      msg("sec-msg", false, err.message);
    }
  });

  $("face-enroll-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    const name = $("face-name").value.trim();
    const wasPreview = previewActive;
    if (!wasPreview) {
      previewActive = true;
      $("cam-prev-btn").textContent = "Tắt cam";
      $("cam-prev-box").classList.remove("hide");
      $("cam-prev-st").textContent = "Đang đăng ký — nhìn thẳng vào cam...";
      pollPreviewFrame();
    }
    try {
      const d = await api("/api/admin/faces", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ action: "enroll", name })
      });
      $("face-name").value = "";
      msg("sec-msg", true, "Đăng ký khuôn mặt thành công (ID " + d.id + ").");
      loadFaces();
    } catch (err) {
      msg("sec-msg", false, err.message);
    } finally {
      if (!wasPreview) stopPreviewPoll();
    }
  });

  async function loadLogs() {
    const d = await api("/api/admin/logs");
    $("log-rows").innerHTML = (d.logs || []).map((l) =>
      `<tr><td>${esc(l.ts)}</td><td>${esc(l.actor)}</td><td>${esc(l.method)}</td><td>${esc(l.result)}</td><td>${esc(l.detail)}</td></tr>`
    ).join("") || '<tr><td colspan="5" class="muted">Chưa có nhật ký</td></tr>';
  }
  $("logs-ref-btn").addEventListener("click", () => loadLogs().catch(() => {}));
  $("logs-clr-btn").addEventListener("click", async () => {
    if (!confirm("Xóa toàn bộ nhật ký?")) return;
    await api("/api/admin/logs", { method: "DELETE" });
    loadLogs();
  });

  // Tab 5: System
  async function loadSystem() {
    const s = await api("/api/admin/system/info");
    const b = s.battery || {};
    $("sys-batt").textContent = `${(b.voltage_v || 0).toFixed(2)}V (${b.percent || 0}%) ${b.usb_powered ? "USB" : "Pin"}`;
    $("sys-mem").textContent = `${Math.round((s.heap_free || 0) / 1024)} KB / ${Math.round((s.psram_free || 0) / 1024)} KB`;
    $("sys-rtc").textContent = (s.rtc_iso || "--").replace("T", " ");
  }

  $("ntp-btn").addEventListener("click", async () => {
    try {
      await api("/api/admin/system/time", {
        method: "POST", headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ mode: "sntp" })
      });
      msg("sys-msg", true, "Đã đồng bộ RTC qua NTP.");
      loadSystem();
    } catch (err) { msg("sys-msg", false, err.message); }
  });

  $("now-btn").addEventListener("click", () => {
    const d = new Date();
    const pad = (n) => String(n).padStart(2, "0");
    $("manual-dt").value = `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())}T${pad(d.getHours())}:${pad(d.getMinutes())}`;
  });

  $("set-dt-btn").addEventListener("click", async () => {
    const v = $("manual-dt").value;
    if (!v) return;
    const epoch = Math.floor(new Date(v).getTime() / 1000);
    try {
      await api("/api/admin/system/time", {
        method: "POST", headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ mode: "manual", epoch })
      });
      msg("sys-msg", true, "Đã đặt thời gian RTC thủ công.");
      loadSystem();
    } catch (err) { msg("sys-msg", false, err.message); }
  });

  $("bk-up-btn").addEventListener("click", async () => {
    const f = $("bk-file").files[0];
    if (!f) return;
    try {
      await api("/api/admin/system/backup", {
        method: "POST", headers: { "Content-Type": "application/json" }, body: await f.text()
      });
      msg("sys-msg", true, "Đã khôi phục cấu hình từ Backup.");
      loadAll();
    } catch (err) { msg("sys-msg", false, err.message); }
  });

  $("ota-btn").addEventListener("click", async () => {
    const f = $("ota-file").files[0];
    if (!f || !confirm("Nạp firmware " + f.name + " và khởi động lại?")) return;
    $("ota-btn").disabled = true;
    msg("sys-msg", true, "Đang nạp firmware, vui lòng không ngắt nguồn...");
    try {
      await api("/api/admin/system/ota", { method: "POST", body: f });
      msg("sys-msg", true, "Nạp OTA thành công! Thiết bị đang khởi động lại...");
    } catch (err) {
      msg("sys-msg", false, err.message);
      $("ota-btn").disabled = false;
    }
  });

  $("reset-btn").addEventListener("click", async () => {
    if (!confirm("Xác nhận Factory Reset toàn bộ cấu hình?")) return;
    try {
      await api("/api/admin/system/reset", { method: "POST" });
      msg("sys-msg", true, "Đã reset cấu hình gốc. Thiết bị đang khởi động lại...");
    } catch (err) { msg("sys-msg", false, err.message); }
  });

  async function loadAll() {
    await loadWifi(false).catch(() => {});
    await loadDoor().catch(() => {});
    await loadXiaozhi().catch(() => {});
    await loadFaces().catch(() => {});
    await loadLogs().catch(() => {});
    await loadSystem().catch(() => {});
  }

  // Probe existing session cookie on load
  api("/api/admin/system/info").then(() => showDash(false)).catch(() => showLogin());
})();
