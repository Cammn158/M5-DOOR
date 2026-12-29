#!/usr/bin/env python3
"""Unit tests for nuc_hub/config.py and nuc_hub/atom_bridge.py (no hardware required)."""

from __future__ import annotations

import io
import json
import os
import struct
import sys
import tempfile
from contextlib import redirect_stdout
from datetime import datetime, timedelta, timezone
from pathlib import Path
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "nuc_hub"))

from atom_bridge import AtomSerialBridge, PREVIEW_MAGIC, fletcher16  # noqa: E402
from config import HubStore  # noqa: E402


def test_hub_store_policy_and_auth() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        with mock.patch.dict(os.environ, {"DOOR_ADMIN_PASS": "first-pass"}):
            st = HubStore(Path(tmp) / "cfg.json", Path(tmp) / "log.jsonl")
        pol = st.build_atom_policy_cmd()
        assert pol["cmd"] == "set_policy"
        assert pol["relay_gpio"] == 2, f"Expected Grove Yellow GPIO 2, got {pol['relay_gpio']}"
        assert pol["relay_active"] == 1
        assert pol["pulse_ms"] == 3000
        assert pol["auto_unlock"] is True
        assert len(pol["schedule"]) == 7

        # Schedule evaluation: Mon 10:00 allowed, Sun 10:00 denied
        tz = timezone(timedelta(minutes=420))
        mon_10 = datetime(2026, 12, 21, 10, 0, tzinfo=tz)  # Monday
        sun_10 = datetime(2026, 12, 27, 10, 0, tzinfo=tz)  # Sunday
        ok_m, _, r_m = st.evaluate_schedule(mon_10)
        ok_s, _, r_s = st.evaluate_schedule(sun_10)
        assert ok_m and r_m == "ok"
        assert (not ok_s) and r_s == "outside_schedule"

        # Lockdown blocks even within open hours
        days = st.get_config()["schedule"]
        st.update_schedule(days, lockdown=True)
        ok_l, _, r_l = st.evaluate_schedule(mon_10)
        assert (not ok_l) and r_l == "lockdown"

        # PIN & Admin auth
        ok_pin, state = st.verify_pin("1234")
        assert (not ok_pin) and state == "pin_not_set"
        st.set_member_pin("2468")
        assert st.verify_pin("2468") == (True, "ok")
        assert st.verify_pin("0000") == (False, "ok")

        sid, lock_sec, must_chg = st.admin_login("admin", "first-pass", "10.0.0.1")
        assert sid and lock_sec == 0 and must_chg is True
        assert st.validate_session(sid) == "admin"
        st.logout_session(sid)
        assert st.validate_session(sid) is None

        # Relay safety validation
        st.update_relay(1, 0, 5000)
        assert st.get_config()["relay"] == {"gpio": 1, "active_level": 0, "pulse_ms": 5000}
        try:
            st.update_relay(18, 1, 3000)  # Camera PWDN pin must be rejected
            raise AssertionError("Unsafe GPIO 18 should have raised ValueError")
        except ValueError:
            pass

        # Anti-passerby face policy fields sync and clamping
        st.update_face_policy(dwell_ms=2200, min_face_pct=30, require_frontal=False)
        cmd = st.build_atom_policy_cmd()
        assert cmd["dwell_ms"] == 2200
        assert cmd["min_face_pct"] == 30
        assert cmd["require_frontal"] is False

        st.update_face_policy(dwell_ms=50, min_face_pct=99, require_frontal=True)
        cmd2 = st.build_atom_policy_cmd()
        assert cmd2["dwell_ms"] == 500
        assert cmd2["min_face_pct"] == 60
        assert cmd2["require_frontal"] is True


