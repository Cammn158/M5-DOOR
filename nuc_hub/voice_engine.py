"""NUC Hub Voice Engine: Edge-TTS greeting cache, Voice Doorbell, Security Alerts, and 2-Way Intercom."""

from __future__ import annotations

import asyncio
from collections import deque
import hashlib
import logging
import os
import shutil
import subprocess
import tempfile
import threading
import time
from pathlib import Path
from typing import Any, Callable

logger = logging.getLogger("nuc_hub.voice")

DEFAULT_TTS_VOICE = os.environ.get("DOOR_TTS_VOICE", "vi-VN-HoaiMyNeural")
MAX_DOORBELL_PCM_BYTES = 16000 * 2 * 5  # 5 seconds @ 16kHz 16-bit mono = 160KB


class VoiceEngine:
    def __init__(
        self,
        bridge: Any,
        data_dir: Path,
        on_doorbell_voice: Callable[[str], None] | None = None,
    ) -> None:
        self._bridge = bridge
        self._cache_dir = Path(data_dir) / "tts_cache"
        self._cache_dir.mkdir(parents=True, exist_ok=True)
        self._voice = DEFAULT_TTS_VOICE
        self._on_doorbell_voice = on_doorbell_voice

        self._tts_lock = threading.Lock()
        self._speak_queue: list[str] = []
        self._speak_evt = threading.Event()
        self._stop_evt = threading.Event()
        self._speak_thread = threading.Thread(target=self._speak_worker, name="tts-worker", daemon=True)

        # Voice doorbell recorder state
        self._rec_lock = threading.Lock()
        self._recording = False
        self._rec_buf = bytearray()
        self._rec_deadline = 0.0
        self._last_bell_pcm: bytes = b""
        self._last_bell_ts: float = 0.0
        self._last_unknown_say_ts: float = 0.0

        # Active 2-way intercom WebSocket subscribers: list of (loop, asyncio.Queue)
        self._ic_lock = threading.Lock()
        self._ic_clients: list[tuple[asyncio.AbstractEventLoop, asyncio.Queue[bytes]]] = []

        # Dedicated non-blocking TX queue for 2-way intercom audio -> AtomS3R speaker
        self._ic_tx_lock = threading.Lock()
        self._ic_tx_q: deque[bytes] = deque(maxlen=25)
        self._ic_tx_evt = threading.Event()
        self._ic_tx_thread = threading.Thread(target=self._intercom_tx_worker, name="intercom-tx", daemon=True)

    def start(self) -> None:
        if not self._speak_thread.is_alive():
            self._speak_thread.start()
        if not self._ic_tx_thread.is_alive():
            self._ic_tx_thread.start()

    def stop(self) -> None:
        self._stop_evt.set()
        self._speak_evt.set()
        self._ic_tx_evt.set()

    # ---- Intercom WebSocket Fan-Out ----
    def register_intercom_client(self, loop: asyncio.AbstractEventLoop) -> asyncio.Queue[bytes]:
        q: asyncio.Queue[bytes] = asyncio.Queue(maxsize=40)
        with self._ic_lock:
            was_empty = len(self._ic_clients) == 0
            self._ic_clients.append((loop, q))
        if was_empty:
            self._bridge.set_mic(True, mode="intercom")
            logger.info("Intercom active -> enabled AtomS3R mic streaming")
        return q

    def unregister_intercom_client(self, q: asyncio.Queue[bytes]) -> None:
        with self._ic_lock:
            self._ic_clients = [(lp, iq) for (lp, iq) in self._ic_clients if iq is not q]
            now_empty = len(self._ic_clients) == 0
        if now_empty and not self._is_recording():
            with self._ic_tx_lock:
                self._ic_tx_q.clear()
            self._bridge.set_mic(False, mode="intercom")
            self._bridge.flush_audio()
            logger.info("All intercom clients closed -> disabled AtomS3R mic streaming")

    def has_intercom_clients(self) -> bool:
        with self._ic_lock:
            return len(self._ic_clients) > 0

    def feed_intercom_to_atom(self, pcm16: bytes) -> None:
        if not pcm16:
            return
        with self._ic_tx_lock:
            self._ic_tx_q.append(pcm16)
        self._ic_tx_evt.set()

    def _intercom_tx_worker(self) -> None:
        while not self._stop_evt.is_set():
            self._ic_tx_evt.wait(timeout=0.5)
            self._ic_tx_evt.clear()
            while not self._stop_evt.is_set():
                with self._ic_tx_lock:
                    if not self._ic_tx_q:
                        break
                    chunk = self._ic_tx_q.popleft()
                if not self._bridge.is_online():
                    continue
                self._bridge.send_speaker_pcm(chunk, pace=False)

    # ---- Incoming Mic PCM from AtomS3R-Cam ----
    def on_atom_mic_pcm(self, pcm16: bytes) -> None:
        # 1. Fan out to active 2-way intercom listeners (Waveshare 4B & Web Admin)
        with self._ic_lock:
            clients = list(self._ic_clients)
        for loop, q in clients:
            def _put(queue=q, data=pcm16):
                if queue.full():
                    try:
                        queue.get_nowait()
                    except asyncio.QueueEmpty:
                        pass
                try:
                    queue.put_nowait(data)
                except asyncio.QueueFull:
                    pass
            try:
                loop.call_soon_threadsafe(_put)
            except Exception:
                pass

        # 2. Record voice doorbell message if triggered
        done_pcm: bytes | None = None
        with self._rec_lock:
            if self._recording:
                rem = MAX_DOORBELL_PCM_BYTES - len(self._rec_buf)
                if rem > 0:
                    self._rec_buf.extend(pcm16[:rem])
                if len(self._rec_buf) >= MAX_DOORBELL_PCM_BYTES or time.monotonic() >= self._rec_deadline:
                    self._recording = False
                    done_pcm = bytes(self._rec_buf)
                    self._rec_buf.clear()
                    self._last_bell_pcm = done_pcm
                    self._last_bell_ts = time.time()

        if done_pcm is not None:
            if not self.has_intercom_clients():
                self._bridge.set_mic(False, mode="bell")
            logger.info("Voice doorbell clip recorded (%d bytes, %.1fs)", len(done_pcm), len(done_pcm) / 32000.0)
            self.speak_async("Đã gửi lời nhắn vào trong lab, vui lòng đợi một lát.")
            if self._on_doorbell_voice:
                try:
                    self._on_doorbell_voice("Có lời nhắn thoại từ ngoài cửa")
                except Exception:
                    logger.exception("on_doorbell_voice callback failed")

    def _is_recording(self) -> bool:
        with self._rec_lock:
            return self._recording

    def trigger_voice_doorbell(self, duration_sec: float = 4.0) -> bool:
        if self.has_intercom_clients():
            return False
        with self._rec_lock:
            if self._recording:
                return False
            self._recording = True
            self._rec_buf.clear()
            self._rec_deadline = time.monotonic() + max(2.0, min(5.0, duration_sec))
        self._bridge.set_mic(True, mode="bell")
        logger.info("Voice trigger detected at door -> recording %.1fs visitor clip", duration_sec)

        def _watchdog() -> None:
            time.sleep(duration_sec + 0.8)
            finish = False
            with self._rec_lock:
                if self._recording:
                    self._recording = False
                    if len(self._rec_buf) > 3200:
                        self._last_bell_pcm = bytes(self._rec_buf)
                        self._last_bell_ts = time.time()
                        finish = True
                    self._rec_buf.clear()
            if finish:
                if not self.has_intercom_clients():
                    self._bridge.set_mic(False, mode="bell")
                self.speak_async("Đã gửi lời nhắn vào trong lab, vui lòng đợi một lát.")
                if self._on_doorbell_voice:
                    self._on_doorbell_voice("Có lời nhắn thoại từ ngoài cửa")
            elif not self.has_intercom_clients():
                self._bridge.set_mic(False, mode="bell")

        threading.Thread(target=_watchdog, daemon=True).start()
        return True

    def get_last_doorbell_pcm(self) -> tuple[bytes, float]:
        with self._rec_lock:
            return self._last_bell_pcm, self._last_bell_ts

    # ---- High-level Event Speech Helpers (Group 1 & Group 3) ----
    def speak_async(self, text: str) -> None:
        clean = (text or "").strip()
        if not clean or not self._bridge.is_online():
            return
        with self._tts_lock:
            if len(self._speak_queue) >= 4:
                self._speak_queue.pop(0)
            self._speak_queue.append(clean)
        self._speak_evt.set()

    def greet_member(self, name: str) -> None:
        who = (name or "").strip()
        if who and who.lower() not in ("unknown", "face", "member"):
            self.speak_async(f"Xin chào {who}, mời vào lab!")
        else:
            self.speak_async("Cửa đã mở, mời vào!")

    def announce_remote_unlock(self) -> None:
        self.speak_async("Cửa đã mở, mời vào!")

    def announce_denied(self, reason: str) -> None:
        if reason == "lockdown":
            self.speak_async("Hệ thống đang khóa khẩn cấp, không thể mở cửa.")
        else:
            self.speak_async("Hiện đang ngoài giờ mở cửa, vui lòng liên hệ quản trị viên.")

    def announce_unknown_face(self) -> None:
        now = time.monotonic()
        if now - self._last_unknown_say_ts < 12.0:
            return
        self._last_unknown_say_ts = now
        self.speak_async("Chưa nhận diện được khuôn mặt. Bạn có thể nhập mã PIN hoặc nói để gọi người trong lab.")

    def announce_security_alert(self, detail: str = "") -> None:
        self._bridge.play_chime("alert")
        self.speak_async(detail or "Cảnh báo bảo mật. Nhập sai mã PIN quá số lần cho phép.")

    # ---- Edge-TTS Synthesis + Disk Cache -> 16kHz Mono PCM16 ----
    def _speak_worker(self) -> None:
        while not self._stop_evt.is_set():
            self._speak_evt.wait(timeout=1.0)
            self._speak_evt.clear()
            while not self._stop_evt.is_set():
                with self._tts_lock:
                    if not self._speak_queue:
                        break
                    text = self._speak_queue.pop(0)
                if self.has_intercom_clients():
                    continue  # Don't talk over live 2-way intercom
                pcm = self._synthesize_cached_pcm(text)
                if pcm:
                    self._bridge.send_speaker_pcm(pcm, pace=True)

    def _synthesize_cached_pcm(self, text: str) -> bytes | None:
        key = hashlib.sha256(f"v2_loud|{self._voice}|{text}".encode("utf-8")).hexdigest()[:24]
        pcm_path = self._cache_dir / f"{key}.pcm"
        if pcm_path.is_file() and pcm_path.stat().st_size > 0:
            return pcm_path.read_bytes()

        ffmpeg_bin = shutil.which("ffmpeg")
        if not ffmpeg_bin:
            logger.debug("ffmpeg not installed; skipping TTS synthesis")
            return None

        try:
            import edge_tts  # type: ignore
        except ImportError:
            logger.debug("edge-tts not installed; skipping TTS synthesis")
            return None

        tmp_mp3 = None
        try:
            with tempfile.NamedTemporaryFile(suffix=".mp3", delete=False) as tf:
                tmp_mp3 = tf.name

            async def _gen() -> None:
                comm = edge_tts.Communicate(text=text, voice=self._voice)
                await comm.save(tmp_mp3)

            asyncio.run(_gen())

            proc = subprocess.run(
                [
                    ffmpeg_bin,
                    "-y",
                    "-i",
                    tmp_mp3,
                    "-af",
                    "highpass=f=220,acompressor=threshold=-18dB:ratio=4:attack=5:release=60,volume=+6dB,alimiter=limit=0.95",
                    "-ac",
                    "1",
                    "-ar",
                    "16000",
                    "-f",
                    "s16le",
                    "pipe:1",
                ],
                capture_output=True,
                timeout=15,
                check=False,
            )
            if proc.returncode == 0 and proc.stdout:
                pcm_path.write_bytes(proc.stdout)
                return proc.stdout
            logger.warning("ffmpeg TTS convert failed (rc=%d)", proc.returncode)
        except Exception as exc:
            logger.warning("Edge-TTS synthesis failed for '%s': %s", text[:40], exc)
        finally:
            if tmp_mp3 and os.path.exists(tmp_mp3):
                try:
                    os.remove(tmp_mp3)
                except OSError:
                    pass
        return None
