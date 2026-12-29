"""Intel NUC Smart Lab Door Hub — Tailscale Funnel Web App + USB Atom Bridge + M5 Desk Sync API."""

from __future__ import annotations

import asyncio
import logging
import os
from contextlib import asynccontextmanager
from pathlib import Path
from typing import Any

from fastapi import Cookie, FastAPI, Header, HTTPException, Request, Response, WebSocket, WebSocketDisconnect
from fastapi.responses import FileResponse, JSONResponse, PlainTextResponse
from fastapi.staticfiles import StaticFiles
from pydantic import BaseModel

from atom_bridge import AtomSerialBridge
from config import HubStore
from music import Music, News
from voice_engine import VoiceEngine

logging.basicConfig(level=logging.INFO, format="%(asctime)s [%(levelname)s] %(name)s: %(message)s")
logger = logging.getLogger("nuc_hub")

STATIC_DIR = Path(__file__).resolve().parent / "static"
COOKIE_NAME = "door_hub_sid"

store = HubStore()
music = Music()
news = News()


def _on_atom_event(evt: dict[str, Any]) -> None:
    kind = evt.get("evt")
    if kind == "door_unlock":
        src = str(evt.get("src", "atom"))
        actor = str(evt.get("actor", src))
        pms = int(evt.get("pulse_ms", 3000))
        if src == "face":
            conf = evt.get("conf", 0.0)
            detail = f"Khuôn mặt khớp ({conf:.2f}) — Relay {pms}ms"
            store.append_log(actor, "face", "unlock_ok", detail)
            store.record_event("face_unlock", actor, detail)
            voice.greet_member(actor)
        elif src == "face_any":
            detail = f"Phát hiện khuôn mặt trong giờ lab — Relay {pms}ms"
            store.append_log("Khách (Giờ lab)", "face_any", "unlock_ok", detail)
            store.record_event("face_unlock", "Khách (Giờ lab)", detail)
            voice.announce_remote_unlock()
    elif kind == "door_denied":
        actor = str(evt.get("actor", "face"))
        reason = str(evt.get("reason", "denied"))
        store.append_log(actor, "face", f"denied_{reason}", f"Từ chối mở cửa ({reason})")
        store.record_event("face_denied", actor, f"Bị từ chối: {reason}")
        voice.announce_denied(reason)
    elif kind == "unknown":
        # Gently remind unrecognized visitors if outside or standing in front of camera
        allowed, _today, _reason = store.evaluate_schedule()
        if not allowed:
            voice.announce_security_alert("Đang ngoài giờ mở cửa, khu vực được giám sát.")
        else:
            voice.announce_unknown_face()
    elif kind == "voice_trigger":
        voice.trigger_voice_doorbell(duration_sec=4.0)


def _on_doorbell_voice(msg: str) -> None:
    store.append_log("Khách ngoài cửa", "voice_bell", "bell", msg)
    store.record_event("bell", "Khách ngoài cửa (Giọng nói)", msg)


bridge = AtomSerialBridge(
    port_setting=store.get_config().get("atom_port", "auto"),
    on_event=_on_atom_event,
    policy_provider=store.build_atom_policy_cmd,
    tz_provider=lambda: int(store.get_config().get("tz_offset_min", 420)),
    rot_provider=lambda: int(store.get_config().get("face", {}).get("cam_rot_deg", 90)),
)

voice = VoiceEngine(
    bridge=bridge,
    data_dir=Path(os.environ.get("DOOR_HUB_DATA_DIR", str(Path(__file__).resolve().parent / "data"))),
    on_doorbell_voice=_on_doorbell_voice,
)
bridge.set_on_mic_pcm(voice.on_atom_mic_pcm)


@asynccontextmanager
async def lifespan(_app: FastAPI):
    voice.start()
    bridge.start()
    yield
    await music.stop()
    bridge.stop()
    voice.stop()


