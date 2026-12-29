"""Music and news for the desk panel, which cannot run yt-dlp or ffmpeg itself.

The panel asks for a song, waits until it is ready and then fetches its sound as plain PCM, a few seconds at a time and
from any position, so that it can pause for a conversation and go on afterwards. Nothing is saved to disk."""
from __future__ import annotations

import asyncio
import json
import logging
import re
import secrets
import sys
import time
import urllib.request
import xml.etree.ElementTree as ElementTree
from pathlib import Path

logger = logging.getLogger("nuc_hub.music")

SEARCH_TIMEOUT_S = 25
STALL_TIMEOUT_S = 25
BYTES_PER_S = 32000              # 16 kHz mono PCM16
AHEAD = 600 * BYTES_PER_S        # keep loading during a pause and a bad connection
BEHIND = 30 * BYTES_PER_S        # the panel goes back a little after a pause
CHUNK = 8192
MAX_TRACKS = 3
UNUSED_S = 3600
MAX_PLAYED = 30
_VIDEO_ID = re.compile(r"[\w-]{5,20}")

NOT_FOUND = "Không tìm thấy bài này trên YouTube"
TOO_SLOW = "Mạng chậm hoặc YouTube không phản hồi"
NOT_PLAYABLE = "Không phát được bài này"


