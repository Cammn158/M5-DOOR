"""Conversation logic: ties the screen, the speakerphone and the Xiaozhi server together."""
import asyncio
import collections
import json
import logging
import time
from dataclasses import replace

from websockets.exceptions import ConnectionClosed, WebSocketException

from . import music, opus, xiaozhi
from .audio import FRAME_MS, MIC_RATE, SPEAKER_RATE, AudioError, chime, level
from .endpoint import Ambient, Endpointer
from .shortcuts import calls_by_name, light_command, looks_like_code, song_request

log = logging.getLogger("assistant")

HELLO_TIMEOUT_S = 10
REPLY_TIMEOUT_S = 45
ERROR_SHOWN_S = 4
CONFIRM_SHOWN_S = 1.0
LOCAL_SHOWN_S = 2.0      # the result of a command carried out here, which is not read aloud
RING_PAUSE_S = 0.7
AMBIENT_PREROLL = 1500 // FRAME_MS  # kept from before a voice was noticed
AFTER_TAP_S = 5          # a tap that ends a conversation also means "not now"
MIC_RETRY_S = 5
NOISE_PAUSE_S = 5        # after a second false start in a row; doubles each time, so a noisy room is left alone
MAX_NOISE_PAUSE_S = 60
# Some server sessions never hear anything, without any error. If a session has not understood its first
# sentence after this long (0.5 s is normal), the sentence is sent again over a new connection.
DEAF_SESSION_S = 1.5
# Told that the sentence is over right after its sound, the server often has not worked through that sound yet
# and drops it all (measured: 9 of 18 sentences lost; 4 of 24 after a wait of 0.4 s or more).
SETTLE_S = 0.4
MAX_RECONNECTS = 1       # a second try has never helped: then it was noise, not speech
NOT_UNDERSTOOD_S = 3     # no transcript after a sentence: it was probably noise, listen again
SLOW_SERVER_S = 9        # the same for the first sentence after a tap or wake word: a busy server takes 5 s
MAX_NOT_UNDERSTOOD = 3   # in a row, then the conversation ends
PREROLL_FRAMES = 8       # sent from before the speech was detected, so the first word is whole
PREBUFFER_FRAMES = 10_000 // FRAME_MS  # speech kept while the connection is still opening


class ServerSilent(Exception):
    pass


class NothingUnderstood(Exception):
    """Somebody called us on purpose, but the server never made out a word."""


