"""Persistent configuration, auth, schedule evaluation, rate-limiting, and JSONL access logs for NUC Hub."""

from __future__ import annotations

import csv
import hashlib
import hmac
import io
import json
import os
import secrets
import threading
import time
from dataclasses import dataclass
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any

DATA_DIR = Path(os.environ.get("DOOR_HUB_DATA_DIR", Path(__file__).resolve().parent / "data"))
CONFIG_PATH = DATA_DIR / "config.json"
LOG_PATH = DATA_DIR / "access_log.jsonl"

DEFAULT_ADMIN_USER = "admin"
LOG_MAX_ENTRIES = 200
SESSION_TTL_SEC = 12 * 3600
SAFE_ATOM_GPIOS = (1, 2, 5, 6, 7, 8, 38, 39)


def _hash_secret(secret: str, salt: str) -> str:
    return hashlib.sha256(f"{salt}:{secret}".encode("utf-8")).hexdigest()


def _new_salt() -> str:
    return secrets.token_hex(16)


def _default_schedule() -> list[dict[str, Any]]:
    # 0=Mon .. 5=Sat enabled 07:00-22:00, 6=Sun disabled
    days: list[dict[str, Any]] = []
    for i in range(7):
        days.append(
            {
                "enabled": i < 6,
                "open": 700 if i < 6 else 800,
                "close": 2200 if i < 6 else 1700,
            }
        )
    return days


def _valid_hhmm(val: int) -> bool:
    if val == 2400:
        return True
    hh, mm = divmod(val, 100)
    return 0 <= hh <= 23 and 0 <= mm <= 59


def _first_secret(env_name: str, min_len: int) -> tuple[str, bool]:
    """The value set in the environment, else a random one. Second item: was it made up here?"""
    value = os.environ.get(env_name, "").strip()
    if min_len <= len(value) <= 63:
        return value, False
    return secrets.token_urlsafe(12), True


def default_config(admin_pass: str, device_token: str) -> dict[str, Any]:
    admin_salt = _new_salt()
    return {
        "admin_user": DEFAULT_ADMIN_USER,
        "admin_salt": admin_salt,
        "admin_hash": _hash_secret(admin_pass, admin_salt),
        "must_change_admin_pass": True,
        "pin_configured": False,
        "pin_salt": "",
        "pin_hash": "",
        "device_token": device_token,
        "tz_offset_min": int(os.environ.get("DOOR_TZ_OFFSET_MIN", "420")),
        "lockdown": False,
        "schedule": _default_schedule(),
        "relay": {
            "gpio": 2,          # AtomS3R-Cam Grove Port A Yellow (M5 Relay Unit U023)
            "active_level": 1,  # Active HIGH
            "pulse_ms": 3000,   # Strictly one-shot 3s pulse (auto-off)
        },
        "face": {
            "auto_unlock": True,
            "any_face_unlock": True,
            "cooldown_ms": 5000,
            "min_conf": 0.58,
            "dwell_ms": 1500,
            "min_face_pct": 25,
            "require_frontal": True,
            "cam_rot_deg": 90,
        },
        "rate_limit": {
            "max_attempts": 5,
            "lockout_sec": 300,
        },
        "atom_port": os.environ.get("ATOM_PORT", "auto"),
    }


@dataclass
class RateBucket:
    fails: int = 0
    lock_until: float = 0.0


