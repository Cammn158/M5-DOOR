"""Runs the assistant against a fake Xiaozhi server, screen and speakerphone.

    python -m pytest tests        (set OPUS_LIB if libopus is not installed system-wide)
"""
import asyncio
import json
import math
import struct
import sys
from pathlib import Path

import pytest
from websockets.asyncio.server import serve

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from assistant import app as app_module  # noqa: E402
from assistant import audio, opus, xiaozhi  # noqa: E402
from assistant.app import Assistant  # noqa: E402
from assistant.config import Config  # noqa: E402
from assistant.display import clean_text  # noqa: E402


def tone(rate, ms=60, amplitude=9000):
    n = rate * ms // 1000
    return struct.pack(f"<{n}h", *(int(amplitude * math.sin(2 * math.pi * 440 * i / rate)) for i in range(n)))


class FakeDisplay:
    def __init__(self):
        self.states, self.texts, self.levels = [], [], []

    def state(self, name, text=""):
        self.states.append(name)
        if text:
            self.texts.append(text)

    def text(self, text):
        self.texts.append(text)

    def level(self, percent):
        self.levels.append(percent)


class FakeAudio:
    """Mic at 6x real time; `talking`: True = sentences with pauses, "nonstop" = noise, False = silence."""

    def __init__(self, talking=True, drain_s=0.0, fail=False):
        self.talking, self.drain_s, self.fail = talking, drain_s, fail
        self.played, self.flushes, self.mic_open = [], 0, 0
        self._stop = asyncio.Event()

    async def mic_frames(self):
        if self.fail:
            raise audio.AudioError("no USB speakerphone found")
        self.mic_open += 1
        count = 0
        try:
            while True:
                await asyncio.sleep(0.01)
                loud = self.talking == "nonstop" or (self.talking and count % 30 < 12)
                count += 1
                yield tone(16000) if loud else bytes(audio.MIC_FRAME_BYTES)
        finally:
            self.mic_open -= 1

    async def play(self, pcm):
        self.played.append(len(pcm))

    async def finish(self):
        self._stop.clear()
        if self.drain_s and len(self.played) > 1:  # the first sound is the chime
            try:
                await asyncio.wait_for(self._stop.wait(), self.drain_s)
            except asyncio.TimeoutError:
                pass

    async def flush(self):
        self.flushes += 1
        self._stop.set()


class FakeServer:
    """Answers when told the sentence is over; hangs up after `turns` answers."""

    def __init__(self, turns=99, silent=False, deaf_sessions=0, stop_after_answer=True):
        self.turns, self.deaf_sessions = turns, deaf_sessions
        self.silent, self.stop_after_answer = silent, stop_after_answer
        self.messages, self.headers, self.mic_pcm, self.audio_while_speaking = [], None, 0, 0

    async def handler(self, ws):
        self.headers = ws.request.headers
        decoder, encoder = opus.Decoder(16000), opus.Encoder(24000)
        answers = 0
        deaf, self.deaf_sessions = self.deaf_sessions > 0, self.deaf_sessions - 1
        listening = False
        async for msg in ws:
            if isinstance(msg, bytes):
                self.mic_pcm += len(decoder.decode(msg))
                if not listening:
                    self.audio_while_speaking += 1
                    continue
                continue
            data = json.loads(msg)
            self.messages.append(data)
            if data["type"] == "listen" and data["state"] == "stop":
                listening = False
                if self.silent or deaf:
                    continue
                answers += 1
                await ws.send(json.dumps({"type": "stt", "text": "Mấy giờ rồi?"}))
                await ws.send(json.dumps({"type": "tts", "state": "start"}))
                await ws.send(json.dumps({"type": "tts", "state": "sentence_start", "text": "Bây giờ là 4 giờ 😀"}))
                for _ in range(10):
                    await ws.send(encoder.encode(tone(24000)))
                if self.stop_after_answer:
                    await ws.send(json.dumps({"type": "tts", "state": "stop"}))
                if answers >= self.turns:
                    return
                continue
            if data["type"] == "hello":
                await ws.send(json.dumps({"type": "hello", "session_id": "s1", "audio_params": {"sample_rate": 24000}}))
            elif data["type"] == "listen":
                listening = True