app = FastAPI(title="ACLAB NUC Door Hub", version="2.0.0", lifespan=lifespan)
if STATIC_DIR.is_dir():
    app.mount("/static", StaticFiles(directory=str(STATIC_DIR)), name="static")


def _client_ip(req: Request) -> str:
    fwd = req.headers.get("x-forwarded-for")
    if fwd:
        return fwd.split(",")[0].strip()
    return req.client.host if req.client else "0.0.0.0"


def _require_admin(sid: str | None) -> str:
    user = store.validate_session(sid)
    if not user:
        raise HTTPException(status_code=401, detail="Phiên đăng nhập hết hạn hoặc không hợp lệ")
    return user


def _require_device(x_device_token: str | None) -> None:
    if not store.verify_device_token(x_device_token):
        raise HTTPException(status_code=401, detail="Invalid X-Device-Token")


def _status_payload() -> dict[str, Any]:
    cfg = store.get_config()
    allowed, today, reason = store.evaluate_schedule()
    atom = bridge.get_atom_status()
    seq, last_evt = store.get_last_event()
    return {
        "ok": True,
        "rtc_iso": store.now_iso(),
        "allowed_now": allowed,
        "reason": reason,
        "lockdown": bool(cfg["lockdown"]),
        "today": today,
        "pin_configured": bool(cfg["pin_configured"]),
        "must_change_admin_pass": bool(cfg["must_change_admin_pass"]),
        "atom_online": atom["online"],
        "atom_port": atom["port"],
        "atom_fw": atom["fw"],
        "atom_cam_ok": bool((atom.get("raw") or {}).get("cam_ok", False)),
        "atom_audio": bool((atom.get("raw") or {}).get("audio_ok", False)),
        "intercom_active": voice.has_intercom_clients(),
        "enrolled_faces": atom["faces_count"],
        "relay": cfg["relay"],
        "face": cfg["face"],
        "event_seq": seq,
        "last_event": last_evt,
    }


# ---- HTML Routes (served via Tailscale Funnel & LAN) ----
@app.get("/")
def serve_portal():
    return FileResponse(STATIC_DIR / "index.html")


@app.get("/admin")
def serve_admin():
    return FileResponse(STATIC_DIR / "admin.html")


# ---- Public Member & Guest API ----
class PinRequest(BaseModel):
    pin: str


class BellRequest(BaseModel):
    message: str = ""


@app.get("/api/status")
def api_status():
    return _status_payload()


@app.post("/api/door/unlock")
def api_member_unlock(body: PinRequest, req: Request):
    ip = _client_ip(req)
    rem = store.check_rate_limit(f"pin:{ip}")
    if rem > 0:
        return JSONResponse(
            status_code=429,
            content={"ok": False, "error": "rate_limited", "lockout_sec": rem, "message": f"Thử lại sau {rem}s"},
        )

    ok_pin, pin_state = store.verify_pin(body.pin)
    if pin_state == "pin_not_set":
        return JSONResponse(status_code=400, content={"ok": False, "error": "pin_not_set", "message": "Admin chưa cài đặt mã PIN"})
    if not ok_pin:
        lock_sec = store.record_auth_failure(f"pin:{ip}")
        store.append_log(ip, "pin_funnel", "bad_pin", "Sai mã PIN")
        if lock_sec > 0:
            voice.announce_security_alert()
        return JSONResponse(
            status_code=401,
            content={"ok": False, "error": "bad_pin", "lockout_sec": lock_sec, "message": "Mã PIN không đúng"},
        )

    store.clear_auth_failures(f"pin:{ip}")
    allowed, _today, reason = store.evaluate_schedule()
    if not allowed:
        store.append_log(ip, "pin_funnel", f"denied_{reason}", f"Từ chối mở từ xa ({reason})")
        msg = "Hệ thống đang Lockdown" if reason == "lockdown" else "Đang ngoài khung giờ mở cửa"
        return JSONResponse(status_code=403, content={"ok": False, "error": reason, "message": msg})

    pulse_ms = int(store.get_config()["relay"]["pulse_ms"])
    ok_atom, res = bridge.unlock(pulse_ms=pulse_ms, src="funnel_pin", actor=ip)
    if not ok_atom:
        store.append_log(ip, "pin_funnel", "atom_err", str(res.get("error", "offline")))
        return JSONResponse(
            status_code=503,
            content={"ok": False, "error": res.get("error", "atom_offline"), "message": "AtomS3R-Cam không phản hồi"},
        )

    store.append_log(ip, "pin_funnel", "unlock_ok", f"Mở cửa từ xa (Relay {pulse_ms}ms)")
    store.record_event("remote_unlock", "Thành viên (Funnel)", f"Mở cửa bằng PIN ({pulse_ms}ms)")
    voice.announce_remote_unlock()
    return {"ok": True, "pulse_ms": pulse_ms, "message": f"Đã mở cửa ({pulse_ms/1000:.1f}s tự đóng)"}