class HubStore:
    """Thread-safe configuration, session, rate-limit, and access-log store."""

    def __init__(self, config_path: Path = CONFIG_PATH, log_path: Path = LOG_PATH) -> None:
        self._lock = threading.RLock()
        self._config_path = Path(config_path)
        self._log_path = Path(log_path)
        self._config_path.parent.mkdir(parents=True, exist_ok=True)
        self._log_path.parent.mkdir(parents=True, exist_ok=True)
        self._cfg: dict[str, Any] = self._load_or_init()
        self._sessions: dict[str, tuple[str, float]] = {}
        self._rate: dict[str, RateBucket] = {}
        self._last_bell_ts: float = 0.0
        self._event_seq: int = 0
        self._last_event: dict[str, Any] | None = None

    def _load_or_init(self) -> dict[str, Any]:
        loaded: dict[str, Any] = {}
        if self._config_path.is_file():
            try:
                loaded = dict(json.loads(self._config_path.read_text(encoding="utf-8")))
            except Exception:
                loaded = {}
        # No password is written in the code: whatever the file lacks is made here, once, and saved.
        new_admin = not (loaded.get("admin_hash") and loaded.get("admin_salt"))
        new_token = not loaded.get("device_token")
        if new_admin:
            for key in ("admin_salt", "admin_hash", "must_change_admin_pass"):
                loaded.pop(key, None)
        if new_token:
            loaded.pop("device_token", None)
        admin_pass, admin_random = _first_secret("DOOR_ADMIN_PASS", 6)
        device_token, token_random = _first_secret("DOOR_DEVICE_TOKEN", 8)
        cfg = default_config(admin_pass, device_token)
        for k, v in loaded.items():
            if isinstance(v, dict) and isinstance(cfg.get(k), dict):
                cfg[k].update(v)
            else:
                cfg[k] = v
        if new_admin or new_token:
            self._write_config_locked(cfg)
        if new_admin:
            shown = admin_pass if admin_random else "(DOOR_ADMIN_PASS)"
            print(f"[door-hub] First admin login: {cfg['admin_user']} / {shown} - change it in /admin", flush=True)
        if new_token and token_random:
            print("[door-hub] New device token made: see it in /admin, security tab", flush=True)
        return cfg

    def _write_config_locked(self, cfg: dict[str, Any]) -> None:
        tmp = self._config_path.with_suffix(".tmp")
        tmp.write_text(json.dumps(cfg, indent=2, ensure_ascii=False), encoding="utf-8")
        tmp.replace(self._config_path)

    def get_config(self) -> dict[str, Any]:
        with self._lock:
            return json.loads(json.dumps(self._cfg))

    def now_local(self) -> datetime:
        with self._lock:
            tz_min = int(self._cfg.get("tz_offset_min", 420))
        return datetime.now(timezone(timedelta(minutes=tz_min)))

    def now_iso(self) -> str:
        return self.now_local().strftime("%Y-%m-%dT%H:%M:%S")

    def now_log_ts(self) -> str:
        return self.now_local().strftime("%Y-%m-%d %H:%M:%S")

    def evaluate_schedule(self, dt: datetime | None = None) -> tuple[bool, dict[str, Any], str]:
        with self._lock:
            cfg = self._cfg
            lockdown = bool(cfg.get("lockdown", False))
            sched = cfg.get("schedule", _default_schedule())
            local_dt = dt if dt is not None else self.now_local()

        idx = local_dt.weekday()  # Mon=0 .. Sun=6
        today = dict(sched[idx]) if 0 <= idx < len(sched) else {"enabled": False, "open": 0, "close": 0}
        if lockdown:
            return False, today, "lockdown"
        if not today.get("enabled"):
            return False, today, "outside_schedule"
        open_hhmm = int(today.get("open", 0))
        close_hhmm = int(today.get("close", 0))
        if open_hhmm == close_hhmm:
            return False, today, "outside_schedule"

        now_hhmm = local_dt.hour * 100 + local_dt.minute
        if open_hhmm < close_hhmm:
            ok = open_hhmm <= now_hhmm < close_hhmm
        else:
            ok = now_hhmm >= open_hhmm or now_hhmm < close_hhmm
        return ok, today, ("ok" if ok else "outside_schedule")

    # ---- Auth & Rate-limiting ----
    def check_rate_limit(self, key: str) -> int:
        now = time.monotonic()
        with self._lock:
            b = self._rate.get(key)
            if b and b.lock_until > now:
                return int(b.lock_until - now) + 1
            return 0

    def record_auth_failure(self, key: str) -> int:
        now = time.monotonic()
        with self._lock:
            max_att = int(self._cfg["rate_limit"].get("max_attempts", 5))
            lock_sec = int(self._cfg["rate_limit"].get("lockout_sec", 300))
            b = self._rate.setdefault(key, RateBucket())
            if b.lock_until <= now and b.fails >= max_att:
                b.fails = 0
            b.fails += 1
            if b.fails >= max_att:
                b.lock_until = now + lock_sec
                return lock_sec
            return 0

    def clear_auth_failures(self, key: str) -> None:
        with self._lock:
            self._rate.pop(key, None)

    def verify_pin(self, pin: str) -> tuple[bool, str]:
        with self._lock:
            if not self._cfg.get("pin_configured") or not self._cfg.get("pin_hash"):
                return False, "pin_not_set"
            expected = self._cfg["pin_hash"]
            salt = self._cfg["pin_salt"]
        actual = _hash_secret(pin, salt)
        return hmac.compare_digest(actual, expected), "ok"

    def set_member_pin(self, new_pin: str) -> None:
        if not (4 <= len(new_pin) <= 16):
            raise ValueError("PIN phải dài từ 4 đến 16 ký tự")
        salt = _new_salt()
        with self._lock:
            self._cfg["pin_configured"] = True
            self._cfg["pin_salt"] = salt
            self._cfg["pin_hash"] = _hash_secret(new_pin, salt)
            self._write_config_locked(self._cfg)

    def admin_login(self, user: str, password: str, client_ip: str) -> tuple[str | None, int, bool]:
        key = f"admin:{client_ip}"
        rem = self.check_rate_limit(key)
        if rem > 0:
            return None, rem, False
        with self._lock:
            ok_user = hmac.compare_digest(user, str(self._cfg.get("admin_user", DEFAULT_ADMIN_USER)))
            expected = str(self._cfg.get("admin_hash", ""))
            salt = str(self._cfg.get("admin_salt", ""))
            must_change = bool(self._cfg.get("must_change_admin_pass", False))
        ok_pass = hmac.compare_digest(_hash_secret(password, salt), expected)
        if not (ok_user and ok_pass):
            lock_sec = self.record_auth_failure(key)
            return None, lock_sec, False
        self.clear_auth_failures(key)
        sid = secrets.token_urlsafe(32)
        with self._lock:
            self._sessions[sid] = (user, time.monotonic() + SESSION_TTL_SEC)
        return sid, 0, must_change

    def validate_session(self, sid: str | None) -> str | None:
        if not sid:
            return None
        now = time.monotonic()
        with self._lock:
            item = self._sessions.get(sid)
            if not item:
                return None
            user, exp = item
            if exp <= now:
                self._sessions.pop(sid, None)
                return None
            # Sliding expiration
            self._sessions[sid] = (user, now + SESSION_TTL_SEC)
            return user

    def logout_session(self, sid: str | None) -> None:
        if not sid:
            return
        with self._lock:
            self._sessions.pop(sid, None)

    def set_admin_password(self, new_pass: str) -> None:
        if len(new_pass) < 6:
            raise ValueError("Mật khẩu Admin phải ít nhất 6 ký tự")
        salt = _new_salt()
        with self._lock:
            self._cfg["admin_salt"] = salt
            self._cfg["admin_hash"] = _hash_secret(new_pass, salt)
            self._cfg["must_change_admin_pass"] = False
            self._write_config_locked(self._cfg)

    def verify_device_token(self, token: str | None) -> bool:
        if not token:
            return False
        with self._lock:
            expected = str(self._cfg.get("device_token", ""))
        return bool(expected) and hmac.compare_digest(token, expected)

    def set_device_token(self, new_token: str) -> None:
        tok = new_token.strip()
        if not (8 <= len(tok) <= 63):
            raise ValueError("Device token phải dài 8-63 ký tự")
        with self._lock:
            self._cfg["device_token"] = tok
            self._write_config_locked(self._cfg)

    # ---- Schedule, Relay, Face Policy Updates ----
    def update_schedule(self, days: list[dict[str, Any]], lockdown: bool) -> dict[str, Any]:
        if len(days) != 7:
            raise ValueError("Lịch phải gồm đúng 7 ngày (T2..CN)")
        cleaned: list[dict[str, Any]] = []
        for d in days:
            op = int(d["open"])
            cl = int(d["close"])
            if not (_valid_hhmm(op) and _valid_hhmm(cl)):
                raise ValueError("Giờ HHMM không hợp lệ")
            cleaned.append({"enabled": bool(d["enabled"]), "open": op, "close": cl})
        with self._lock:
            self._cfg["schedule"] = cleaned
            self._cfg["lockdown"] = bool(lockdown)
            self._write_config_locked(self._cfg)
            return self.get_config()

    def update_relay(self, gpio: int, active_level: int, pulse_ms: int) -> dict[str, Any]:
        if gpio not in SAFE_ATOM_GPIOS:
            raise ValueError(f"GPIO không hợp lệ cho AtomS3R-Cam (chọn trong {SAFE_ATOM_GPIOS})")
        act = 1 if active_level else 0
        pms = max(300, min(10000, int(pulse_ms)))
        with self._lock:
            self._cfg["relay"] = {"gpio": gpio, "active_level": act, "pulse_ms": pms}
            self._write_config_locked(self._cfg)
            return self.get_config()

    def update_face_policy(
        self,
        auto_unlock: bool | None = None,
        any_face_unlock: bool | None = None,
        cooldown_ms: int | None = None,
        min_conf: float | None = None,
        cam_rot_deg: int | None = None,
        dwell_ms: int | None = None,
        min_face_pct: int | None = None,
        require_frontal: bool | None = None,
    ) -> dict[str, Any]:
        with self._lock:
            face = self._cfg["face"]
            if auto_unlock is not None:
                face["auto_unlock"] = bool(auto_unlock)
            if any_face_unlock is not None:
                face["any_face_unlock"] = bool(any_face_unlock)
            if cooldown_ms is not None:
                face["cooldown_ms"] = max(500, min(60000, int(cooldown_ms)))
            if min_conf is not None:
                face["min_conf"] = round(max(0.30, min(0.99, float(min_conf))), 2)
            if dwell_ms is not None:
                face["dwell_ms"] = max(500, min(5000, int(dwell_ms)))
            if min_face_pct is not None:
                face["min_face_pct"] = max(12, min(60, int(min_face_pct)))
            if require_frontal is not None:
                face["require_frontal"] = bool(require_frontal)
            if cam_rot_deg is not None:
                if cam_rot_deg not in (0, 90, 180, 270):
                    raise ValueError("Góc xoay phải là 0, 90, 180 hoặc 270")
                face["cam_rot_deg"] = int(cam_rot_deg)
            self._write_config_locked(self._cfg)
            return self.get_config()

    def build_atom_policy_cmd(self) -> dict[str, Any]:
        with self._lock:
            cfg = self._cfg
            sched_compact = [
                [1 if d["enabled"] else 0, int(d["open"]), int(d["close"])]
                for d in cfg["schedule"]
            ]
            return {
                "cmd": "set_policy",
                "lockdown": bool(cfg["lockdown"]),
                "auto_unlock": bool(cfg["face"]["auto_unlock"]),
                "any_face_unlock": bool(cfg["face"].get("any_face_unlock", True)),
                "pulse_ms": int(cfg["relay"]["pulse_ms"]),
                "relay_gpio": int(cfg["relay"]["gpio"]),
                "relay_active": int(cfg["relay"]["active_level"]),
                "cooldown_ms": int(cfg["face"]["cooldown_ms"]),
                "min_conf": float(cfg["face"]["min_conf"]),
                "dwell_ms": int(cfg["face"].get("dwell_ms", 1500)),
                "min_face_pct": int(cfg["face"].get("min_face_pct", 25)),
                "require_frontal": bool(cfg["face"].get("require_frontal", True)),
                "tz_min": int(cfg.get("tz_offset_min", 420)),
                "schedule": sched_compact,
            }

    # ---- Doorbell & Event Stream for M5 Desk Sync ----
    def ring_bell(self, source: str, message: str) -> tuple[bool, int]:
        now = time.monotonic()
        with self._lock:
            if self._last_bell_ts > 0 and (now - self._last_bell_ts) < 15.0:
                rem = int(15.0 - (now - self._last_bell_ts)) + 1
                return False, rem
            self._last_bell_ts = now
        self.append_log(source, "bell", "ok", message or "Bấm chuông cửa")
        self.record_event("bell", source, message or "Khách bấm chuông cửa")
        return True, 0

    def record_event(self, kind: str, actor: str, detail: str) -> dict[str, Any]:
        with self._lock:
            self._event_seq += 1
            evt = {
                "seq": self._event_seq,
                "kind": kind,
                "actor": actor,
                "detail": detail,
                "ts": self.now_iso(),
            }
            self._last_event = evt
            return dict(evt)

    def get_last_event(self) -> tuple[int, dict[str, Any] | None]:
        with self._lock:
            return self._event_seq, (dict(self._last_event) if self._last_event else None)

    # ---- JSONL Access Logs ----
    def append_log(self, actor: str, method: str, result: str, detail: str) -> dict[str, Any]:
        entry = {
            "ts": self.now_log_ts(),
            "actor": str(actor)[:32],
            "method": str(method)[:20],
            "result": str(result)[:24],
            "detail": str(detail)[:96],
        }
        with self._lock:
            entries = self._read_logs_locked()
            entries.append(entry)
            if len(entries) > LOG_MAX_ENTRIES:
                entries = entries[-LOG_MAX_ENTRIES:]
            lines = "\n".join(json.dumps(e, ensure_ascii=False) for e in entries) + "\n"
            self._log_path.write_text(lines, encoding="utf-8")
        return entry

    def _read_logs_locked(self) -> list[dict[str, Any]]:
        if not self._log_path.is_file():
            return []
        out: list[dict[str, Any]] = []
        for line in self._log_path.read_text(encoding="utf-8", errors="replace").splitlines():
            line = line.strip()
            if not line:
                continue
            try:
                out.append(json.loads(line))
            except Exception:
                continue
        return out

    def get_logs(self, limit: int = 100) -> list[dict[str, Any]]:
        with self._lock:
            entries = self._read_logs_locked()
        return list(reversed(entries[-limit:]))

    def clear_logs(self) -> None:
        with self._lock:
            self._log_path.write_text("", encoding="utf-8")

    def export_logs_csv(self) -> str:
        buf = io.StringIO()
        writer = csv.writer(buf)
        writer.writerow(["timestamp", "actor", "method", "result", "detail"])
        for e in self.get_logs(LOG_MAX_ENTRIES):
            writer.writerow([e.get("ts", ""), e.get("actor", ""), e.get("method", ""), e.get("result", ""), e.get("detail", "")])
        return buf.getvalue()