async def until(condition, timeout=5.0):
    async with asyncio.timeout(timeout):
        while not condition():
            await asyncio.sleep(0.01)


def scenario(server, audio_args, script, auto_listen=False, **cfg):
    async def body():
        async with serve(server.handler, "127.0.0.1", 0) as ws_server:
            port = ws_server.sockets[0].getsockname()[1]
            info = xiaozhi.CheckIn(f"ws://127.0.0.1:{port}/", "secret")
            display, fake_audio = FakeDisplay(), FakeAudio(**audio_args)
            assistant = Assistant(Config(auto_listen=auto_listen, **cfg), "aa:bb:cc:dd:ee:ff", "uuid", display, fake_audio, lambda *a: info)
            runner = asyncio.create_task(assistant.run())
            await until(lambda: "idle" in display.states)
            await asyncio.sleep(0.02)
            await script(assistant, display, fake_audio)
            runner.cancel()
            if assistant._task:
                assistant._task.cancel()
                await asyncio.gather(assistant._task, return_exceptions=True)
            await asyncio.gather(runner, return_exceptions=True)
            await assistant._stop_ambient()
            assert fake_audio.mic_open == 0, "microphone left open"
    asyncio.run(body())


def test_full_turn_then_hangup():
    server = FakeServer(turns=1)

    async def script(assistant, display, fake_audio):
        assistant.events.put_nowait("wake")
        await until(lambda: display.states[-1] == "idle" and len(display.states) > 1)
        assert display.states[:5] == ["idle", "connecting", "listening", "thinking", "speaking"]
        assert "error" not in display.states
        assert "Mấy giờ rồi?" in display.texts
        assert fake_audio.played[1:] == [1440 * 2] * 10  # 60 ms at 24 kHz, after the chime
        assert max(display.levels) > 50

    scenario(server, {}, script)
    assert server.headers["Authorization"] == "Bearer secret"
    assert server.headers["Device-Id"] == "aa:bb:cc:dd:ee:ff"
    assert server.mic_pcm >= 5 * audio.MIC_FRAME_BYTES


def test_keeps_listening_after_each_answer():
    server = FakeServer()

    async def script(assistant, display, fake_audio):
        assistant.events.put_nowait("tap")
        await until(lambda: display.states.count("speaking") >= 3)

    scenario(server, {}, script)
    assert sum(m.get("state") == "stop" for m in server.messages) >= 3
    assert all(m["session_id"] == "s1" for m in server.messages if m["type"] == "listen")


@pytest.mark.parametrize("deaf", [1])
def test_sentence_is_repeated_when_a_server_session_is_deaf(monkeypatch, deaf):
    monkeypatch.setattr(app_module, "DEAF_SESSION_S", 0.2)
    server = FakeServer(turns=1, deaf_sessions=deaf)

    async def script(assistant, display, fake_audio):
        assistant.events.put_nowait("wake")
        await until(lambda: "speaking" in display.states)
        assert display.states[:5] == ["idle", "connecting", "listening", "thinking", "speaking"]

    scenario(server, {}, script)
    assert [m.get("state", m["type"]) for m in server.messages] == ["hello", "start", "stop"] * (deaf + 1)


def test_starts_by_itself_when_someone_speaks():
    server = FakeServer(turns=1)

    async def script(assistant, display, fake_audio):
        await until(lambda: "speaking" in display.states)
        await until(lambda: display.states[-1] == "idle")
        await until(lambda: display.states.count("speaking") >= 2)  # and again after the first conversation
        assert "error" not in display.states
        assert set(fake_audio.played) == {1440 * 2}, "no chime over someone who is talking"

    scenario(server, {}, script, auto_listen=True, auto_needs_name=False)