@app.post("/api/door/bell")
def api_ring_bell(body: BellRequest, req: Request):
    ok, wait_sec = store.ring_bell(_client_ip(req), body.message.strip())
    if not ok:
        return JSONResponse(
            status_code=429,
            content={"ok": False, "error": "cooldown", "message": f"Vui lòng đợi {wait_sec}s"},
        )
    return {"ok": True, "message": "Đã gửi chuông lên màn hình M5 tại bàn"}


# ---- Admin Auth & Management API ----
class LoginRequest(BaseModel):
    user: str
    password: str


class ScheduleDayModel(BaseModel):
    enabled: bool
    open: int
    close: int


class ScheduleUpdateRequest(BaseModel):
    lockdown: bool
    days: list[ScheduleDayModel]


class RelayUpdateRequest(BaseModel):
    gpio: int
    active_level: int
    pulse_ms: int


class FacePolicyRequest(BaseModel):
    auto_unlock: bool | None = None
    any_face_unlock: bool | None = None
    cooldown_ms: int | None = None
    min_conf: float | None = None
    cam_rot_deg: int | None = None
    dwell_ms: int | None = None
    min_face_pct: int | None = None
    require_frontal: bool | None = None


class FaceEnrollRequest(BaseModel):
    name: str


class PreviewToggleRequest(BaseModel):
    on: bool


class ChangePinRequest(BaseModel):
    pin: str


class ChangeAdminPassRequest(BaseModel):
    password: str


class ChangeDeviceTokenRequest(BaseModel):
    token: str


@app.post("/api/admin/login")
def api_admin_login(body: LoginRequest, req: Request, resp: Response):
    sid, lock_sec, must_change = store.admin_login(body.user, body.password, _client_ip(req))
    if not sid:
        status = 429 if lock_sec > 0 else 401
        return JSONResponse(
            status_code=status,
            content={"ok": False, "lockout_sec": lock_sec, "message": "Sai tài khoản/mật khẩu hoặc đang bị khóa"},
        )
    is_https = req.headers.get("x-forwarded-proto", req.url.scheme) == "https"
    resp.set_cookie(
        key=COOKIE_NAME,
        value=sid,
        httponly=True,
        samesite="lax",
        secure=is_https,
        max_age=12 * 3600,
    )
    return {"ok": True, "must_change_admin_pass": must_change}


@app.post("/api/admin/logout")
def api_admin_logout(resp: Response, door_hub_sid: str | None = Cookie(default=None)):
    store.logout_session(door_hub_sid)
    resp.delete_cookie(COOKIE_NAME)
    return {"ok": True}


@app.get("/api/admin/overview")
def api_admin_overview(door_hub_sid: str | None = Cookie(default=None)):
    _require_admin(door_hub_sid)
    cfg = store.get_config()
    return {
        "ok": True,
        "status": _status_payload(),
        "schedule": cfg["schedule"],
        "lockdown": cfg["lockdown"],
        "relay": cfg["relay"],
        "face": cfg["face"],
        "device_token": cfg["device_token"],
        "atom": bridge.get_atom_status(),
    }