class Conversation:
    """From wake word (or tap) until silence, a tap, or the server hanging up."""

    def __init__(self, cfg, display, audio, new_link, tools=None, heard=None, room=None, brief=False):
        self.cfg, self.display, self.audio, self.tools = cfg, display, audio, tools
        self._new_link = new_link
        self._room = room  # keeps learning how loud the room is
        self.link = None
        self._tool_jobs = set()
        self.state = "connecting"
        # Started by a voice: the open microphone and what it has already recorded.
        self._auto = heard is not None
        self.addressed = not (self._auto and cfg.auto_needs_name)  # somebody is talking to us
        self._brief = brief or self._auto  # do not wait long for (more) words
        self._frames, recorded = heard or (None, [])
        self._mic = collections.deque(recorded, maxlen=PREBUFFER_FRAMES)
        self._mic_ready = asyncio.Event()
        self._since = self._active = time.monotonic()
        self._decoder = None
        self._sentence = Endpointer(cfg.end_silence_ms, cfg.max_sentence_s, FRAME_MS)
        self._preroll = collections.deque(maxlen=PREROLL_FRAMES)
        self._understood = True
        self._misses = 0
        self._asked = False  # the server knows that the sentence is over
        self._packets = []  # the current sentence, kept until the server has understood it
        self._heard = False  # this server session has understood something
        self._resend = False
        self._reconnects = 0
        self._voiced = False  # something of this answer was heard
        self.understood_any = False
        self.song = None      # music asked for: the conversation ends and it is played
        if tools:
            tools.reset()
        self.over = False     # nothing more to say, e.g. back to the music
        self._local = False   # this sentence was carried out here, the AI must not do it again
        self._light = None    # task carrying out a light command from this sentence

    def _enter(self, state: str, text: str = "") -> None:
        self.state = state
        self._since = self._active = time.monotonic()
        if state == "listening":
            self._sentence.reset()
            self._preroll.clear()
            self._packets = []
        self.display.state(state, text)

    async def run(self) -> None:
        self._enter("connecting")
        if self._auto:
            self.display.state("listening")  # they are already talking
        capture = asyncio.create_task(self._capture())
        jobs = []
        try:
            if not self._auto:
                await self.audio.play(chime())
                await self.audio.finish()
            while True:
                self.link = self._new_link()
                async with self.link:
                    await self.link.send_hello()
                    jobs = [asyncio.create_task(c) for c in (self._receive(), self._transmit(), self._watch())]
                    done, _ = await asyncio.wait([capture, *jobs], return_when=asyncio.FIRST_COMPLETED)
                    for job in done:
                        job.result()  # re-raise failures
                    for job in jobs:
                        job.cancel()
                    await asyncio.gather(*jobs, return_exceptions=True)
                if not self._resend:
                    break
        finally:
            jobs += [capture, *self._tool_jobs]
            for job in jobs:
                job.cancel()
            await asyncio.gather(*jobs, return_exceptions=True)
            await self.audio.flush()

    async def interrupt(self) -> None:
        """Cut the answer short and listen again."""
        if self.state != "speaking":
            return
        self._enter("listening")  # first: late audio of the old answer is now dropped
        self._mic.clear()
        await self.audio.flush()
        await self.link.abort()
        await self.link.listen()

    async def _capture(self) -> None:
        frames = self._frames or self.audio.mic_frames()
        try:
            async for frame in frames:
                if self._room and self.state != "speaking":
                    self._room.learn(level(frame))
                if self.state not in ("connecting", "listening"):
                    continue
                self._mic.append(frame)
                self._mic_ready.set()
        finally:
            await frames.aclose()

    async def _transmit(self) -> None:
        encoder = opus.Encoder(MIC_RATE)
        while True:
            await self._mic_ready.wait()
            self._mic_ready.clear()
            while self._mic and self.state == "listening":
                frame = self._mic.popleft()
                loud = level(frame)
                done = self._sentence.feed(loud)
                self.display.level(loud)
                self._preroll.append(frame)
                if not self._sentence.speaking:
                    continue
                self._active = time.monotonic()
                while self._preroll and self.state == "listening":
                    packet = encoder.encode(self._preroll.popleft())
                    self._packets.append(packet)
                    await self.link.ws.send(packet)
                if done and self.state == "listening":
                    self._understood = False
                    self._enter("thinking")
                    await self._finish_sentence()

    async def _finish_sentence(self) -> None:
        self._asked = False
        await asyncio.sleep(SETTLE_S)
        if self.state == "thinking":
            await self.link.sentence_done()
            self._asked = True
            self._since = time.monotonic()  # the server has to answer from now on

    async def _receive(self) -> None:
        try:
            async for msg in self.link.ws:
                if isinstance(msg, bytes):
                    await self._on_speech(msg)
                else:
                    await self._on_message(json.loads(msg))
                if self.song or self.over:
                    return
        except ConnectionClosed as exc:
            log.info("Server closed the connection: %s", exc)
        if self.state == "connecting":
            raise ServerSilent("closed before hello")
        if self.state == "speaking":
            await self.audio.finish()  # let a goodbye be heard to the end

    async def _on_speech(self, packet: bytes) -> None:
        if self.state != "speaking":
            return
        pcm = self._decoder.decode(packet)
        await self.audio.play(pcm)
        self._voiced = True
        self.display.level(level(pcm))
        self._active = time.monotonic()

    async def _on_message(self, msg: dict) -> None:
        kind, state, text = msg.get("type"), msg.get("state"), msg.get("text") or ""
        if kind == "hello":
            self.link.on_hello(msg)
            await self.link.listen()
            if self._resend:
                self._resend = False
                self._since = time.monotonic()
                for packet in self._packets:
                    await self.link.ws.send(packet)
                await self._finish_sentence()
                return
            self._enter("listening")
            self._mic_ready.set()  # send what was said while connecting
        elif kind == "mcp" and self.tools:
            # In the background: a device may take a moment, and the voice must not stall.
            job = asyncio.create_task(self._run_tool(msg.get("payload") or {}))
            self._tool_jobs.add(job)
            job.add_done_callback(self._tool_jobs.discard)
        elif kind == "stt" and text and self.state in ("listening", "thinking"):
            self.understood_any = True
            log.info("User (%s, %.1f s): %s", self.state, time.monotonic() - self._since, text)
            command = self.tools.local(text) if self.tools else None
            self._local = command is not None
            if command:
                self.addressed = True
                await self._run_local(text, command)
                return
            self.song = song_request(text) if self.tools else None
            if self.song:
                self._heard = self._understood = True
                await self.link.abort()  # the AI's own answer is not needed
                return
            changes = light_command(text) if self.tools else None
            self.addressed = self.addressed or bool(changes) or calls_by_name(text, self.cfg.names)
            if not self.addressed:
                log.info("Not talking to us, staying out of it")
                await self.link.abort()
                self.over = True
                return
            self._light = asyncio.create_task(self.tools.light(changes)) if changes else None
            if self._light:
                self._tool_jobs.add(self._light)
                self._light.add_done_callback(self._tool_jobs.discard)
            self._understood = self._heard = True
            self._misses = 0
            if self.state == "thinking":
                self._active = time.monotonic()
                self.display.text(text)
            else:
                self._enter("thinking", text)
        elif kind == "tts" and state == "start" and self.state in ("listening", "thinking"):
            self._decoder = opus.Decoder(SPEAKER_RATE)
            self._voiced = False
            self._enter("speaking")
        elif kind == "tts" and state == "sentence_start" and self.state == "speaking" and text:
            if looks_like_code(text):
                log.info("Assistant is reading code, cutting it off: %s", text)
                await self.link.abort()
                await self._end_answer()
            else:
                log.info("Assistant: %s", text)
                self.display.text(text)
        elif kind == "tts" and state == "stop" and self.state == "speaking":
            await self._end_answer()

    async def _run_local(self, text: str, command) -> None:
        """A command that needs no AI: do it, show the result, then listen again."""
        self._heard = self._understood = True
        self._misses = 0
        self._enter("thinking", text)
        await self.link.abort()
        done, sentence, end = await command
        self.display.text(sentence)
        await self.audio.play(chime() if done else chime(tones=(660, 440)))
        await self.audio.finish()
        await asyncio.sleep(CONFIRM_SHOWN_S if end else LOCAL_SHOWN_S)
        if end:
            self.over = True
            return
        self._mic.clear()
        await self.link.listen()
        self._enter("listening")

    async def _end_answer(self) -> None:
        if self._light:
            done, sentence = await self._light
            if not self._voiced or not done:  # the AI said nothing useful, or promised too much
                self.display.text(sentence)
                await self.audio.play(chime() if done else chime(tones=(660, 440)))
                await asyncio.sleep(CONFIRM_SHOWN_S)
        await self.audio.finish()
        if self.tools and self.tools.song:  # the AI asked for music
            self.song = self.tools.song
            return
        if self.tools and self.tools.end:
            self.over = True
            return
        if self.state == "speaking":  # not interrupted while draining
            self._mic.clear()
            await self.link.listen()
            self._enter("listening")

    async def _run_tool(self, request: dict) -> None:
        try:
            if self._local and request.get("method") == "tools/call":
                log.info("Tool call ignored, already done here")
                return
            response = await self.tools.handle(request)
            if response is not None:
                await self.link.reply_tool(response)
        except ConnectionClosed:
            pass  # the receiver ends the conversation
        except Exception:
            log.exception("Tool request failed")

    async def _watch(self) -> None:
        """Returns (ending the conversation) on silence; raises when the server stops answering."""
        while True:
            await asyncio.sleep(0.25)
            now = time.monotonic()
            quiet, total = now - self._active, now - self._since
            if self.state == "listening" and quiet > (
                    self.cfg.auto_idle_timeout_s if self._brief else self.cfg.idle_timeout_s):
                log.info("No speech, ending the conversation")
                return
            if self._resend:
                if total > HELLO_TIMEOUT_S:
                    raise ServerSilent("no hello after reconnecting")
                continue
            if (self.state == "thinking" and self._asked and not self._heard and self._reconnects < MAX_RECONNECTS
                    and total > DEAF_SESSION_S):
                log.info("The server session hears nothing, sending the sentence over a new connection")
                self._reconnects += 1
                self._resend = True
                self._since = now
                return
            if self.state == "thinking" and not self._understood and total > (
                    NOT_UNDERSTOOD_S if self._auto or self.understood_any or self._misses else SLOW_SERVER_S):
                self._misses += 1
                log.info("Nothing understood (%d)", self._misses)
                if self._misses >= (1 if self._auto else MAX_NOT_UNDERSTOOD):
                    if not self._auto and not self.understood_any:
                        raise NothingUnderstood
                    return
                self._mic.clear()
                await self.link.listen()
                self._enter("listening")
                self._understood = True
            if self.state == "connecting" and total > HELLO_TIMEOUT_S:
                raise ServerSilent("no hello")
            if self.state in ("thinking", "speaking") and quiet > REPLY_TIMEOUT_S:
                raise ServerSilent(f"no data while {self.state}")