def test_stays_out_of_other_peoples_conversations():
    server = FakeServer()

    async def script(assistant, display, fake_audio):
        await until(lambda: sum(m["type"] == "abort" for m in server.messages) >= 2)
        assert "speaking" not in display.states and fake_audio.played == [] and display.texts == []
        assistant.events.put_nowait("wake")  # an explicit call is always answered
        await until(lambda: "speaking" in display.states)

    scenario(server, {}, script, auto_listen=True)


def test_answers_to_its_name_and_then_keeps_talking():
    server = FakeServer()

    async def script(assistant, display, fake_audio):
        await until(lambda: display.states.count("speaking") >= 2)
        assert display.states.count("idle") == 1

    from unittest.mock import patch
    calls = iter([True] + [False] * 99)
    with patch.object(app_module, "calls_by_name", lambda *a: next(calls)):
        scenario(server, {}, script, auto_listen=True)


def test_quiet_room_never_connects_and_tap_still_works():
    server = FakeServer()

    async def script(assistant, display, fake_audio):
        await asyncio.sleep(0.6)
        assert server.messages == [] and display.states == ["idle"] and fake_audio.mic_open == 1
        assistant.events.put_nowait("tap")
        await until(lambda: display.states[-1] == "listening")
        assert fake_audio.mic_open == 1, "the speakerphone can only be opened once"

    scenario(server, {"talking": False}, script, auto_listen=True)


def test_silence_ends_conversation():
    async def script(assistant, display, fake_audio):
        assistant.events.put_nowait("wake")
        await until(lambda: display.states[-1] == "listening")
        await until(lambda: display.states[-1] == "idle")
        assert "error" not in display.states

    scenario(FakeServer(silent=True), {"talking": False}, script, idle_timeout_s=0.5)


def test_noise_cannot_hold_the_conversation_open_forever(monkeypatch):
    monkeypatch.setattr(app_module, "SLOW_SERVER_S", 0.4)
    monkeypatch.setattr(app_module, "ERROR_SHOWN_S", 0.05)
    monkeypatch.setattr(app_module, "NOT_UNDERSTOOD_S", 0.2)
    monkeypatch.setattr(app_module, "DEAF_SESSION_S", 0.1)

    async def script(assistant, display, fake_audio):
        assistant.events.put_nowait("wake")
        await until(lambda: display.states[-1] == "listening")
        await until(lambda: display.states[-1] == "idle")

        assert "error" in display.states and any("quá tải" in t for t in display.texts), "tell them, do not just stop"

    scenario(FakeServer(silent=True), {"talking": "nonstop"}, script, max_sentence_s=1.0)


def test_slow_server_is_waited_for(monkeypatch):
    monkeypatch.setattr(app_module, "NOT_UNDERSTOOD_S", 0.3)
    monkeypatch.setattr(app_module, "DEAF_SESSION_S", 0.2)
    server = FakeServer(turns=1)
    real = server.handler

    async def slow(ws):
        class Slow:
            request = ws.request
            send = staticmethod(ws.send)

            async def __aiter__(self):
                async for msg in ws:
                    if isinstance(msg, str) and json.loads(msg).get("state") == "stop":
                        await asyncio.sleep(1.2)
                    yield msg
        await real(Slow())
    server.handler = slow

    async def script(assistant, display, fake_audio):
        assistant.events.put_nowait("wake")
        await until(lambda: "speaking" in display.states)

    scenario(server, {}, script)


def test_tap_while_listening_ends_conversation():
    async def script(assistant, display, fake_audio):
        assistant.events.put_nowait("wake")
        await until(lambda: display.states[-1] == "listening")
        assistant.events.put_nowait("tap")
        await until(lambda: display.states[-1] == "idle", timeout=3)
        assert "error" not in display.states

    scenario(FakeServer(silent=True), {}, script)