@app.post("/api/admin/door/unlock")
def api_admin_unlock(door_hub_sid: str | None = Cookie(default=None)):
    user = _require_admin(door_hub_sid)
    pulse_ms = int(store.get_config()["relay"]["pulse_ms"])
    ok_atom, res = bridge.unlock(pulse_ms=pulse_ms, src="admin_funnel", actor=user)
    if not ok_atom:
        return JSONResponse(status_code=503, content={"ok": False, "error": res.get("error", "atom_offline")})
    store.append_log(user, "admin_funnel", "unlock_ok", f"Admin mở từ xa ({pulse_ms}ms)")
    store.record_event("remote_unlock", f"Admin ({user})", f"Mở cửa từ xa ({pulse_ms}ms)")
    voice.announce_remote_unlock()
    return {"ok": True, "pulse_ms": pulse_ms}


@app.post("/api/admin/door/lock")
def api_admin_lock(door_hub_sid: str | None = Cookie(default=None)):
    user = _require_admin(door_hub_sid)
    ok_atom = bridge.lock()
    if not ok_atom:
        store.append_log(user, "admin_funnel", "atom_err", "Ngắt relay thất bại (atom_offline)")
        return JSONResponse(status_code=503, content={"ok": False, "error": "atom_offline"})
    store.append_log(user, "admin_funnel", "lock", "Ngắt relay ngay lập tức")
    return {"ok": True}


@app.post("/api/admin/schedule")
def api_admin_schedule(body: ScheduleUpdateRequest, door_hub_sid: str | None = Cookie(default=None)):
    user = _require_admin(door_hub_sid)
    try:
        store.update_schedule([d.model_dump() for d in body.days], body.lockdown)
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    synced = bridge.sync_time_and_policy()
    store.append_log(user, "admin_cfg", "schedule", f"Cập nhật lịch (lockdown={body.lockdown})")
    return {"ok": True, "atom_synced": synced}


@app.post("/api/admin/relay")
def api_admin_relay(body: RelayUpdateRequest, door_hub_sid: str | None = Cookie(default=None)):
    user = _require_admin(door_hub_sid)
    try:
        store.update_relay(body.gpio, body.active_level, body.pulse_ms)
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    synced = bridge.sync_time_and_policy()
    store.append_log(user, "admin_cfg", "relay", f"GPIO={body.gpio}, active={body.active_level}, pulse={body.pulse_ms}ms")
    return {"ok": True, "atom_synced": synced}


@app.post("/api/admin/face/policy")
def api_admin_face_policy(body: FacePolicyRequest, door_hub_sid: str | None = Cookie(default=None)):
    _require_admin(door_hub_sid)
    try:
        store.update_face_policy(
            body.auto_unlock,
            body.any_face_unlock,
            body.cooldown_ms,
            body.min_conf,
            body.cam_rot_deg,
            body.dwell_ms,
            body.min_face_pct,
            body.require_frontal,
        )
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    if body.cam_rot_deg is not None:
        bridge.set_rotation(body.cam_rot_deg)
    synced = bridge.sync_time_and_policy()
    return {"ok": True, "atom_synced": synced}


@app.get("/api/admin/faces")
def api_admin_faces(door_hub_sid: str | None = Cookie(default=None)):
    _require_admin(door_hub_sid)
    faces = bridge.refresh_faces()
    return {"ok": True, "online": bridge.is_online(), "faces": faces}


@app.post("/api/admin/faces/enroll")
def api_admin_face_enroll(body: FaceEnrollRequest, door_hub_sid: str | None = Cookie(default=None)):
    user = _require_admin(door_hub_sid)
    name = body.name.strip()
    if not name:
        raise HTTPException(status_code=400, detail="Tên thành viên không được trống")
    res = bridge.enroll_face(name)
    if res.get("ok"):
        store.append_log(user, "face_admin", "enrolled", f"Thêm mặt #{res.get('id')} {name}")
        return {"ok": True, "id": res.get("id"), "name": name}
    return JSONResponse(status_code=400, content={"ok": False, "error": res.get("err", "enroll_failed")})


