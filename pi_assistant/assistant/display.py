"""USB serial link to the Taiji Pi S3 (wake word, touch, round screen and ESP-NOW radio)."""
import logging
import queue
import re
import threading
import time
import unicodedata

import serial
from serial.tools import list_ports

log = logging.getLogger("display")

ESPRESSIF_VID = 0x303A
PING_EVERY_S = 3.0
MAX_TEXT_BYTES = 400
_EVENT = re.compile(r"@(ready|wake|tap|dev|ack|fail)\b ?(.*)")
# Same characters as taiji_pi_s3/tools/make_vn_fonts.py
_UNSUPPORTED = re.compile(r"[^\x20-\x7eÀ-ÃÈ-ÊÌÍÒ-ÕÙÚÝà-ãè-êìíò-õùúýĂăĐđĨĩŨũƠơƯưẠ-ỹ°·×–—‘’“”•…₫]")


def clean_text(text: str) -> str:
    """Keep what the screen fonts can draw (no emoji) and fit one protocol line."""
    text = unicodedata.normalize("NFC", text).replace("\n", " ")
    text = re.sub(r" {2,}", " ", _UNSUPPORTED.sub("", text)).strip()
    return text.encode("utf-8")[:MAX_TEXT_BYTES].decode("utf-8", "ignore")


class Display:
    """Reconnects by itself; `on_event(name, arg)` is called from the reader thread."""

    def __init__(self, port: str, on_event):
        self._port = port
        self._on_event = on_event
        self._out = queue.Queue(maxsize=200)
        self._state = "idle"
        self._text = ""
        threading.Thread(target=self._run, name="display", daemon=True).start()

    def state(self, name: str, text: str = "") -> None:
        self._state, self._text = name, clean_text(text)
        self._put(f"@state {name}")
        if self._text:
            self._put(f"@text {self._text}")

    def text(self, text: str) -> None:
        self._text = clean_text(text)
        self._put(f"@text {self._text}")

    def level(self, percent: int) -> None:
        self._put(f"@level {percent}")

    def send_line(self, line: str) -> None:
        self._put(line)

    def _put(self, line: str) -> None:
        try:
            self._out.put_nowait(line)
        except queue.Full:
            pass  # screen unplugged; its state is re-sent when it comes back

    def _find(self):
        if self._port != "auto":
            return self._port
        return next((p.device for p in list_ports.comports() if p.vid == ESPRESSIF_VID), None)

    def _run(self) -> None:
        missing_logged = False
        while True:
            port = self._find()
            if port is None:
                if not missing_logged:
                    log.warning("Taiji Pi not found on USB, waiting for it")
                    missing_logged = True
                time.sleep(2)
                continue
            missing_logged = False
            try:
                with serial.Serial(port, 115200, timeout=0.02, write_timeout=2) as ser:
                    log.info("Taiji Pi connected on %s", port)
                    self._pump(ser)
            except (serial.SerialException, OSError) as exc:
                log.warning("Taiji Pi link lost: %s", exc)
                time.sleep(2)

    def _pump(self, ser) -> None:
        while not self._out.empty():
            self._out.get_nowait()
        self._resend(ser, "@hello")
        buf = b""
        last_ping = time.monotonic()
        while True:
            buf += ser.read(max(1, ser.in_waiting))
            *lines, buf = buf.split(b"\n")
            for raw in lines:
                match = _EVENT.search(raw.decode("utf-8", "replace").strip())
                if not match:
                    continue
                name, arg = match.groups()
                if name == "ready":
                    log.info("Taiji Pi ready, wake word: %s", arg)
                    self._resend(ser)
                else:
                    self._on_event(name, arg)
            while not self._out.empty():
                ser.write(self._out.get_nowait().encode("utf-8") + b"\n")
            if time.monotonic() - last_ping > PING_EVERY_S:
                last_ping = time.monotonic()
                ser.write(b"@ping\n")

    def _resend(self, ser, *first) -> None:
        for line in (*first, f"@state {self._state}", *([f"@text {self._text}"] if self._text else [])):
            ser.write(line.encode("utf-8") + b"\n")
