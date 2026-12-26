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
  function syncStaOpenUi() {
    const isOpen = $("w-sta-open").checked;
    $("w-sta-pass").disabled = isOpen;
    if (isOpen) $("w-sta-pass").value = "";
    $("w-sta-pass").placeholder = isOpen ? "Mạng mở — không cần mật khẩu" : "";
  }
  $("w-sta-open").addEventListener("change", syncStaOpenUi);

  async function loadWifi(scan) {
    try {
      const d = await api("/api/admin/wifi?scan=" + (scan ? "1" : "0"));
      $("w-sta-en").checked = !!d.sta_enabled;
      $("w-sta-ssid").value = d.sta_ssid || "";
      $("w-sta-open").checked = !!(d.sta_ssid && !d.sta_pass_set);
      syncStaOpenUi();
      $("w-ap-ssid").value = d.ap_ssid || "";
      $("w-ap-mode").value = String(d.ap_mode ?? 0);
      $("wifi-info").textContent = "STA: " + (d.sta_connected ? d.sta_ip : "Chưa kết nối") + " | AP: " + (d.ap_ip || "Tắt");

      if (d.scan && d.scan.length) {
        let html = "<table><tr><th>SSID</th><th>Bảo mật</th><th>RSSI</th><th></th></tr>";
        d.scan.forEach((ap) => {
          const isOpen = (ap.authmode === 0);
          html += `<tr><td>${esc(ap.ssid)}</td><td>${isOpen ? "Mở" : "WPA/WPA2"}</td><td>${ap.rssi} dBm</td><td><button type="button" class="btn-sec btn-sm pick-ssid" data-s="${esc(ap.ssid)}" data-open="${isOpen ? "1" : "0"}">Chọn</button></td></tr>`;
        });
        $("wifi-scan-list").innerHTML = html + "</table>";
        document.querySelectorAll(".pick-ssid").forEach((b) => {
          b.onclick = () => {
            $("w-sta-ssid").value = b.dataset.s;
            $("w-sta-en").checked = true;
            $("w-sta-open").checked = (b.dataset.open === "1");
            $("w-sta-pass").value = "";
            syncStaOpenUi();
          };
        });
      }
    } catch (e) { msg("wifi-msg", false, e.message); }
  }

  $("wifi-scan-btn").addEventListener("click", () => loadWifi(true));
  $("wifi-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    try {
      const isOpen = $("w-sta-open").checked;
      await api("/api/admin/wifi", {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          sta_enabled: $("w-sta-en").checked,
          sta_ssid: $("w-sta-ssid").value.trim(),
          sta_pass: isOpen ? "" : $("w-sta-pass").value,
          sta_open: isOpen,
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
  function syncWakeModeUi() {
    const isMn = $("xz-wmode").value === "1";
    $("xz-wmodel-wrap").classList.toggle("hide", isMn);
    $("xz-wphrase-wrap").classList.toggle("hide", !isMn);
  }
  $("xz-wmode").addEventListener("change", syncWakeModeUi);
  $("xz-wsens").addEventListener("input", () => { $("xz-wsens-v").textContent = $("xz-wsens").value; });
  document.querySelectorAll(".xz-ota-pick").forEach((b) => {
    b.addEventListener("click", () => { $("xz-ota").value = b.dataset.ota; });
  });

  async function loadXiaozhi() {
    const x = await api("/api/admin/xiaozhi");
    $("xz-ota").value = x.ota_url || "";
    $("xz-ws").value = x.ws_url || "";
    $("xz-vol").value = x.volume ?? 80;
    $("xz-bri").value = x.brightness ?? 90;
    if ($("xz-ww")) $("xz-ww").checked = x.wake_word_enabled !== false;
    if ($("xz-aec")) $("xz-aec").checked = x.aec_enabled !== false;
    if ($("xz-followup")) $("xz-followup").value = x.follow_up_sec ?? 8;
    $("xz-wmode").value = String(x.wake_mode ?? 0);
    $("xz-wmodel").value = x.wake_model || "wn9_hiesp";
    $("xz-wphrase").value = x.wake_phrase || "hey lab";
    $("xz-wsens").value = x.wake_sensitivity ?? 60;
    $("xz-wsens-v").textContent = $("xz-wsens").value;
    $("xz-wactive").textContent = "Đang dùng: " + (x.active_wake_label || "--");
    $("xz-mac").textContent = x.device_mac || "--";
    const code = !x.connected && x.activation_code ? x.activation_code : "";
    const actEl = $("xz-act-code");
    const actBox = $("xz-act-box");
    const stEl = $("xz-ws-state");
    if (x.connected) {
      stEl.className = "badge b-ok";
      stEl.textContent = "WS: Đã kết nối";
      actEl.textContent = "Đã kích hoạt";
      actEl.style.cssText = "";
      actBox.style.cssText = "";
    } else if (code) {
      stEl.className = "badge b-warn";
      stEl.textContent = "WS: Chờ kích hoạt";
      actEl.textContent = code;
      actEl.style.cssText = "color:#fde68a;font-size:1.3rem;letter-spacing:3px";
      actBox.style.cssText = "border:1px solid var(--warn);background:#78350f";
    } else {
      stEl.className = "badge b-err";
      stEl.textContent = "WS: Chưa kết nối";
      actEl.textContent = "--";
      actEl.style.cssText = "";
      actBox.style.cssText = "";
    }
    const am = $("xz-act-msg");
    if (!x.connected && x.activation_message) {
      am.textContent = x.activation_message;
      am.classList.remove("hide");
    } else {
      am.classList.add("hide");
    }
    syncWakeModeUi();
  }

  function readXzForm() {
    return {
      ota_url: $("xz-ota").value.trim(),
      ws_url: $("xz-ws").value.trim(),
      volume: parseInt($("xz-vol").value, 10),
      brightness: parseInt($("xz-bri").value, 10),
      wake_word_enabled: $("xz-ww") ? $("xz-ww").checked : true,
      aec_enabled: $("xz-aec") ? $("xz-aec").checked : true,
      follow_up_sec: $("xz-followup") ? parseInt($("xz-followup").value, 10) : 8,
      wake_mode: parseInt($("xz-wmode").value, 10) || 0,
      wake_model: $("xz-wmodel").value,
      wake_phrase: $("xz-wphrase").value.replace(/[^A-Za-z ]+/g, " ").replace(/\s+/g, " ").trim(),
      wake_sensitivity: parseInt($("xz-wsens").value, 10) || 60
    };
  }

  $("xz-reconnect-btn").addEventListener("click", async () => {
    const btn = $("xz-reconnect-btn");
    btn.disabled = true;
    try {
      await api("/api/admin/xiaozhi/reconnect", { method: "POST" });
      msg("xz-msg", true, "Đang làm mới OTA / kết nối lại Xiaozhi...");
      setTimeout(() => loadXiaozhi().catch(() => {}), 2000);
    } catch (err) {
      msg("xz-msg", false, err.message);
    } finally {
      btn.disabled = false;
    }
  });

  $("xz-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    try {
      const r = await api("/api/admin/xiaozhi", {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(readXzForm())
      });
      if (r.active_wake_label) $("xz-wactive").textContent = "Đang dùng: " + r.active_wake_label;
      msg("xz-msg", true, "Đã lưu & áp dụng cấu hình Xiaozhi + Wake Word.");
      loadXiaozhi();
    } catch (err) { msg("xz-msg", false, err.message); }
  });

  // Tab 4: AI Eyes Customization
  const EYE_PRESETS = [
    { style: 0, bg_color: "#030712", idle_color: "#38bdf8", listen_color: "#22d3ee", speak_color: "#22c55e", think_color: "#a78bfa", eye_w: 122, eye_h: 148, eye_radius: 44, eye_gap: 54, glow_level: 45 },
    { style: 1, bg_color: "#0b0618", idle_color: "#f472b6", listen_color: "#38bdf8", speak_color: "#fb7185", think_color: "#c084fc", eye_w: 126, eye_h: 158, eye_radius: 63, eye_gap: 50, glow_level: 35 },
    { style: 2, bg_color: "#02040a", idle_color: "#00f5d4", listen_color: "#00bbf9", speak_color: "#f15bb5", think_color: "#9b5de5", eye_w: 132, eye_h: 118, eye_radius: 26, eye_gap: 48, glow_level: 85 },
    { style: 3, bg_color: "#090d16", idle_color: "#e2e8f0", listen_color: "#7dd3fc", speak_color: "#86efac", think_color: "#cbd5e1", eye_w: 112, eye_h: 134, eye_radius: 56, eye_gap: 64, glow_level: 20 },
    { style: 4, bg_color: "#05070d", idle_color: "#f59e0b", listen_color: "#38bdf8", speak_color: "#ef4444", think_color: "#eab308", eye_w: 150, eye_h: 88, eye_radius: 10, eye_gap: 34, glow_level: 65 },
    { style: 5, bg_color: "#ffe3cc", idle_color: "#10b981", listen_color: "#34d399", speak_color: "#22c55e", think_color: "#a3e635", eye_w: 144, eye_h: 152, eye_radius: 72, eye_gap: 36, glow_level: 25 },
    { style: 6, bg_color: "#ffe3cc", idle_color: "#10b981", listen_color: "#34d399", speak_color: "#22c55e", think_color: "#a3e635", eye_w: 122, eye_h: 140, eye_radius: 61, eye_gap: 24, glow_level: 25 }
  ];
  let eyPreviewMode = "idle";

  function normIdleSec(v) {
    v = parseInt(v, 10) || 0;
    return v === 0 ? 0 : Math.max(5, Math.min(120, v));
  }

  function readEyesForm() {
    return {
      style: parseInt($("ey-style").value, 10) || 0,
      bg_color: $("ey-bg").value,
      idle_color: $("ey-idle").value,
      listen_color: $("ey-listen").value,
      speak_color: $("ey-speak").value,
      think_color: $("ey-think").value,
      eye_w: parseInt($("ey-w").value, 10),
      eye_h: parseInt($("ey-h").value, 10),
      eye_radius: parseInt($("ey-r").value, 10),
      eye_gap: parseInt($("ey-gap").value, 10),
      glow_level: parseInt($("ey-glow").value, 10),
      blink_enabled: $("ey-blink").checked,
      gaze_enabled: $("ey-gaze").checked,
      show_top_bar: $("ey-bar").checked,
      show_subtitle: $("ey-sub").checked,
      show_voice_fx: $("ey-vfx").checked,
      idle_return_sec: normIdleSec($("ey-idle-sec").value),
      mood_cycle_enabled: $("ey-mood-cycle").checked,
      ambient_audio_enabled: $("ey-amb-audio").checked,
      ambient_sensitivity: parseInt($("ey-amb-sens").value, 10) || 55
    };
  }

  function fillEyesForm(c) {
    $("ey-style").value = String(c.style ?? 0);
    $("ey-bg").value = c.bg_color || "#030712";
    $("ey-idle").value = c.idle_color || "#38bdf8";
    $("ey-listen").value = c.listen_color || "#22d3ee";
    $("ey-speak").value = c.speak_color || "#22c55e";
    $("ey-think").value = c.think_color || "#a78bfa";
    $("ey-w").value = c.eye_w ?? 122;
    $("ey-h").value = c.eye_h ?? 148;
    $("ey-r").value = c.eye_radius ?? 44;
    $("ey-gap").value = c.eye_gap ?? 54;
    $("ey-glow").value = c.glow_level ?? 45;
    if (c.blink_enabled !== undefined) $("ey-blink").checked = !!c.blink_enabled;
    if (c.gaze_enabled !== undefined) $("ey-gaze").checked = !!c.gaze_enabled;
    if (c.show_top_bar !== undefined) $("ey-bar").checked = !!c.show_top_bar;
    if (c.show_subtitle !== undefined) $("ey-sub").checked = !!c.show_subtitle;
    if (c.show_voice_fx !== undefined) $("ey-vfx").checked = !!c.show_voice_fx;
    if (c.idle_return_sec !== undefined) $("ey-idle-sec").value = c.idle_return_sec;
    if (c.mood_cycle_enabled !== undefined) $("ey-mood-cycle").checked = !!c.mood_cycle_enabled;
    if (c.ambient_audio_enabled !== undefined) $("ey-amb-audio").checked = !!c.ambient_audio_enabled;
    if (c.ambient_sensitivity !== undefined) $("ey-amb-sens").value = c.ambient_sensitivity;
    updateEyesPreview();
  }

  function rrPath(ctx, x, y, w, h, r) {
    r = Math.max(0, Math.min(r, w / 2, h / 2));
    ctx.beginPath();
    ctx.moveTo(x + r, y);
    ctx.arcTo(x + w, y, x + w, y + h, r);
    ctx.arcTo(x + w, y + h, x, y + h, r);
    ctx.arcTo(x, y + h, x, y, r);
    ctx.arcTo(x, y, x + w, y, r);
    ctx.closePath();
  }

  function updateEyesPreview() {
    const c = readEyesForm();
    $("ey-w-v").textContent = c.eye_w;
    $("ey-h-v").textContent = c.eye_h;
    $("ey-r-v").textContent = c.eye_radius;
    $("ey-gap-v").textContent = c.eye_gap;
    $("ey-glow-v").textContent = c.glow_level;
    $("ey-idle-sec-v").textContent = c.idle_return_sec === 0 ? "Tắt" : (c.idle_return_sec + "s");
    $("ey-amb-sens-v").textContent = c.ambient_sensitivity;
    document.querySelectorAll(".preset-btn").forEach((b) => b.classList.toggle("active", parseInt(b.dataset.st, 10) === c.style));

    const cv = $("ey-cv");
    const ctx = cv.getContext("2d");
    const W = 240, H = 240;
    const isWxrdie = (c.style === 5 || c.style === 6);
    ctx.clearRect(0, 0, W, H);
    if (isWxrdie) {
      // Luminous 3D spherical porcelain-peach face glow + rosy cheek blush
      const fg = ctx.createRadialGradient(96, 72, 12, 120, 120, 145);
      fg.addColorStop(0, "#fff8f1");
      fg.addColorStop(0.55, c.bg_color);
      fg.addColorStop(1, "#f2b894");
      ctx.fillStyle = fg;
      ctx.fillRect(0, 0, W, H);
      ctx.fillStyle = "rgba(255,142,155,0.28)";
      ctx.beginPath(); ctx.arc(48, 134, 28, 0, Math.PI * 2); ctx.fill();
      ctx.beginPath(); ctx.arc(192, 134, 28, 0, Math.PI * 2); ctx.fill();
    } else {
      ctx.fillStyle = c.bg_color;
      ctx.fillRect(0, 0, W, H);
    }

    if (c.show_top_bar) {
      ctx.fillStyle = "rgba(15,23,42,0.55)";
      ctx.fillRect(0, 0, W, 22);
      ctx.fillStyle = "#94a3b8";
      ctx.font = "10px sans-serif";
      ctx.fillText("12:00", 8, 14);
      ctx.fillStyle = "#38bdf8";
      ctx.fillText(eyPreviewMode.toUpperCase(), W - 48, 14);
    }

    const colMap = { idle: c.idle_color, listen: c.listen_color, speak: c.speak_color, think: c.think_color };
    const col = colMap[eyPreviewMode] || c.idle_color;
    const w = c.eye_w * 0.5;
    const h = c.eye_h * 0.5;
    const gap = c.eye_gap * 0.5;
    let r = c.eye_radius * 0.5;
    if (c.style === 3) r = Math.min(w, h) / 2;
    if (c.style === 4) r = Math.min(r, 8);
    const cy = isWxrdie ? 90 : 112;
    const eyeSpecs = (c.style === 6)
      ? [
          { x: 120 - 34 - 5 - 56, y: cy - 33 + 2, w: 56, h: 66 },
          { x: 120 - 30,          y: cy - 35 - 2, w: 60, h: 70 },
          { x: 120 + 30 + 5,      y: cy - 33 + 2, w: 56, h: 66 }
        ]
      : [
          { x: 120 - gap / 2 - w, y: cy - h / 2, w, h },
          { x: 120 + gap / 2,     y: cy - h / 2, w, h }
        ];

    eyeSpecs.forEach((sp) => {
      const { x, y, w: ew, h: eh } = sp;
      let er = isWxrdie ? Math.min(ew, eh) / 2 : r;
      ctx.save();
      ctx.shadowColor = col;
      ctx.shadowBlur = c.glow_level * 0.24;
      rrPath(ctx, x, y, ew, eh, er);
      if (c.style === 2) {
        ctx.fillStyle = c.bg_color;
        ctx.fill();
        ctx.lineWidth = 5.5;
        ctx.strokeStyle = col;
        ctx.stroke();
        ctx.shadowBlur = 0;
        ctx.fillStyle = col;
        rrPath(ctx, x + ew * 0.2, cy - 2.5, ew * 0.6, 5, 2.5);
        ctx.fill();
      } else if (isWxrdie) {
        const sg = ctx.createRadialGradient(x + ew * 0.42, y + eh * 0.42, 4, x + ew * 0.5, y + eh * 0.5, Math.max(ew, eh) * 0.55);
        sg.addColorStop(0, "#ffffff");
        sg.addColorStop(0.7, "#f8fbff");
        sg.addColorStop(1, "#cbe0f5");
        ctx.fillStyle = sg;
        ctx.fill();
        ctx.lineWidth = 2;
        ctx.strokeStyle = "#5c3828";
        ctx.stroke();
        ctx.shadowBlur = 0;
        const ir = Math.min(ew, eh) * 0.33;
        const ecx = x + ew * 0.5;
        const ecy = y + eh * 0.5 + 1;
        const ig = ctx.createLinearGradient(ecx, ecy - ir, ecx, ecy + ir);
        ig.addColorStop(0, "#065f46");
        ig.addColorStop(0.42, col);
        ig.addColorStop(0.8, "#4ade80");
        ig.addColorStop(1, "#d9f99d");
        ctx.fillStyle = ig;
        ctx.beginPath(); ctx.arc(ecx, ecy, ir, 0, Math.PI * 2); ctx.fill();
        ctx.lineWidth = 2;
        ctx.strokeStyle = "#064e3b";
        ctx.stroke();
        ctx.fillStyle = "#090d0b";
        ctx.beginPath(); ctx.arc(ecx, ecy, ir * 0.48, 0, Math.PI * 2); ctx.fill();
        ctx.fillStyle = "rgba(255,255,255,0.95)";
        ctx.beginPath(); ctx.ellipse(ecx - ir * 0.36, ecy - ir * 0.36, Math.max(3, ir * 0.28), Math.max(2, ir * 0.2), -0.45, 0, Math.PI * 2); ctx.fill();
        ctx.fillStyle = "rgba(255,255,255,0.78)";
        ctx.beginPath(); ctx.arc(ecx + ir * 0.32, ecy + ir * 0.32, Math.max(1.6, ir * 0.13), 0, Math.PI * 2); ctx.fill();
      } else {
        ctx.fillStyle = col;
        ctx.fill();
        ctx.shadowBlur = 0;
        if (c.style === 0) {
          ctx.fillStyle = "rgba(255,255,255,0.85)";
          ctx.beginPath(); ctx.ellipse(x + ew * 0.3, y + eh * 0.26, ew * 0.14, eh * 0.11, -0.3, 0, Math.PI * 2); ctx.fill();
          ctx.beginPath(); ctx.arc(x + ew * 0.48, y + eh * 0.42, Math.max(2, ew * 0.055), 0, Math.PI * 2); ctx.fill();
        } else if (c.style === 1) {
          ctx.fillStyle = "#0f172a";
          ctx.beginPath(); ctx.ellipse(x + ew * 0.5, y + eh * 0.54, ew * 0.27, eh * 0.27, 0, 0, Math.PI * 2); ctx.fill();
          ctx.fillStyle = "#fff";
          ctx.beginPath(); ctx.arc(x + ew * 0.36, y + eh * 0.34, Math.max(3, ew * 0.12), 0, Math.PI * 2); ctx.fill();
          ctx.beginPath(); ctx.arc(x + ew * 0.62, y + eh * 0.66, Math.max(2, ew * 0.06), 0, Math.PI * 2); ctx.fill();
          ctx.fillStyle = "rgba(244,114,182,0.35)";
          rrPath(ctx, x + ew * 0.15, y + eh + 4, ew * 0.7, 7, 3.5);
          ctx.fill();
        } else if (c.style === 3) {
          ctx.fillStyle = "rgba(255,255,255,0.45)";
          ctx.beginPath(); ctx.arc(x + ew * 0.35, y + eh * 0.28, Math.max(2, ew * 0.09), 0, Math.PI * 2); ctx.fill();
        } else if (c.style === 4) {
          ctx.fillStyle = "rgba(255,255,255,0.8)";
          rrPath(ctx, x + ew * 0.12, cy - eh * 0.1, ew * 0.76, eh * 0.2, 3);
          ctx.fill();
        }
      }
      ctx.restore();
    });

    if (isWxrdie) {
      // 3D clay nose
      ctx.save();
      ctx.fillStyle = "rgba(160,105,70,0.35)";
      ctx.strokeStyle = "rgba(90,55,35,0.45)";
      ctx.lineWidth = 1.2;
      ctx.beginPath(); ctx.ellipse(120, 126, 8.5, 6, 0, 0, Math.PI * 2); ctx.fill(); ctx.stroke();
      ctx.restore();

      const mw = eyPreviewMode === "speak" ? 104 : 96;
      const mh = eyPreviewMode === "speak" ? 34 : 26;
      const mx = 120 - mw / 2;
      const my = 160 - mh / 2;
      ctx.save();
      rrPath(ctx, mx, my, mw, mh, 12);
      ctx.fillStyle = "#120a07";
      ctx.fill();
      ctx.lineWidth = 2;
      ctx.strokeStyle = "#2a1a12";
      ctx.stroke();
      ctx.clip();
      if (eyPreviewMode === "speak") {
        ctx.fillStyle = "#f43f5e";
        ctx.beginPath(); ctx.ellipse(120, my + mh, 20, 10, 0, 0, Math.PI * 2); ctx.fill();
      }
      ctx.fillStyle = "#fffdf7";
      for (let i = 0; i < 5; i++) {
        rrPath(ctx, mx + 9 + i * 16, my, 13, 8, 2);
        ctx.fill();
      }
      [0, 1, 3, 4].forEach((slot) => {
        rrPath(ctx, mx + 9 + slot * 16, my + mh - 7, 13, 8, 2);
        ctx.fill();
      });
      ctx.restore();
    } else if (c.show_voice_fx) {
      ctx.fillStyle = col;
      ctx.globalAlpha = 0.7;
      for (let i = -3; i <= 3; i++) {
        const bh = 6 + (3 - Math.abs(i)) * 4;
        rrPath(ctx, 120 + i * 10 - 2.5, 186 - bh / 2, 5, bh, 2.5);
        ctx.fill();
      }
      ctx.globalAlpha = 1;
    }
    if (c.show_subtitle) {
      ctx.fillStyle = "#cbd5e1";
      ctx.font = "10px sans-serif";
      ctx.textAlign = "center";
      ctx.fillText("Sẵn sàng • Chạm để mở bảng điều khiển", 120, 224);
      ctx.textAlign = "start";
    }
  }

  document.querySelectorAll(".preset-btn").forEach((b) => {
    b.addEventListener("click", () => {
      const p = EYE_PRESETS[parseInt(b.dataset.st, 10)];
      if (p) fillEyesForm(p);
    });
  });
  document.querySelectorAll(".ey-pv").forEach((b) => {
    b.addEventListener("click", () => { eyPreviewMode = b.dataset.pv; updateEyesPreview(); });
  });
  $("ey-form").querySelectorAll("input,select").forEach((el) => {
    el.addEventListener("input", updateEyesPreview);
    el.addEventListener("change", updateEyesPreview);
  });

  async function loadEyes() {
    const c = await api("/api/admin/eyes");
    fillEyesForm(c);
  }

  $("ey-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    try {
      await api("/api/admin/eyes", {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(readEyesForm())
      });
      msg("ey-msg", true, "Đã lưu & áp dụng giao diện Mắt AI lên Panel!");
    } catch (err) { msg("ey-msg", false, err.message); }
  });

  $("ey-reset-btn").addEventListener("click", async () => {
    try {
      await api("/api/admin/eyes", {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ reset: true })
      });
      await loadEyes();
      msg("ey-msg", true, "Đã khôi phục Mắt AI về mặc định.");
    } catch (err) { msg("ey-msg", false, err.message); }
  });

  document.querySelectorAll(".ey-test").forEach((b) => {
    b.addEventListener("click", async () => {
      try {
        await api("/api/admin/eyes/test", {
          method: "POST",
          headers: { "Content-Type": "application/json" },
          body: JSON.stringify({ emotion: b.dataset.emo, duration_ms: 4000 })
        });
        msg("ey-msg", true, "Đang hiển thị biểu cảm \"" + b.textContent + "\" trên Panel (4s)...");
      } catch (err) { msg("ey-msg", false, err.message); }
    });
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
    await loadEyes().catch(() => {});
    await loadFaces().catch(() => {});
    await loadLogs().catch(() => {});
    await loadSystem().catch(() => {});
  }

  // Probe existing session cookie on load
  api("/api/admin/system/info").then(() => showDash(false)).catch(() => showLogin());
})();