@app.delete("/api/admin/faces/{face_id}")
def api_admin_face_delete(face_id: int, door_hub_sid: str | None = Cookie(default=None)):
    user = _require_admin(door_hub_sid)
    res = bridge.delete_face(face_id)
    if res.get("ok"):
        store.append_log(user, "face_admin", "deleted", f"Xóa mặt #{face_id}")
        return {"ok": True, "id": face_id}
    return JSONResponse(status_code=400, content={"ok": False, "error": res.get("err", "delete_failed")})


@app.post("/api/admin/faces/preview")
def api_admin_face_preview_toggle(body: PreviewToggleRequest, door_hub_sid: str | None = Cookie(default=None)):
    _require_admin(door_hub_sid)
    ok = bridge.set_preview(body.on)
    return {"ok": ok, "on": body.on}


@app.get("/api/admin/faces/preview.jpg")
def api_admin_face_preview_jpg(door_hub_sid: str | None = Cookie(default=None)):
    _require_admin(door_hub_sid)
    jpg = bridge.get_latest_preview_jpeg()
    if not jpg:
        raise HTTPException(status_code=404, detail="Chưa có khung hình preview")
    return Response(content=jpg, media_type="image/jpeg", headers={"Cache-Control": "no-store"})


@app.post("/api/admin/security/pin")
def api_admin_set_pin(body: ChangePinRequest, door_hub_sid: str | None = Cookie(default=None)):
    user = _require_admin(door_hub_sid)
    try:
        store.set_member_pin(body.pin)
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    store.append_log(user, "admin_sec", "pin_changed", "Cập nhật PIN thành viên")
    return {"ok": True}


@app.post("/api/admin/security/password")
def api_admin_set_password(body: ChangeAdminPassRequest, door_hub_sid: str | None = Cookie(default=None)):
    user = _require_admin(door_hub_sid)
    try:
        store.set_admin_password(body.password)
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    store.append_log(user, "admin_sec", "pass_changed", "Đổi mật khẩu Admin")
    return {"ok": True}


@app.post("/api/admin/security/device-token")
def api_admin_set_device_token(body: ChangeDeviceTokenRequest, door_hub_sid: str | None = Cookie(default=None)):
    user = _require_admin(door_hub_sid)
    try:
        store.set_device_token(body.token)
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    store.append_log(user, "admin_sec", "token_changed", "Đổi Device Token đồng bộ M5")
    return {"ok": True}


@app.get("/api/admin/logs")
def api_admin_logs(door_hub_sid: str | None = Cookie(default=None)):
    _require_admin(door_hub_sid)
    return {"ok": True, "entries": store.get_logs(100)}


@app.get("/api/admin/logs.csv")
def api_admin_logs_csv(door_hub_sid: str | None = Cookie(default=None)):
    _require_admin(door_hub_sid)
    return PlainTextResponse(
        content=store.export_logs_csv(),
        media_type="text/csv; charset=utf-8",
        headers={"Content-Disposition": "attachment; filename=door_logs.csv"},
    )


@app.delete("/api/admin/logs")
def api_admin_logs_clear(door_hub_sid: str | None = Cookie(default=None)):
    _require_admin(door_hub_sid)
    store.clear_logs()
    return {"ok": True}


# ---- LAN Sync API for M5Stack Core2 (Desk Brain Controller) ----
class DeviceUnlockRequest(BaseModel):
    actor: str = "m5_desk"
    pulse_ms: int = 0


@app.get("/api/device/status")
def api_device_status(x_device_token: str | None = Header(default=None)):
    _require_device(x_device_token)
    cfg = store.get_config()
    st = _status_payload()
    st["schedule"] = cfg["schedule"]
    return st