def test_first_passwords_are_random_and_kept() -> None:
    def start(folder: str) -> tuple[HubStore, str]:
        out = io.StringIO()
        with mock.patch.dict(os.environ), redirect_stdout(out):
            os.environ.pop("DOOR_ADMIN_PASS", None)
            os.environ["DOOR_DEVICE_TOKEN"] = ""  # what docker compose passes when .env leaves it empty
            store = HubStore(Path(folder) / "cfg.json", Path(folder) / "log.jsonl")
        return store, out.getvalue()

    def password_in(log: str) -> str:
        return log.split("First admin login: admin / ")[1].split(" ")[0]

    with tempfile.TemporaryDirectory() as one, tempfile.TemporaryDirectory() as two:
        a, log_a = start(one)
        b, log_b = start(two)
        assert password_in(log_a) != password_in(log_b)
        token = a.get_config()["device_token"]
        assert len(token) >= 16 and token != b.get_config()["device_token"]
        assert token not in log_a, "the device token stays out of the log"
        assert a.admin_login("admin", password_in(log_a), "10.0.0.1")[2] is True
        assert a.admin_login("admin", password_in(log_b), "10.0.0.2")[0] is None

        # A hub already in use keeps its own password, token and settings
        a.set_admin_password("my-own-pass")
        a.update_relay(1, 0, 5000)
        before = a.get_config()
        again, log = start(one)
        assert log == "" and again.get_config() == before
        assert again.admin_login("admin", "my-own-pass", "10.0.0.1")[2] is False

        # Passwords removed from the file: new ones are made and saved, the settings stay
        cfg = Path(one) / "cfg.json"
        kept = {k: v for k, v in before.items() if k not in ("admin_salt", "admin_hash", "device_token")}
        cfg.write_text(json.dumps(kept), encoding="utf-8")
        fresh, log = start(one)
        assert fresh.admin_login("admin", password_in(log), "10.0.0.1")[2] is True
        assert fresh.get_config()["relay"] == before["relay"]
        assert fresh.get_config()["device_token"] not in ("", token)
        assert start(one)[1] == "", "made once, then kept"


def test_atom_bridge_stream_parser() -> None:
    events: list[dict] = []
    bridge = AtomSerialBridge(port_setting="none", on_event=events.append)

    # Feed JSON lines + interleaved binary preview frame with Fletcher-16 checksum
    jpg_bytes = b"\xff\xd8\xff\xe0FAKEJPEG\xff\xd9"
    hdr = struct.pack("<4sHHHBBBBB", PREVIEW_MAGIC, len(jpg_bytes), 160, 120, 1, 10, 20, 100, 110)
    ck = fletcher16(hdr[4:] + jpg_bytes)
    preview_pkt = hdr + jpg_bytes + struct.pack("<H", ck)

    stream = (
        b'{"evt":"ready","fw":"2.0","faces":2}\n'
        + preview_pkt
        + b'{"evt":"list_item","id":1,"name":"Khang"}\n'
        + b'{"evt":"list_end","count":1}\n'
        + b'{"evt":"door_unlock","src":"face","actor":"Khang","pulse_ms":3000,"id":1,"conf":0.91}\n'
    )
    bridge.feed_bytes(stream)

    assert bridge.is_online()
    assert bridge.get_latest_preview_jpeg() == jpg_bytes
    faces = bridge.get_cached_faces()
    assert faces == [{"id": 1, "name": "Khang"}]
    assert any(e.get("evt") == "door_unlock" and e.get("actor") == "Khang" for e in events)


def test_atom_bridge_write_error_closes_serial() -> None:
    class FailingSerial:
        def __init__(self) -> None:
            self.closed = False

        def write(self, _data: bytes) -> int:
            raise OSError("I/O error")

        def flush(self) -> None:
            pass

        def close(self) -> None:
            self.closed = True

    bridge = AtomSerialBridge(port_setting="none")
    fake = FailingSerial()
    bridge._ser = fake
    bridge._online = True

    ok, res = bridge.unlock(3000, "admin_funnel", "admin")
    assert not ok and res.get("error") == "atom_offline"
    assert fake.closed is True
    assert bridge._ser is None
    assert not bridge.is_online()


if __name__ == "__main__":
    test_hub_store_policy_and_auth()
    test_first_passwords_are_random_and_kept()
    test_atom_bridge_stream_parser()
    test_atom_bridge_write_error_closes_serial()
    print("[PASS] test_nuc_hub.py: HubStore policy/auth & AtomSerialBridge tests OK")
