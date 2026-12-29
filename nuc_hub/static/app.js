(function () {
  const DAY_NAMES = ["Thứ 2", "Thứ 3", "Thứ 4", "Thứ 5", "Thứ 6", "Thứ 7", "Chủ Nhật"];

  function $(id) { return document.getElementById(id); }

  function showMsg(el, text, cls) {
    if (!el) return;
    el.textContent = text;
    el.className = "msg show " + (cls || "ok");
  }

  function hhmmToTime(v) {
    const n = Number(v) || 0;
    const hh = String(Math.min(23, Math.floor(n / 100))).padStart(2, "0");
    const mm = String(n % 100).padStart(2, "0");
    return hh + ":" + mm;
  }

  function timeToHhmm(s) {
    const [h, m] = (s || "00:00").split(":").map(Number);
    return (h || 0) * 100 + (m || 0);
  }

  async function api(url, opts) {
    const res = await fetch(url, Object.assign({
      headers: { "Content-Type": "application/json" },
      credentials: "same-origin",
    }, opts || {}));
    let data = {};
    try { data = await res.json(); } catch (_) {}
    return { status: res.status, ok: res.ok, data };
  }

  // ---- PORTAL PAGE (/) ----
  if ($("pin-form")) {
    async function refreshPortal() {
      const r = await api("/api/status");
      if (!r.ok) return;
      const d = r.data;
      const t = (d.rtc_iso || "").split("T")[1] || d.rtc_iso || "";
      $("st-clock").textContent = t;

      const b = $("st-badge");
      if (d.lockdown) { b.textContent = "Lockdown"; b.className = "badge b-err"; }
      else if (d.allowed_now) { b.textContent = "Đang trong giờ mở cửa"; b.className = "badge b-ok"; }
      else { b.textContent = "Ngoài giờ mở cửa"; b.className = "badge b-warn"; }

      const ab = $("atom-badge");
      ab.textContent = d.atom_online ? "AtomS3R-Cam: Online" : "AtomS3R-Cam: Offline";
      ab.className = "badge " + (d.atom_online ? "b-ok" : "b-err");

      const td = d.today || {};
      $("st-hours").textContent = td.enabled
        ? ("Giờ mở cửa hôm nay: " + hhmmToTime(td.open) + " – " + hhmmToTime(td.close))
        : "Hôm nay Lab đóng cửa theo lịch.";
    }

    $("pin-form").addEventListener("submit", async (e) => {
      e.preventDefault();
      const pin = $("pin-input").value.trim();
      const r = await api("/api/door/unlock", { method: "POST", body: JSON.stringify({ pin }) });
      if (r.ok && r.data.ok) {
        showMsg($("pin-msg"), r.data.message || "Đã mở cửa!", "ok");
        $("pin-input").value = "";
      } else {
        showMsg($("pin-msg"), r.data.message || r.data.detail || "Không thể mở cửa", "err");
      }
    });

    $("bell-form").addEventListener("submit", async (e) => {
      e.preventDefault();
      const message = $("bell-input").value.trim();
      const r = await api("/api/door/bell", { method: "POST", body: JSON.stringify({ message }) });
      if (r.ok && r.data.ok) {
        showMsg($("bell-msg"), r.data.message || "Đã bấm chuông", "ok");
        $("bell-input").value = "";
      } else {
        showMsg($("bell-msg"), r.data.message || "Chưa thể bấm chuông", "warn");
      }
    });

    refreshPortal();
    setInterval(refreshPortal, 5000);
    return;
  }

  // ---- ADMIN PAGE (/admin) ----
  let previewTimer = null;
  let previewOn = false;
  let statusTimer = null;

  function applyAdminStatus(st) {
    if (!st) return;
    $("pw-warn").classList.toggle("show", !!st.must_change_admin_pass);

    const ab = $("adm-atom");
    if (st.atom_online) {
      const camTxt = st.atom_cam_ok ? "Cam OK" : "Cam ERR";
      const audTxt = st.atom_audio ? "Audio OK" : "Audio OFF";
      ab.textContent = "Atom USB: Online (" + (st.atom_port || "CDC") + " · " + camTxt + " · " + audTxt + ")";
      ab.className = "badge " + (st.atom_cam_ok ? "b-ok" : "b-warn");
    } else {
      ab.textContent = "Atom USB: Offline";
      ab.className = "badge b-err";
    }

    const sb = $("adm-sched");
    if (st.lockdown) { sb.textContent = "Lockdown"; sb.className = "badge b-err"; }
    else if (st.allowed_now) { sb.textContent = "Trong giờ mở cửa"; sb.className = "badge b-ok"; }
    else { sb.textContent = "Ngoài giờ mở cửa"; sb.className = "badge b-warn"; }
    $("adm-clock").textContent = (st.rtc_iso || "").replace("T", " ");
  }

  async function refreshAdminStatus() {
    if ($("dash-box").classList.contains("hide")) return;
    const r = await api("/api/status");
    if (r.ok && r.data) applyAdminStatus(r.data);
  }

  function renderSchedule(days, lockdown) {
    $("s-lockdown").checked = !!lockdown;
    const tb = $("sched-rows");
    tb.innerHTML = "";
    (days || []).forEach((d, idx) => {
      const tr = document.createElement("tr");
      tr.innerHTML =
        `<td>${DAY_NAMES[idx]}</td>` +
        `<td><input type="checkbox" data-i="${idx}" data-f="en" ${d.enabled ? "checked" : ""}></td>` +
        `<td><input type="time" data-i="${idx}" data-f="op" value="${hhmmToTime(d.open)}"></td>` +
        `<td><input type="time" data-i="${idx}" data-f="cl" value="${hhmmToTime(d.close)}"></td>`;
      tb.appendChild(tr);
    });
  }

  function renderFaces(faces) {
    const tb = $("face-rows");
    tb.innerHTML = "";
    if (!faces || faces.length === 0) {
      tb.innerHTML = '<tr><td colspan="3" class="muted">Chưa có khuôn mặt nào.</td></tr>';
      return;
    }
    faces.forEach((f) => {
      const tr = document.createElement("tr");
      tr.innerHTML = `<td>${f.id}</td><td>${f.name}</td><td><button type="button" class="btn-err btn-sm" data-del="${f.id}">Xóa</button></td>`;
      tb.appendChild(tr);
    });
    tb.querySelectorAll("[data-del]").forEach((btn) => {
      btn.addEventListener("click", async () => {
        const id = Number(btn.getAttribute("data-del"));
        const r = await api("/api/admin/faces/" + id, { method: "DELETE" });
        if (r.ok) {
          showMsg($("face-msg"), "Đã xóa khuôn mặt #" + id, "ok");
          loadFaces();
        } else {
          showMsg($("face-msg"), "Xóa thất bại: " + (r.data.error || r.status), "err");
        }
      });
    });
  }

  async function loadFaces() {
    const r = await api("/api/admin/faces");
    if (r.ok) renderFaces(r.data.faces);
  }

  async function loadLogs() {
    const r = await api("/api/admin/logs");
    if (!r.ok) return;
    const tb = $("log-rows");
    tb.innerHTML = "";
    (r.data.entries || []).forEach((e) => {
      const tr = document.createElement("tr");
      tr.innerHTML = `<td>${e.ts}</td><td>${e.actor}</td><td>${e.method}</td><td>${e.result}</td><td>${e.detail}</td>`;
      tb.appendChild(tr);
    });
  }

  async function loadOverview() {
    const r = await api("/api/admin/overview");
    if (r.status === 401) {
      $("login-box").classList.remove("hide");
      $("dash-box").classList.add("hide");
      $("logout-btn").classList.add("hide");
      return false;
    }
    if (!r.ok) return false;
    $("login-box").classList.add("hide");
    $("dash-box").classList.remove("hide");
    $("logout-btn").classList.remove("hide");

    const d = r.data;
    applyAdminStatus(d.status || {});

    renderSchedule(d.schedule, d.lockdown);
    if (d.relay) {
      $("r-gpio").value = String(d.relay.gpio);
      $("r-lvl").value = String(d.relay.active_level);
      $("r-pulse").value = String(d.relay.pulse_ms);
    }
    if (d.face) {
      $("f-auto").checked = !!d.face.auto_unlock;
      if ($("f-any")) $("f-any").checked = d.face.any_face_unlock !== false;
      if ($("f-frontal")) $("f-frontal").checked = d.face.require_frontal !== false;
      $("f-conf").value = String(d.face.min_conf);
      if ($("f-dwell")) $("f-dwell").value = String(d.face.dwell_ms ?? 1500);
      if ($("f-minsize")) $("f-minsize").value = String(d.face.min_face_pct ?? 25);
      $("f-cool").value = String(d.face.cooldown_ms);
      $("f-rot").value = String(d.face.cam_rot_deg);
    }
    if (d.atom && typeof d.atom.vol === "number" && $("atom-vol")) {
      $("atom-vol").value = String(d.atom.vol);
    }
    $("dev-tok").value = d.device_token || "";
    loadFaces();
    loadLogs();
    if (!statusTimer) statusTimer = setInterval(refreshAdminStatus, 4000);
    return true;
  }

  document.querySelectorAll(".tab").forEach((t) => {
    t.addEventListener("click", () => {
      document.querySelectorAll(".tab").forEach((x) => x.classList.remove("active"));
      document.querySelectorAll(".pane").forEach((x) => x.classList.remove("active"));
      t.classList.add("active");
      $(t.getAttribute("data-tab")).classList.add("active");
    });
  });

  $("login-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    const r = await api("/api/admin/login", {
      method: "POST",
      body: JSON.stringify({ user: $("lg-user").value.trim(), password: $("lg-pass").value }),
    });
    if (r.ok && r.data.ok) {
      $("lg-pass").value = "";
      loadOverview();
    } else {
      showMsg($("lg-msg"), r.data.message || "Đăng nhập thất bại", "err");
    }
  });

  $("logout-btn").addEventListener("click", async () => {
    await api("/api/admin/logout", { method: "POST" });
    loadOverview();
  });

  $("override-btn").addEventListener("click", async () => {
    const r = await api("/api/admin/door/unlock", { method: "POST" });
    if (r.ok && r.data.ok) {
      showMsg($("quick-msg"), "Đã kích mở cửa (" + (r.data.pulse_ms / 1000).toFixed(1) + "s tự tắt)", "ok");
      loadLogs();
    } else {
      showMsg($("quick-msg"), "Không mở được: " + (r.data.error || "atom_offline"), "err");
      refreshAdminStatus();
    }
  });

  $("lock-btn").addEventListener("click", async () => {
    const r = await api("/api/admin/door/lock", { method: "POST" });
    if (r.ok && r.data.ok) {
      showMsg($("quick-msg"), "Đã gửi lệnh ngắt Relay", "ok");
    } else {
      showMsg($("quick-msg"), "Không ngắt được: " + (r.data.error || "atom_offline"), "err");
      refreshAdminStatus();
    }
  });

  $("sched-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    const days = [];
    for (let i = 0; i < 7; i++) {
      const en = document.querySelector(`[data-i="${i}"][data-f="en"]`).checked;
      const op = timeToHhmm(document.querySelector(`[data-i="${i}"][data-f="op"]`).value);
      const cl = timeToHhmm(document.querySelector(`[data-i="${i}"][data-f="cl"]`).value);
      days.push({ enabled: en, open: op, close: cl });
    }
    const r = await api("/api/admin/schedule", {
      method: "POST",
      body: JSON.stringify({ lockdown: $("s-lockdown").checked, days }),
    });
    showMsg($("sched-msg"), r.ok ? "Đã lưu lịch & đồng bộ xuống AtomS3R-Cam" : (r.data.detail || "Lỗi"), r.ok ? "ok" : "err");
  });

  $("relay-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    const r = await api("/api/admin/relay", {
      method: "POST",
      body: JSON.stringify({
        gpio: Number($("r-gpio").value),
        active_level: Number($("r-lvl").value),
        pulse_ms: Number($("r-pulse").value),
      }),
    });
    showMsg($("sched-msg"), r.ok ? "Đã lưu cấu hình Relay & đồng bộ xuống Atom" : (r.data.detail || "Lỗi"), r.ok ? "ok" : "err");
  });

  $("face-pol-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    const r = await api("/api/admin/face/policy", {
      method: "POST",
      body: JSON.stringify({
        auto_unlock: $("f-auto").checked,
        any_face_unlock: $("f-any") ? $("f-any").checked : true,
        require_frontal: $("f-frontal") ? $("f-frontal").checked : true,
        min_conf: Number($("f-conf").value),
        dwell_ms: $("f-dwell") ? Number($("f-dwell").value) : 1500,
        min_face_pct: $("f-minsize") ? Number($("f-minsize").value) : 25,
        cooldown_ms: Number($("f-cool").value),
        cam_rot_deg: Number($("f-rot").value),
      }),
    });
    showMsg($("face-msg"), r.ok ? "Đã cập nhật thuật toán nhận diện xuống Atom" : (r.data.detail || "Lỗi"), r.ok ? "ok" : "err");
  });

  function setPreviewLoop(on) {
    previewOn = on;
    const img = $("cam-preview");
    if (previewTimer) { clearInterval(previewTimer); previewTimer = null; }
    if (on) {
      img.classList.remove("hide");
      previewTimer = setInterval(() => {
        img.src = "/api/admin/faces/preview.jpg?t=" + Date.now();
      }, 250);
    } else {
      img.classList.add("hide");
    }
  }

  $("preview-btn").addEventListener("click", async () => {
    const next = !previewOn;
    const r = await api("/api/admin/faces/preview", { method: "POST", body: JSON.stringify({ on: next }) });
    if (r.ok) setPreviewLoop(next);
  });

  $("enroll-btn").addEventListener("click", async () => {
    const name = $("enroll-name").value.trim();
    if (!name) return showMsg($("face-msg"), "Nhập tên thành viên trước khi đăng ký", "warn");
    showMsg($("face-msg"), "Đang lấy mẫu khuôn mặt (nhìn vào AtomS3R-Cam trong 15s)...", "warn");
    setPreviewLoop(true);
    const r = await api("/api/admin/faces/enroll", { method: "POST", body: JSON.stringify({ name }) });
    setPreviewLoop(false);
    if (r.ok && r.data.ok) {
      showMsg($("face-msg"), "Đã đăng ký thành công: #" + r.data.id + " " + r.data.name, "ok");
      $("enroll-name").value = "";
      loadFaces();
    } else {
      showMsg($("face-msg"), "Đăng ký thất bại: " + (r.data.error || r.data.detail || "timeout"), "err");
    }
  });

  $("pin-set-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    const r = await api("/api/admin/security/pin", { method: "POST", body: JSON.stringify({ pin: $("new-pin").value }) });
    showMsg($("sec-msg"), r.ok ? "Đã cập nhật mã PIN thành viên" : (r.data.detail || "Lỗi"), r.ok ? "ok" : "err");
    if (r.ok) $("new-pin").value = "";
  });

  $("pass-set-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    const r = await api("/api/admin/security/password", { method: "POST", body: JSON.stringify({ password: $("new-pass").value }) });
    showMsg($("sec-msg"), r.ok ? "Đã đổi mật khẩu Admin" : (r.data.detail || "Lỗi"), r.ok ? "ok" : "err");
    if (r.ok) { $("new-pass").value = ""; $("pw-warn").classList.remove("show"); }
  });

  $("tok-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    const r = await api("/api/admin/security/device-token", { method: "POST", body: JSON.stringify({ token: $("dev-tok").value }) });
    showMsg($("sec-msg"), r.ok ? "Đã cập nhật Device Token đồng bộ M5" : (r.data.detail || "Lỗi"), r.ok ? "ok" : "err");
  });

  $("logs-refresh").addEventListener("click", loadLogs);
  $("logs-clear").addEventListener("click", async () => {
    await api("/api/admin/logs", { method: "DELETE" });
    loadLogs();
  });

  loadOverview();

  // ---- Atomic Echo Base: TTS Speak, Volume & 2-Way Browser Intercom ----
  async function speakOutside(text) {
    if (!text) return;
    const r = await api("/api/admin/audio/speak", { method: "POST", body: JSON.stringify({ text }) });
    showMsg($("audio-msg"), r.ok ? ("Đã phát: " + text) : "Phát âm thanh thất bại", r.ok ? "ok" : "err");
  }
  if ($("say-btn")) {
    $("say-btn").addEventListener("click", () => {
      const t = $("say-text").value.trim();
      if (t) { speakOutside(t); $("say-text").value = ""; }
    });
  }
  if ($("quick-say-1")) $("quick-say-1").addEventListener("click", () => speakOutside("Đợi một chút, mình ra mở cửa ngay!"));
  if ($("quick-say-2")) $("quick-say-2").addEventListener("click", () => speakOutside("Vui lòng để đồ trước cửa, xin cảm ơn!"));
  if ($("vol-btn")) {
    $("vol-btn").addEventListener("click", async () => {
      const v = parseInt($("atom-vol").value, 10) || 85;
      const r = await api("/api/admin/audio/volume", { method: "POST", body: JSON.stringify({ volume: v }) });
      showMsg($("audio-msg"), r.ok ? ("Đã chỉnh âm lượng loa cửa: " + v + "%") : "Lỗi chỉnh âm lượng", r.ok ? "ok" : "err");
    });
  }

  let icWs = null, icCtx = null, icStream = null, icProc = null, icNextTime = 0;
  async function stopIntercom() {
    if (icWs) { try { icWs.close(); } catch (_) {} icWs = null; }
    if (icProc) { try { icProc.disconnect(); } catch (_) {} icProc = null; }
    if (icStream) { icStream.getTracks().forEach((t) => t.stop()); icStream = null; }
    if (icCtx) { try { await icCtx.close(); } catch (_) {} icCtx = null; }
    if ($("intercom-btn")) {
      $("intercom-btn").textContent = "Bật Đàm thoại 2 chiều";
      $("intercom-btn").className = "btn-ok";
    }
  }
  async function startIntercom() {
    const proto = location.protocol === "https:" ? "wss://" : "ws://";
    icWs = new WebSocket(proto + location.host + "/ws/intercom");
    icWs.binaryType = "arraybuffer";
    icCtx = new (window.AudioContext || window.webkitAudioContext)({ sampleRate: 16000 });
    icNextTime = icCtx.currentTime;
    icWs.onmessage = (ev) => {
      if (!(ev.data instanceof ArrayBuffer) || !icCtx) return;
      const i16 = new Int16Array(ev.data);
      const buf = icCtx.createBuffer(1, i16.length, 16000);
      const ch = buf.getChannelData(0);
      for (let i = 0; i < i16.length; i++) ch[i] = i16[i] / 32768.0;
      const src = icCtx.createBufferSource();
      src.buffer = buf;
      src.connect(icCtx.destination);
      const now = icCtx.currentTime;
      if (icNextTime < now) icNextTime = now + 0.04;
      src.start(icNextTime);
      icNextTime += buf.duration;
    };
    icWs.onerror = () => showMsg($("audio-msg"), "Lỗi kết nối WebSocket đàm thoại 2 chiều", "err");
    icWs.onclose = () => stopIntercom();
    try {
      icStream = await navigator.mediaDevices.getUserMedia({ audio: { sampleRate: 16000, channelCount: 1, echoCancellation: true, noiseSuppression: true } });
      const micSrc = icCtx.createMediaStreamSource(icStream);
      icProc = icCtx.createScriptProcessor(1024, 1, 1);
      icProc.onaudioprocess = (e) => {
        if (!icWs || icWs.readyState !== 1) return;
        const f32 = e.inputBuffer.getChannelData(0);
        const i16 = new Int16Array(f32.length);
        for (let i = 0; i < f32.length; i++) {
          const s = Math.max(-1, Math.min(1, f32[i]));
          i16[i] = s < 0 ? s * 32768 : s * 32767;
        }
        icWs.send(i16.buffer);
      };
      micSrc.connect(icProc);
      icProc.connect(icCtx.destination);
    } catch (_) {
      showMsg($("audio-msg"), "Đang nghe ngoài cửa (trình duyệt cần HTTPS để bật Mic)", "ok");
    }
    $("intercom-btn").textContent = "Tắt Đàm thoại 2 chiều";
    $("intercom-btn").className = "btn-err";
    showMsg($("audio-msg"), "Đang kết nối đàm thoại 2 chiều với Atom ngoài cửa...", "ok");
  }
  if ($("intercom-btn")) {
    $("intercom-btn").addEventListener("click", () => {
      if (icWs) stopIntercom(); else startIntercom();
    });
  }
})();