@app.post("/api/device/unlock")
def api_device_unlock(body: DeviceUnlockRequest, x_device_token: str | None = Header(default=None)):
    _require_device(x_device_token)
    default_pulse = int(store.get_config()["relay"]["pulse_ms"])
    pulse_ms = max(300, min(10000, body.pulse_ms)) if body.pulse_ms > 0 else default_pulse
    ok_atom, res = bridge.unlock(pulse_ms=pulse_ms, src="m5_desk", actor=body.actor)
    if not ok_atom:
        store.append_log(body.actor, "m5_desk", "atom_err", str(res.get("error", "offline")))
        return JSONResponse(status_code=503, content={"ok": False, "error": res.get("error", "atom_offline")})
    store.append_log(body.actor, "m5_desk", "unlock_ok", f"Mở từ bàn M5 (Relay {pulse_ms}ms)")
    store.record_event("m5_unlock", body.actor, f"Mở cửa từ bàn M5 ({pulse_ms}ms)")
    voice.announce_remote_unlock()
    return {"ok": True, "pulse_ms": pulse_ms}


@app.post("/api/device/lock")
def api_device_lock(x_device_token: str | None = Header(default=None)):
    _require_device(x_device_token)
    ok = bridge.lock()
    if not ok:
        store.append_log("m5_desk", "m5_desk", "atom_err", "Ngắt relay thất bại (atom_offline)")
        return JSONResponse(status_code=503, content={"ok": False, "error": "atom_offline"})
    store.append_log("m5_desk", "m5_desk", "lock", "Ngắt relay từ M5")
    return {"ok": True}


@app.post("/api/device/schedule")
def api_device_schedule(body: ScheduleUpdateRequest, x_device_token: str | None = Header(default=None)):
    _require_device(x_device_token)
    try:
        store.update_schedule([d.model_dump() for d in body.days], body.lockdown)
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    synced = bridge.sync_time_and_policy()
    store.append_log("m5_desk", "m5_sync", "schedule", f"M5 đồng bộ lịch (lockdown={body.lockdown})")
    return {"ok": True, "atom_synced": synced}


@app.post("/api/device/relay")
def api_device_relay(body: RelayUpdateRequest, x_device_token: str | None = Header(default=None)):
    _require_device(x_device_token)
    try:
        store.update_relay(body.gpio, body.active_level, body.pulse_ms)
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    synced = bridge.sync_time_and_policy()
    store.append_log("m5_desk", "m5_sync", "relay", f"M5 đồng bộ relay GPIO={body.gpio}, pulse={body.pulse_ms}ms")
    return {"ok": True, "atom_synced": synced}


# ---- Audio, TTS Announcements, Voice Doorbell & 2-Way Intercom ----
class SpeakRequest(BaseModel):
    text: str


class VolumeRequest(BaseModel):
    volume: int


class ChimeRequest(BaseModel):
    kind: str = "unlock"


@app.post("/api/admin/audio/speak")
def api_admin_audio_speak(body: SpeakRequest, door_hub_sid: str | None = Cookie(default=None)):
    _require_admin(door_hub_sid)
    txt = body.text.strip()
    if not txt:
        raise HTTPException(status_code=400, detail="Nội dung trống")
    voice.speak_async(txt)
    return {"ok": True}


@app.post("/api/admin/audio/volume")
def api_admin_audio_volume(body: VolumeRequest, door_hub_sid: str | None = Cookie(default=None)):
    _require_admin(door_hub_sid)
    ok = bridge.set_volume(body.volume)
    return {"ok": ok, "volume": max(0, min(100, body.volume))}


@app.post("/api/admin/audio/chime")
def api_admin_audio_chime(body: ChimeRequest, door_hub_sid: str | None = Cookie(default=None)):
    _require_admin(door_hub_sid)
    ok = bridge.play_chime(body.kind)
    return {"ok": ok}


class MusicFindBody(BaseModel):
    query: str = ""
    played: list[str] = []