@pytest.mark.parametrize("event", ["wake", "tap"])
@pytest.mark.parametrize("server_done", [True, False])
def test_interrupting_an_answer(event, server_done):
    server = FakeServer(stop_after_answer=server_done)

    async def script(assistant, display, fake_audio):
        assistant.events.put_nowait("wake")
        await until(lambda: display.states[-1] == "speaking" and len(fake_audio.played) > 5)
        assistant.events.put_nowait(event)
        await until(lambda: display.states[-1] == "listening", timeout=2)
        assert fake_audio.flushes == 1
        await until(lambda: display.states.count("speaking") == 2)  # the next question works
        assert "error" not in display.states

    scenario(server, {"drain_s": 30}, script)
    assert [m.get("state", m["type"]) for m in server.messages[:5]] == ["hello", "start", "stop", "abort", "start"]


def test_missing_speakerphone_shows_error_and_tap_dismisses_it():
    async def script(assistant, display, fake_audio):
        assistant.events.put_nowait("wake")
        await until(lambda: display.states[-1] == "error")
        assert "loa" in display.texts[-1]
        assistant.events.put_nowait("tap")
        await until(lambda: display.states[-1] == "idle", timeout=2)

    scenario(FakeServer(), {"fail": True}, script)


def test_server_down_recovers(monkeypatch):
    monkeypatch.setattr(app_module, "ERROR_SHOWN_S", 0.1)

    async def script(assistant, display, fake_audio):
        good, assistant._info = assistant._info, xiaozhi.CheckIn("ws://127.0.0.1:1/")
        assistant.events.put_nowait("wake")
        await until(lambda: display.states[-1] == "error", timeout=8)
        await until(lambda: display.states[-1] == "idle")
        assert assistant._info == good
        assistant.events.put_nowait("wake")
        await until(lambda: "speaking" in display.states)

    scenario(FakeServer(), {}, script)


def test_activation_code_is_shown_until_device_is_added(monkeypatch):
    real_sleep = asyncio.sleep
    monkeypatch.setattr(app_module.asyncio, "sleep", lambda s: real_sleep(min(s, 0.01)))
    answers = [xiaozhi.CheckIn(code="123456"), xiaozhi.CheckIn("ws://x/", code="123456"), xiaozhi.CheckIn("ws://x/")]

    async def body():
        display = FakeDisplay()
        assistant = Assistant(Config(), "m", "c", display, None, lambda *a: answers.pop(0))
        await assistant._register()
        assert display.states == ["activate", "activate"] and display.texts == ["123456"] * 2

    asyncio.run(body())


def test_check_in_parsing():
    parsed = xiaozhi.parse_check_in({"websocket": {"url": "wss://h/", "token": None}, "activation": {"code": 42}})
    assert (parsed.ws_url, parsed.ws_token, parsed.code) == ("wss://h/", "", "42")
    with pytest.raises(ValueError):
        xiaozhi.parse_check_in({"firmware": {}})


def test_clean_text():
    assert clean_text("Chào  bạn 😀!\nĐược ạ") == "Chào bạn ! Được ạ"
    assert clean_text("e\u0302\u0301") == "ế"  # combining marks are composed
    assert clean_text("中文 Привет ok") == "ok"
    assert len(clean_text("ế" * 500).encode()) <= 400


def test_level_and_device_lookup(tmp_path):
    assert audio.level(bytes(1920)) == 0
    assert 50 < audio.level(tone(16000)) <= 100
    for card, name, body in (("card0", "vc4hdmi", "Playback:\n"), ("card1", "J410", "x\nPlayback:\n  a\nCapture:\n")):
        (tmp_path / card).mkdir()
        (tmp_path / card / "id").write_text(name + "\n")
        (tmp_path / card / "stream0").write_text(body)
    assert audio.find_device(tmp_path) == "plughw:CARD=J410,DEV=0"
    (tmp_path / "card1" / "stream0").unlink()
    with pytest.raises(audio.AudioError):
        audio.find_device(tmp_path)
