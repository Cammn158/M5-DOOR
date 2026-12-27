"""Finds songs on YouTube (yt-dlp) and streams their sound (ffmpeg) to the speakerphone. Nothing is saved."""
import asyncio
import collections
import logging
import os
import sys
import time

from .audio import FRAME_MS, SPEAKER_RATE, _stop, level

log = logging.getLogger("music")

SEARCH_TIMEOUT_S = 20
STALL_TIMEOUT_S = 25
LEAD_S = 0.6  # sound handed to the speaker ahead of time; keeps the waveform in step with the music
BUFFER_FRAMES = 600_000 // FRAME_MS  # 10 minutes (29 MB): outlasts a pause and a bad connection
_CHUNK = SPEAKER_RATE * FRAME_MS // 1000 * 2


class MusicError(Exception):
    """Message is shown on the screen."""


class YouTube:
    """Keeps one helper process loaded and waiting, so a song starts seconds sooner."""

    def __init__(self):
        self._spare = None  # (process, reading end of its sound)
        self._played = collections.deque(maxlen=30)  # ids, so that related songs do not go round in circles

    async def prepare(self) -> None:
        if self._spare and self._spare[0].returncode is None:
            return
        self._discard()
        receive, send = os.pipe()
        try:
            proc = await asyncio.create_subprocess_exec(
                sys.executable, "-m", "assistant.youtube_worker", stdin=asyncio.subprocess.PIPE, stdout=send,
                stderr=asyncio.subprocess.PIPE)
        except BaseException:
            os.close(receive)
            raise
        finally:
            os.close(send)
        self._spare = proc, receive

    def _discard(self) -> None:
        if self._spare:
            os.close(self._spare[1])
            self._spare = None

    async def stream(self, query):
        """Yield the title of the song found, then its sound as 60 ms PCM16 frames.

        Without a query, that is a song related to the last one."""
        if query is None:
            if not self._played:
                raise MusicError("Chưa có bài nào để tìm bài tương tự")
            query = "RADIO " + " ".join(self._played)
        await self.prepare()
        (finder, receive), self._spare = self._spare, None
        procs, errors = [finder], None
        try:
            try:
                # yt-dlp also does the downloading: YouTube refuses ffmpeg when it opens the address itself.
                procs.append(await asyncio.create_subprocess_exec(
                    "ffmpeg", "-nostdin", "-loglevel", "error", "-probesize", "65536", "-analyzeduration", "0",
                    "-i", "pipe:0", "-vn", "-f", "s16le", "-ac", "1", "-ar", str(SPEAKER_RATE), "-",
                    stdin=receive, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.DEVNULL))
            finally:
                os.close(receive)
            finder.stdin.write(" ".join(query.split()).encode() + b"\n")
            messages = ""
            async with asyncio.timeout(SEARCH_TIMEOUT_S):
                while True:
                    line = (await finder.stderr.readline()).decode("utf-8", "replace")
                    if line.startswith("TITLE "):
                        break
                    if not line:
                        log.warning("Nothing found for '%s': %s", query, messages[-500:])
                        raise MusicError("Không tìm thấy bài này trên YouTube")
                    messages += line
            errors = asyncio.create_task(finder.stderr.read())
            _, song_id, title = line.split(" ", 2)
            self._played.append(song_id)
            yield title.strip()
            try:
                while True:
                    yield await asyncio.wait_for(procs[1].stdout.readexactly(_CHUNK), STALL_TIMEOUT_S)
            except asyncio.IncompleteReadError:
                problem = (await errors).decode("utf-8", "replace").strip()
                if problem:
                    log.warning("yt-dlp: %s", problem[-500:])
        except (BrokenPipeError, ConnectionResetError):
            raise MusicError("Chương trình tìm nhạc gặp lỗi") from None
        except asyncio.TimeoutError:
            raise MusicError("Mạng chậm hoặc YouTube không phản hồi") from None
        finally:
            if errors:
                errors.cancel()
            for proc in procs:
                await _stop(proc)
            await self.prepare()  # for the next song