class Assistant:
    def __init__(self, cfg, device_id, client_id, display, audio, check_in=xiaozhi.check_in, tools=None,
                 stream=None):
        self.cfg, self.device_id, self.client_id = cfg, device_id, client_id
        self.display, self.audio = display, audio
        self._check_in = check_in
        self._tools = tools
        self._info = None
        self._talk = None  # current Conversation
        self._task = None
        self.player = music.Player(stream, display, audio, cfg.autoplay_songs)
        self._playing = self._ringing = False
        self._halting = False  # the current task is being replaced: it must not start the next one
        self._false_starts = 0  # conversations in a row started by a noise
        self._due = collections.deque()  # reminders that still have to ring
        self._jobs = set()
        self._ambient = Ambient(cfg.auto_min_level, cfg.auto_above_normal)
        self._ambient_task = None
        self._heard = None  # (open microphone, recorded frames) when a voice was noticed
        self.events = asyncio.Queue()

    async def run(self) -> None:
        try:
            await self._run()
        finally:
            self._halting = True
            await self._stop_ambient()
            await self.player.stop()

    def on_due(self, reminder) -> None:
        """A reminder's moment has come."""
        action = reminder.action or {}
        if "light" in action or "stop_music" in action:
            job = asyncio.create_task(self._act(reminder))
            self._jobs.add(job)
            job.add_done_callback(self._jobs.discard)
        else:
            self._ring_soon(reminder)

    def _ring_soon(self, reminder) -> None:
        self._due.append(reminder)
        self.events.put_nowait("due")

    async def _act(self, reminder) -> None:
        if "stop_music" in reminder.action:
            if self._playing:
                self._task.cancel()
            elif self.player.active:  # paused for a conversation
                await self.player.stop()
            return
        done, sentence = await self._tools.light(reminder.action["light"])
        if not done:  # nobody may be watching, so say it aloud
            self._ring_soon(replace(reminder, text=f"{reminder.text}: {sentence}", action=None))

    def _start(self, work) -> None:
        self._task = asyncio.create_task(work)

    async def _halt(self) -> None:
        """Pause the music or silence the alarm, to do something else."""
        self._halting = True
        try:
            self._task.cancel()
            await asyncio.gather(self._task, return_exceptions=True)
        finally:
            self._halting = False

    async def _boot(self) -> None:
        try:
            await self._register()
            log.info("Ready")
        finally:
            self._after()

    def _after(self, pause: float = 0) -> None:
        """A task has ended: what is next?"""
        if self._halting:
            return
        if self._due:
            self._start(self._ring(self._due.popleft()))
        elif self._info is None:
            self._start(self._boot())
        elif self.player.active:
            self._start(self._music())
        else:
            self.display.state("idle")
            self._start_ambient(pause)

    def _start_ambient(self, delay: float = 0) -> None:
        if self.cfg.auto_listen:
            self._ambient_task = asyncio.create_task(self._listen_to_room(delay))

    async def _stop_ambient(self) -> None:
        if self._ambient_task:
            self._ambient_task.cancel()
            await asyncio.gather(self._ambient_task, return_exceptions=True)
            self._ambient_task = None

    async def _listen_to_room(self, delay: float) -> None:
        """Waits for a voice above the room's normal level. Nothing recorded here leaves the Pi before that."""
        await asyncio.sleep(delay)
        while True:
            frames, recorded, keep = self.audio.mic_frames(), collections.deque(maxlen=AMBIENT_PREROLL), False
            try:
                async for frame in frames:
                    recorded.append(frame)
                    loud = level(frame)
                    threshold = self._ambient.threshold
                    if self._ambient.feed(loud):
                        log.info("Voice noticed: level %d, needed %d, room %d", loud, threshold, self._ambient.normal)
                        self._heard, keep = (frames, list(recorded)), True
                        self.events.put_nowait("voice")
                        return
            except AudioError as exc:
                log.warning("Cannot listen to the room: %s", exc)
            finally:
                if not keep:
                    await frames.aclose()
            await asyncio.sleep(MIC_RETRY_S)

    async def _run(self) -> None:
        self._start(self._boot())
        while True:
            await asyncio.sleep(0)  # a task that was just started must run before it can be cancelled properly
            event = await self.events.get()
            log.info("Event: %s", event)
            if event == "due":
                if not self._due or self._heard:
                    continue  # rung already, or somebody just began to speak: afterwards
                if self._task and not self._task.done():
                    if self._talk or self._ringing:
                        continue  # afterwards
                    await self._halt()  # music, or trying to reach the server: an alarm does not need it
                await self._stop_ambient()
                self._start(self._ring(self._due.popleft()))
                continue
            if self._info is None:
                if self._ringing:
                    self._task.cancel()
                continue  # not ready for a conversation
            ending = self._talk and self._talk.over  # a conversation that no longer listens
            if event == "wake" and (self._playing or self._ringing or ending):  # be quiet and listen
                await self._halt()
            if self._task and not self._task.done():
                if event == "voice":
                    continue
                if event == "wake" and self._talk:
                    self._talk.addressed = True  # it had started by itself, but now they do mean us
                if self._talk and self._talk.state == "speaking":
                    try:
                        await self._talk.interrupt()
                    except (WebSocketException, OSError) as exc:
                        log.warning("Interrupt failed: %s", exc)
                elif event == "tap":
                    self._task.cancel()
            else:
                await self._stop_ambient()
                heard, self._heard = self._heard, None
                if event == "voice" and heard is None:
                    continue  # already used by the conversation that a tap started
                self._start(self._converse(heard))

    async def _register(self) -> None:
        """Check in with the server; shows the activation code until the device has been added."""
        delay = 2
        while True:
            try:
                info = await asyncio.to_thread(self._check_in, self.cfg.ota_url, self.device_id, self.client_id)
            except (OSError, ValueError) as exc:
                log.warning("Check-in failed: %s", exc)
                self.display.state("error", "Chưa kết nối được server xiaozhi")
                await asyncio.sleep(delay)
                delay = min(delay * 2, 30)
                continue
            if not info.code:
                self._info = info
                return
            log.warning("Add this device on the Xiaozhi console with code %s (MAC %s)", info.code, self.device_id)
            self.display.state("activate", info.code)
            await asyncio.sleep(10)

    async def _converse(self, heard=None) -> None:
        problem, pause = "", 0
        try:
            self._talk = Conversation(self.cfg, self.display, self.audio,
                                      lambda: xiaozhi.Link(self._info, self.device_id, self.client_id), self._tools, heard,
                                      self._ambient, brief=self.player.active)
            await self._talk.run()
            if self._talk.understood_any or not heard:
                self._false_starts = 0
            else:
                self._false_starts += 1
                if self._false_starts > 1:
                    pause = min(MAX_NOISE_PAUSE_S, NOISE_PAUSE_S * 2 ** (self._false_starts - 2))
                    log.info("Only noise (%d in a row), not listening for %d s", self._false_starts, pause)
            if self._talk.song:
                await self.player.request(self._talk.song)
        except asyncio.CancelledError:
            log.info("Stopped by the user")
            pause = AFTER_TAP_S
        except NothingUnderstood:
            log.warning("Nothing understood at all: noise, or the server is overloaded")
            problem = "Chưa nghe ra lời nào. Có thể server đang quá tải, thử lại sau nhé"
        except AudioError as exc:
            log.error("Audio: %s", exc)
            problem = "Không dùng được loa hoặc mic"
        except (WebSocketException, OSError, ServerSilent) as exc:
            log.error("Server: %s", exc)
            problem = "Mất kết nối với server xiaozhi"
        except Exception:
            log.exception("Conversation failed")
            problem = "Chương trình gặp lỗi"
        finally:
            self._talk = None
        try:
            if problem:
                self.display.state("error", problem)
                await asyncio.sleep(ERROR_SHOWN_S)
                await self._register()  # the address or token may have changed
        finally:  # a tap dismisses the error
            self._after(pause)

    async def _music(self) -> None:
        problem, pause = "", 0
        self._playing = True
        try:
            await self.player.run()
        except asyncio.CancelledError:
            if not self._halting:  # not paused but stopped by a tap
                log.info("Music stopped")
                pause = AFTER_TAP_S
                await self.player.stop()
        except music.MusicError as exc:
            log.error("Music: %s", exc)
            problem = str(exc)
        except (AudioError, OSError) as exc:
            log.error("Audio: %s", exc)
            problem = "Không dùng được loa hoặc mic"
            await self.player.stop()
        except Exception:
            log.exception("Music failed")
            problem = "Chương trình gặp lỗi"
            await self.player.stop()
        finally:
            self._playing = False
        try:
            if problem:
                self.display.state("error", problem)
                await asyncio.sleep(ERROR_SHOWN_S)
        finally:
            self._after(pause)

    async def _ring(self, reminder) -> None:
        """Rings until tapped away; "wake" silences it too and starts a conversation."""
        pause = 0
        self._ringing = True
        try:
            song = (reminder.action or {}).get("song")
            if song:
                await self.player.request(song)
                return
            end = time.monotonic() + self.cfg.ring_s
            self.display.state("speaking", reminder.text or "Tới giờ rồi")
            while time.monotonic() < end:
                try:
                    await self.audio.play(chime(tones=(880, 1175, 880, 1175)))
                    self.display.level(70)
                    await self.audio.finish()
                except (AudioError, OSError) as exc:
                    log.error("Cannot ring: %s", exc)  # it is still on the screen
                self.display.level(0)
                await asyncio.sleep(RING_PAUSE_S)
        except asyncio.CancelledError:
            log.info("Alarm silenced")
            pause = AFTER_TAP_S
        finally:
            self._ringing = False
            await self.audio.flush()
            self._after(pause)

