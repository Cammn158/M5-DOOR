"""USB-C Serial/JTAG bridge between Intel NUC Hub and AtomS3R-Cam door controller."""

from __future__ import annotations

import json
import logging
import struct
import threading
import time
from typing import Any, Callable

try:
    import termios
except ImportError:  # pragma: no cover - Windows host
    termios = None  # type: ignore

try:
    import serial
    import serial.tools.list_ports
except ImportError:  # pragma: no cover - allows unit tests with fake transport
    serial = None  # type: ignore

logger = logging.getLogger("atom_bridge")

PREVIEW_MAGIC = b"\xAA\x55JP"
PREVIEW_HEADER_BYTES = 15
PREVIEW_MAX_JPEG = 16384
AUDIO_SPK_MAGIC = b"\xAA\x55AU"  # NUC -> Atom speaker PCM16 16kHz
AUDIO_MIC_MAGIC = b"\xAA\x55MI"  # Atom -> NUC mic PCM16 16kHz
AUDIO_MAX_FRAME_BYTES = 2048
ESPRESSIF_VID = 0x303A


def fletcher16(data: bytes) -> int:
    s1 = 0
    s2 = 0
    for b in data:
        s1 = (s1 + b) % 255
        s2 = (s2 + s1) % 255
    return (s2 << 8) | s1