class Track:
    """One song. It keeps loading while the panel is not reading it."""

    def __init__(self, query: str, played: list[str], command: list[str]):
        self.key = secrets.token_hex(6)
        self.state = "finding"  # then "ready" (there is sound) or "failed"
        self.song_id = self.title = self.message = ""
        self.duration = 0
        self.used = time.monotonic()
        self._data, self._base, self._reader, self._done = bytearray(), 0, 0, False
        self._changed = asyncio.Condition()
        self._loader = asyncio.create_task(self._load({"query": query} if query else {"played": played}, command))

    def info(self) -> dict:
        return {"track": self.key, "state": self.state, "id": self.song_id, "title": self.title,
                "duration": self.duration, "message": self.message}

    async def _notify(self) -> None:
        async with self._changed:
            self._changed.notify_all()

    async def _load(self, request: dict, command: list[str]) -> None:
        proc = errors = None
        try:
            proc = await asyncio.create_subprocess_exec(
                *command, stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE)
            proc.stdin.write(json.dumps(request).encode() + b"\n")
            messages = ""
            deadline = time.monotonic() + SEARCH_TIMEOUT_S
            while True:
                line = await asyncio.wait_for(proc.stderr.readline(), max(0.1, deadline - time.monotonic()))
                text = line.decode("utf-8", "replace")
                if text.startswith("TITLE "):
                    break
                if not line:
                    logger.warning("Nothing found for %s: %s", request, messages[-500:])
                    raise LookupError(NOT_FOUND)
                messages += text
            _, self.song_id, seconds, title = text.split(" ", 3)
            self.duration, self.title = int(seconds), title.strip()
            await self._notify()
            errors = asyncio.create_task(proc.stderr.read())
            while chunk := await asyncio.wait_for(proc.stdout.read(CHUNK), STALL_TIMEOUT_S):
                self._data += chunk
                if self.state == "finding":
                    self.state = "ready"
                await self._notify()
                while self._base + len(self._data) - self._reader > AHEAD:
                    await asyncio.sleep(0.5)
            if self.state != "ready":
                logger.warning("No sound for '%s': %s", self.title, (await errors).decode("utf-8", "replace")[-500:])
                raise LookupError(NOT_PLAYABLE)
        except LookupError as exc:
            self._fail(str(exc))
        except asyncio.TimeoutError:
            logger.warning("Song stalled: %s", self.title or request)
            self._fail(TOO_SLOW)
        except OSError as exc:
            logger.error("Cannot start the music helper: %s", exc)
            self._fail(NOT_PLAYABLE)
        except Exception:
            logger.exception("Loading a song failed")
            self._fail(NOT_PLAYABLE)
        finally:
            self._done = True
            if errors:
                errors.cancel()
            if proc and proc.returncode is None:
                try:
                    proc.kill()
                except ProcessLookupError:
                    pass
                await proc.wait()
        await self._notify()

    def _fail(self, message: str) -> None:
        if self.state == "finding":  # a song that breaks off in the middle just ends
            self.state, self.message = "failed", message

    async def wait(self, seconds: float) -> None:
        """Until something new is known about the song, at most `seconds`."""
        self.used = time.monotonic()
        before = self.info()

        async def change() -> None:
            async with self._changed:
                await self._changed.wait_for(lambda: self.info() != before)

        if self.state == "finding":
            try:
                await asyncio.wait_for(change(), seconds)
            except asyncio.TimeoutError:
                pass

    def has(self, start: int) -> bool:
        """Can the sound be read from this byte on?"""
        return self._base <= start

    async def sound(self, start: int, count: int, wait: float) -> bytes | None:
        """At most `count` bytes from byte `start` on; b"" when nothing has arrived after `wait` seconds; None at the end."""
        self.used = time.monotonic()
        self._reader = start
        old = start - BEHIND - self._base
        if old > CHUNK * 32:
            del self._data[:old]
            self._base += old

        def arrived() -> int:
            return self._base + len(self._data) - start

        async def change() -> None:
            async with self._changed:
                await self._changed.wait_for(lambda: arrived() >= 2 or self._done)

        if arrived() < 2 and not self._done:
            try:
                await asyncio.wait_for(change(), wait)
            except asyncio.TimeoutError:
                return b""
        if arrived() < 2:
            return None
        offset = start - self._base
        return bytes(self._data[offset:offset + min(count, arrived()) // 2 * 2])  # whole samples

    async def close(self) -> None:
        self._loader.cancel()
        await asyncio.gather(self._loader, return_exceptions=True)
        self._done = True
        await self._notify()


class Music:
    def __init__(self, command: list[str] | None = None):
        self._command = command or [sys.executable, str(Path(__file__).with_name("music_worker.py"))]
        self._tracks: dict[str, Track] = {}
        self._closing: set[asyncio.Task] = set()

    def find(self, query: str = "", played: list[str] | None = None) -> Track:
        """Start looking for a song, or without a query for one related to the last song played."""
        query = " ".join(query.split())[:200]
        played = [i for i in played or [] if _VIDEO_ID.fullmatch(i)][-MAX_PLAYED:]
        if not query and not played:
            raise ValueError("Chưa có bài nào để tìm bài tương tự")
        now = time.monotonic()
        for key in sorted(self._tracks, key=lambda k: self._tracks[k].used):
            if len(self._tracks) >= MAX_TRACKS or now - self._tracks[key].used > UNUSED_S:
                self.drop(key)
        track = Track(query, played, self._command)
        self._tracks[track.key] = track
        logger.info("Looking for '%s'", query or "a related song")
        return track

    def get(self, key: str) -> Track | None:
        return self._tracks.get(key)

    def drop(self, key: str) -> None:
        track = self._tracks.pop(key, None)
        if track:
            task = asyncio.create_task(track.close())
            self._closing.add(task)
            task.add_done_callback(self._closing.discard)

    async def stop(self) -> None:
        for key in list(self._tracks):
            self.drop(key)
        await asyncio.gather(*self._closing, return_exceptions=True)


NEWS_URL = "https://vnexpress.net/rss/tin-moi-nhat.rss"
NEWS_CACHE_S = 600


def describe_news(xml: bytes, count: int = 5) -> str:
    titles = [" ".join((item.findtext("title") or "").split()) for item in ElementTree.fromstring(xml).iter("item")]
    return " ".join(f"{i}: {t}." for i, t in enumerate([t for t in titles if t][:count], 1)) or "Chưa có tin nào."


def _fetch(url: str) -> bytes:
    with urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"}), timeout=8) as response:
        return response.read(2_000_000)


class News:
    def __init__(self, fetch=_fetch):
        self._fetch, self._text, self._saved = fetch, "", 0.0

    async def text(self) -> str:
        if not self._text or time.monotonic() - self._saved > NEWS_CACHE_S:
            self._text = describe_news(await asyncio.to_thread(self._fetch, NEWS_URL))
            self._saved = time.monotonic()
        return self._text