@app.post("/api/device/music/find")
async def device_music_find(body: MusicFindBody, x_device_token: str | None = Header(None)) -> dict[str, Any]:
    """Start looking for a song; without a query, for one related to the last of those played."""
    _require_device(x_device_token)
    try:
        return music.find(body.query, body.played).info()
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from None


@app.get("/api/device/music/{track}")
async def device_music_info(track: str, wait: float = 0, x_device_token: str | None = Header(None)) -> dict[str, Any]:
    _require_device(x_device_token)
    found = music.get(track)
    if not found:
        raise HTTPException(status_code=404, detail="Bài này không còn trên NUC")
    await found.wait(min(max(wait, 0), 10))
    return found.info()


@app.get("/api/device/music/{track}/pcm")
async def device_music_pcm(track: str, start: int = 0, count: int = 32000,
                           x_device_token: str | None = Header(None)) -> Response:
    """At most `count` samples from sample `start` on: 16 kHz mono PCM16. 202 = not there yet, 204 = the song is over."""
    _require_device(x_device_token)
    found = music.get(track)
    if not found or start < 0 or found.state == "failed" or not found.has(2 * start):
        raise HTTPException(status_code=404, detail="Bài này không còn trên NUC")
    sound = await found.sound(2 * start, 2 * min(max(count, 1), 160000), wait=1)
    if not sound:
        return Response(status_code=204 if sound is None else 202)
    return Response(sound, media_type="application/octet-stream")


@app.post("/api/device/music/{track}/stop")
async def device_music_stop(track: str, x_device_token: str | None = Header(None)) -> dict[str, Any]:
    _require_device(x_device_token)
    music.drop(track)
    return {"ok": True}


@app.get("/api/device/news")
async def device_news(x_device_token: str | None = Header(None)) -> dict[str, Any]:
    _require_device(x_device_token)
    try:
        return {"ok": True, "text": await news.text()}
    except (OSError, ValueError, SyntaxError) as exc:  # no network, or not the XML we expect
        logger.warning("News: %r", exc)
        raise HTTPException(status_code=502, detail="Không lấy được tin tức, có thể do mạng") from None


@app.get("/api/device/doorbell.pcm")
def api_device_doorbell_pcm(x_device_token: str | None = Header(default=None)):
    _require_device(x_device_token)
    pcm, _ts = voice.get_last_doorbell_pcm()
    if not pcm:
        return Response(status_code=204)
    return Response(content=pcm, media_type="application/octet-stream")


@app.websocket("/ws/intercom")
async def ws_intercom(ws: WebSocket):
    # Authorize either Desk Panel (X-Device-Token header or ?token=) or Admin Browser (cookie)
    tok = ws.headers.get("x-device-token") or ws.query_params.get("token")
    sid = ws.cookies.get(COOKIE_NAME)
    if not (store.verify_device_token(tok) or store.validate_session(sid)):
        await ws.close(code=4401)
        return

    await ws.accept()
    loop = asyncio.get_running_loop()
    rx_q = voice.register_intercom_client(loop)

    async def _send_loop():
        while True:
            pcm = await rx_q.get()
            await ws.send_bytes(pcm)

    sender = asyncio.create_task(_send_loop())
    try:
        while True:
            msg = await ws.receive()
            if msg.get("type") == "websocket.disconnect":
                break
            if msg.get("bytes"):
                voice.feed_intercom_to_atom(msg["bytes"])
    except WebSocketDisconnect:
        pass
    except Exception as exc:
        logger.debug("Intercom WS closed: %s", exc)
    finally:
        sender.cancel()
        voice.unregister_intercom_client(rx_q)


if __name__ == "__main__":
    import uvicorn

    host = os.environ.get("DOOR_HUB_HOST", "0.0.0.0")
    port = int(os.environ.get("DOOR_HUB_PORT", "8080"))
    uvicorn.run("app:app", host=host, port=port, reload=False)