class AtomSerialBridge:
    """Manages persistent USB-C CDC connection, JSON-line commands, and JPEG preview frames."""

    def __init__(
        self,
        port_setting: str = "auto",
        on_event: Callable[[dict[str, Any]], None] | None = None,
        policy_provider: Callable[[], dict[str, Any]] | None = None,
        tz_provider: Callable[[], int] | None = None,
        rot_provider: Callable[[], int] | None = None,
        on_mic_pcm: Callable[[bytes], None] | None = None,
    ) -> None:
        self._port_setting = port_setting or "auto"
        self._on_event = on_event
        self._policy_provider = policy_provider
        self._tz_provider = tz_provider
        self._rot_provider = rot_provider
        self._on_mic_pcm = on_mic_pcm

        self._stop_evt = threading.Event()
        self._thread: threading.Thread | None = None
        self._tx_lock = threading.RLock()
        self._state_lock = threading.RLock()
        self._ser: Any = None
        self._port_name: str = ""
        self._online: bool = False
        self._last_rx_ts: float = 0.0
        self._last_ping_ts: float = 0.0
        self._last_sync_ts: float = 0.0
        self._opened_ts: float = 0.0
        self._fw_version: str = ""
        self._atom_status: dict[str, Any] = {}

        self._faces: list[dict[str, Any]] = []
        self._staging_faces: list[dict[str, Any]] = []
        self._list_evt = threading.Event()

        self._enroll_evt = threading.Event()
        self._enroll_result: dict[str, Any] | None = None

        self._delete_evt = threading.Event()
        self._delete_result: dict[str, Any] | None = None

        self._unlock_evt = threading.Event()
        self._unlock_result: dict[str, Any] | None = None

        self._preview_jpg: bytes = b""
        self._preview_ts: float = 0.0
        self._rx_buf = bytearray()

    def start(self) -> None:
        if self._thread and self._thread.is_alive():
            return
        self._stop_evt.clear()
        self._thread = threading.Thread(target=self._run_loop, name="atom_usb_bridge", daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop_evt.set()
        if self._thread:
            self._thread.join(timeout=2.0)
        self._close_serial()

    def is_online(self) -> bool:
        with self._state_lock:
            return self._online

    def port_name(self) -> str:
        with self._state_lock:
            return self._port_name

    def get_atom_status(self) -> dict[str, Any]:
        with self._state_lock:
            return {
                "online": self._online,
                "port": self._port_name,
                "fw": self._fw_version,
                "faces_count": len(self._faces),
                "last_rx_age_sec": round(time.monotonic() - self._last_rx_ts, 1) if self._last_rx_ts else None,
                "raw": dict(self._atom_status),
            }

    def get_cached_faces(self) -> list[dict[str, Any]]:
        with self._state_lock:
            return [dict(f) for f in self._faces]

    def get_latest_preview_jpeg(self, max_age_sec: float = 5.0) -> bytes | None:
        with self._state_lock:
            if not self._preview_jpg:
                return None
            if (time.monotonic() - self._preview_ts) > max_age_sec:
                return None
            return self._preview_jpg

    # ---- High-level commands ----
    def send_cmd(self, payload: dict[str, Any]) -> bool:
        line = (json.dumps(payload, separators=(",", ":"), ensure_ascii=False) + "\n").encode("utf-8")
        with self._tx_lock:
            if self._ser is None:
                return False
            try:
                self._ser.write(line)
                self._ser.flush()
                return True
            except Exception as exc:
                logger.warning("USB write failed: %s", exc)
                self._close_serial()
                return False

    def unlock(self, pulse_ms: int, src: str, actor: str, timeout: float = 2.0) -> tuple[bool, dict[str, Any]]:
        self._unlock_evt.clear()
        self._unlock_result = None
        ok = self.send_cmd({"cmd": "unlock", "pulse_ms": int(pulse_ms), "src": src, "actor": actor})
        if not ok:
            return False, {"error": "atom_offline"}
        if self._unlock_evt.wait(timeout=timeout) and self._unlock_result is not None:
            return True, dict(self._unlock_result)
        return False, {"error": "atom_timeout"}

    def lock(self) -> bool:
        return self.send_cmd({"cmd": "lock"})

    def sync_time_and_policy(self) -> bool:
        tz_min = self._tz_provider() if self._tz_provider else 420
        ok1 = self.send_cmd({"cmd": "sync_time", "epoch": int(time.time()), "tz_min": int(tz_min)})
        ok2 = True
        if self._policy_provider:
            ok2 = self.send_cmd(self._policy_provider())
        if self._rot_provider:
            try:
                self.set_rotation(int(self._rot_provider()))
            except Exception:
                pass
        self.send_cmd({"cmd": "status"})
        with self._state_lock:
            self._last_sync_ts = time.monotonic()
        return ok1 and ok2

    def refresh_faces(self, timeout: float = 2.5) -> list[dict[str, Any]]:
        self._list_evt.clear()
        with self._state_lock:
            self._staging_faces = []
        if not self.send_cmd({"cmd": "list"}):
            return self.get_cached_faces()
        self._list_evt.wait(timeout=timeout)
        return self.get_cached_faces()

    def enroll_face(self, name: str, timeout: float = 18.0) -> dict[str, Any]:
        self._enroll_evt.clear()
        self._enroll_result = None
        if not self.send_cmd({"cmd": "enroll", "name": name}):
            return {"ok": False, "err": "atom_offline"}
        if self._enroll_evt.wait(timeout=timeout) and self._enroll_result is not None:
            res = dict(self._enroll_result)
            if res.get("ok"):
                self.refresh_faces()
            return res
        return {"ok": False, "err": "timeout"}

    def delete_face(self, face_id: int, timeout: float = 2.5) -> dict[str, Any]:
        self._delete_evt.clear()
        self._delete_result = None
        if not self.send_cmd({"cmd": "delete", "id": int(face_id)}):
            return {"ok": False, "err": "atom_offline"}
        if self._delete_evt.wait(timeout=timeout) and self._delete_result is not None:
            res = dict(self._delete_result)
            if res.get("ok"):
                self.refresh_faces()
            return res
        return {"ok": False, "err": "timeout"}

    def set_preview(self, enabled: bool) -> bool:
        return self.send_cmd({"cmd": "preview", "on": bool(enabled)})

    def set_rotation(self, deg: int) -> bool:
        return self.send_cmd({"cmd": "rotate", "deg": int(deg)})

    def play_chime(self, kind: str = "unlock") -> bool:
        return self.send_cmd({"cmd": "chime", "kind": str(kind)})

    def set_volume(self, vol: int) -> bool:
        return self.send_cmd({"cmd": "vol", "v": max(0, min(100, int(vol)))})

    def set_mic(self, on: bool, mode: str = "intercom") -> bool:
        return self.send_cmd({"cmd": "mic", "on": bool(on), "mode": str(mode)})

    def flush_audio(self) -> bool:
        return self.send_cmd({"cmd": "audio_flush"})

    def set_on_mic_pcm(self, cb: Callable[[bytes], None] | None) -> None:
        self._on_mic_pcm = cb

    def send_speaker_pcm(self, pcm16: bytes, pace: bool = True) -> bool:
        """Stream 16kHz mono PCM16 audio to AtomS3R-Cam Echo Base using \\xAA\\x55AU framing."""
        if not pcm16 or len(pcm16) < 2:
            return False
        if len(pcm16) % 2 != 0:
            pcm16 = pcm16[:-1]
        chunk_bytes = 1280  # 40ms @ 16kHz mono
        offset = 0
        total = len(pcm16)
        while offset < total:
            part = pcm16[offset : offset + chunk_bytes]
            offset += len(part)
            hdr = struct.pack("<H", len(part))
            ck = fletcher16(hdr + part)
            frame = AUDIO_SPK_MAGIC + hdr + part + struct.pack("<H", ck)
            with self._tx_lock:
                if self._ser is None:
                    return False
                try:
                    self._ser.write(frame)
                    if pace:
                        self._ser.flush()
                except Exception as exc:
                    logger.warning("USB audio write failed: %s", exc)
                    self._close_serial()
                    return False
            if pace:
                time.sleep(0.034)
        return True

    # ---- Serial detection & I/O loop ----
    def _detect_port(self) -> str | None:
        if self._port_setting and self._port_setting.lower() != "auto":
            return self._port_setting
        if serial is None:
            return None
        ports = list(serial.tools.list_ports.comports())
        # Priority 1: Espressif native USB Serial/JTAG (ESP32-S3 VID 0x303A)
        for p in ports:
            if p.vid == ESPRESSIF_VID:
                return p.device
        # Priority 2: Common USB CDC names on Linux
        for p in ports:
            dev = (p.device or "").lower()
            desc = (p.description or "").lower()
            if "ttyacm" in dev or "usb jtag" in desc or "esp32" in desc:
                return p.device
        return None

    def _close_serial(self) -> None:
        with self._tx_lock:
            if self._ser is not None:
                try:
                    self._ser.close()
                except Exception:
                    pass
                self._ser = None
        self._mark_offline()

    def _mark_offline(self) -> None:
        with self._state_lock:
            self._online = False

    def _open_serial_no_reset(self, port: str) -> Any:
        ser = serial.Serial()
        ser.port = port
        ser.baudrate = 115200
        ser.timeout = 0.05
        ser.write_timeout = 0.5
        ser.dsrdtr = False
        ser.rtscts = False
        # Keep both DTR and RTS HIGH (matching Linux cdc_acm open state) so we NEVER
        # pass through (DTR=0, RTS=1), which triggers ESP32-S3 native USB-Serial/JTAG
        # hardware auto-reset (EN=LOW) and causes an endless /dev/ttyACM0<->ACM1 loop.
        ser.dtr = True
        ser.rts = True
        ser.open()
        # Disable HUPCL on Linux so closing the port later does not drop DTR/RTS and reset the chip.
        if termios is not None:
            try:
                fd = ser.fileno()
                attrs = termios.tcgetattr(fd)
                attrs[2] &= ~termios.HUPCL
                termios.tcsetattr(fd, termios.TCSANOW, attrs)
            except Exception:
                pass
        return ser

    def _run_loop(self) -> None:
        while not self._stop_evt.is_set():
            if self._ser is None:
                port = self._detect_port()
                if not port or serial is None:
                    self._stop_evt.wait(2.0)
                    continue
                try:
                    ser = self._open_serial_no_reset(port)
                    now = time.monotonic()
                    with self._tx_lock:
                        self._ser = ser
                    with self._state_lock:
                        self._port_name = port
                        self._online = False
                        self._opened_ts = now
                        self._last_rx_ts = 0.0
                        self._last_ping_ts = now
                        self._rx_buf.clear()
                    logger.info("Opened AtomS3R-Cam serial port %s; probing firmware...", port)
                    time.sleep(0.15)
                    self.send_cmd({"cmd": "ping"})
                    self.sync_time_and_policy()
                    self.send_cmd({"cmd": "list"})
                except Exception as exc:
                    logger.warning("Cannot open AtomS3R-Cam port %s: %s", port, exc)
                    self._close_serial()
                    self._stop_evt.wait(2.5)
                    continue

            try:
                with self._tx_lock:
                    ser = self._ser
                if ser is None:
                    self._stop_evt.wait(1.0)
                    continue
                in_wait = getattr(ser, "in_waiting", 0) or 1
                chunk = ser.read(min(4096, max(1, in_wait)))
                now = time.monotonic()
                if chunk:
                    self.feed_bytes(chunk)
                else:
                    with self._state_lock:
                        online = self._online
                        last_rx = self._last_rx_ts
                        last_ping = self._last_ping_ts
                        opened_ts = self._opened_ts
                        last_sync = self._last_sync_ts

                    if not online:
                        if now - last_ping >= 2.0:
                            with self._state_lock:
                                self._last_ping_ts = now
                            self.send_cmd({"cmd": "ping"})
                        if now - opened_ts >= 8.0:
                            logger.warning(
                                "No JSON response from AtomS3R-Cam on %s after 8s; reopening",
                                self._port_name,
                            )
                            self._close_serial()
                            self._stop_evt.wait(2.0)
                            continue
                    else:
                        if now - last_rx >= 15.0 and now - last_ping >= 10.0:
                            with self._state_lock:
                                self._last_ping_ts = now
                            self.send_cmd({"cmd": "ping"})
                        if now - last_rx >= 35.0:
                            logger.warning(
                                "AtomS3R-Cam heartbeat timeout on %s (%.1fs); reopening",
                                self._port_name,
                                now - last_rx,
                            )
                            self._close_serial()
                            self._stop_evt.wait(2.0)
                            continue
                        if now - last_sync >= 60.0:
                            self.sync_time_and_policy()
            except Exception as exc:
                logger.warning("USB read error on %s: %s", self._port_name, exc)
                self._close_serial()
                self._stop_evt.wait(2.0)

    # ---- Stream parser (binary JPEG preview frames + binary MIC audio frames + JSON-lines) ----
    def feed_bytes(self, data: bytes) -> None:
        self._rx_buf.extend(data)
        while self._rx_buf:
            jp_idx = self._rx_buf.find(PREVIEW_MAGIC)
            mi_idx = self._rx_buf.find(AUDIO_MIC_MAGIC)
            nl_idx = self._rx_buf.find(b"\n")

            candidates = [(i, k) for (i, k) in ((jp_idx, "jp"), (mi_idx, "mi"), (nl_idx, "nl")) if i != -1]
            if not candidates:
                if len(self._rx_buf) > 32768:
                    self._rx_buf.clear()
                return
            pos, kind = min(candidates, key=lambda x: x[0])

            if kind == "mi":
                if pos > 0:
                    prefix = bytes(self._rx_buf[:pos])
                    del self._rx_buf[:pos]
                    self._try_parse_json_line(prefix)
                if len(self._rx_buf) < 6:
                    return
                pcm_len = struct.unpack_from("<H", self._rx_buf, 4)[0]
                if pcm_len == 0 or pcm_len > AUDIO_MAX_FRAME_BYTES:
                    del self._rx_buf[:4]
                    continue
                total_len = 6 + pcm_len + 2
                if len(self._rx_buf) < total_len:
                    return
                frame = bytes(self._rx_buf[:total_len])
                del self._rx_buf[:total_len]
                expected_ck = struct.unpack_from("<H", frame, 6 + pcm_len)[0]
                if fletcher16(frame[4 : 6 + pcm_len]) == expected_ck:
                    pcm = frame[6 : 6 + pcm_len]
                    with self._state_lock:
                        self._online = True
                        self._last_rx_ts = time.monotonic()
                    if self._on_mic_pcm:
                        try:
                            self._on_mic_pcm(pcm)
                        except Exception:
                            logger.exception("on_mic_pcm callback error")
                continue

            if kind == "jp":
                if pos > 0:
                    prefix = bytes(self._rx_buf[:pos])
                    del self._rx_buf[:pos]
                    self._try_parse_json_line(prefix)
                if len(self._rx_buf) < PREVIEW_HEADER_BYTES:
                    return
                jpg_len = struct.unpack_from("<H", self._rx_buf, 4)[0]
                if jpg_len == 0 or jpg_len > PREVIEW_MAX_JPEG:
                    del self._rx_buf[:4]
                    continue
                total_len = PREVIEW_HEADER_BYTES + jpg_len + 2
                if len(self._rx_buf) < total_len:
                    return
                frame = bytes(self._rx_buf[:total_len])
                del self._rx_buf[:total_len]
                expected_ck = struct.unpack_from("<H", frame, PREVIEW_HEADER_BYTES + jpg_len)[0]
                if fletcher16(frame[4 : PREVIEW_HEADER_BYTES + jpg_len]) == expected_ck:
                    jpg = frame[PREVIEW_HEADER_BYTES : PREVIEW_HEADER_BYTES + jpg_len]
                    with self._state_lock:
                        self._preview_jpg = jpg
                        self._preview_ts = time.monotonic()
                continue

            raw_line = bytes(self._rx_buf[:pos])
            del self._rx_buf[: pos + 1]
            self._try_parse_json_line(raw_line)

    def _try_parse_json_line(self, raw_line: bytes) -> None:
        text = raw_line.decode("utf-8", errors="ignore").strip()
        if not text:
            return
        brace = text.find("{")
        if brace == -1:
            return
        try:
            obj = json.loads(text[brace:])
        except Exception:
            return
        if not isinstance(obj, dict) or "evt" not in obj:
            return
        self._handle_event(obj)

    def _handle_event(self, evt: dict[str, Any]) -> None:
        kind = evt.get("evt")
        with self._state_lock:
            self._online = True
            self._last_rx_ts = time.monotonic()

            if kind in ("ready", "pong"):
                self._fw_version = str(evt.get("fw", self._fw_version))
            elif kind == "status":
                self._fw_version = str(evt.get("fw", self._fw_version))
                self._atom_status = dict(evt)
            elif kind == "list_item":
                self._staging_faces.append(
                    {"id": int(evt.get("id", 0)), "name": str(evt.get("name", ""))}
                )
            elif kind == "list_end":
                self._faces = list(self._staging_faces)
                self._staging_faces = []
                self._list_evt.set()
            elif kind == "enrolled":
                self._enroll_result = dict(evt)
                self._enroll_evt.set()
            elif kind == "deleted":
                self._delete_result = dict(evt)
                self._delete_evt.set()
            elif kind == "door_unlock":
                self._unlock_result = dict(evt)
                self._unlock_evt.set()
            elif kind == "err":
                logger.warning("AtomS3R error event: %s", evt)

        if kind == "ready":
            # Atom just booted -> push clock and door policy immediately
            threading.Thread(target=self.sync_time_and_policy, daemon=True).start()

        if self._on_event:
            try:
                self._on_event(evt)
            except Exception:
                logger.exception("on_event callback error")