class _Track:
    """One song. It keeps loading while the music is paused."""

    def __init__(self, sound):
        self.title = ""
        self.done = False
        self._frames = asyncio.Queue(BUFFER_FRAMES)
        self._latest = collections.deque(maxlen=round(LEAD_S * 1000 / FRAME_MS))  # maybe not heard yet when pausing
        self._again = collections.deque()
        self._loader = asyncio.create_task(self._load(sound))

    async def _load(self, sound) -> None:
        end = None
        try:
            async for item in sound:
                await self._frames.put(item)
                await asyncio.sleep(0)
        except MusicError as exc:
            end = exc
        except Exception:
            log.exception("Loading a song failed")
            end = MusicError("Không phát được bài này")
        finally:
            await sound.aclose()
        await self._frames.put(end)

    async def next(self):
        """The title first, then sound; None at the end."""
        item = self._again.popleft() if self._again else await self._frames.get()
        if isinstance(item, MusicError):
            raise item
        if item is None:
            self.done = True
        elif isinstance(item, bytes):
            self._latest.append(item)
        return item

    def rewind(self) -> None:
        """Play the last moment again: it was cut off."""
        self._again.extendleft(reversed(self._latest))
        self._latest.clear()

    async def close(self) -> None:
        self._loader.cancel()
        await asyncio.gather(self._loader, return_exceptions=True)


class Player:
    """Plays songs one after the other. Cancelling run() pauses; calling run() again goes on from there."""

    def __init__(self, stream, display, audio, autoplay: int = 0):
        self._stream, self._display, self._audio, self._autoplay = stream, display, audio, autoplay
        self.queue = collections.deque()  # what to look for; None = something like the last song
        self._track = None
        self._related = 0  # songs that may still follow by themselves

    @property
    def active(self) -> bool:
        return bool(self._track or self.queue)

    @property
    def title(self) -> str:
        return self._track.title if self._track else ""

    async def request(self, query: str) -> None:
        """Play this now, before anything that is waiting."""
        await self._drop()
        self.queue.appendleft(query)

    async def skip(self) -> None:
        await self._drop()
        if not self.queue:
            self.queue.append(None)

    async def stop(self) -> None:
        self.queue.clear()
        self._related = 0
        await self._drop()

    async def _drop(self) -> None:
        track, self._track = self._track, None
        if track:
            await track.close()

    async def run(self) -> None:
        """Returns when there is nothing left to play."""
        try:
            while True:
                by_itself = False
                if self._track is None:
                    if self.queue:
                        query = self.queue.popleft()
                        if query is not None:
                            self._related = self._autoplay
                    elif self._related > 0:
                        query, by_itself = None, True
                        self._related -= 1
                    else:
                        return
                    self._display.state("thinking", f"Đang tìm: {query}" if query else "Đang tìm bài tiếp theo")
                    self._track = _Track(self._stream(query))
                    log.info("Looking for '%s'", query or "a related song")
                try:
                    await self._play(self._track)
                except MusicError as exc:
                    await self._drop()
                    if not by_itself:
                        raise
                    log.warning("No related song: %s", exc)  # nobody asked for it, so just be silent
                    return
                await self._drop()
        finally:
            await self._audio.flush()

    async def _play(self, track) -> None:
        if not track.title:
            track.title = await track.next() or ""
            log.info("Playing '%s'", track.title)
        start = played = 0.0
        try:
            while not track.done:
                frame = await track.next()
                if frame is None:
                    break
                if not played:
                    self._display.state("speaking", track.title)
                    start = time.monotonic()
                await self._audio.play(frame)
                self._display.level(level(frame))
                played += FRAME_MS / 1000
                start = max(start, time.monotonic() - played)  # after a network stall
                await asyncio.sleep(max(0.0, start + played - LEAD_S - time.monotonic()))
            if not played:
                raise MusicError("Không phát được bài này")
            await self._audio.finish()
        except asyncio.CancelledError:
            if not track.done:
                track.rewind()
            raise
