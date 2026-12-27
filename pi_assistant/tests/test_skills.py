import asyncio
import json
import sys
from pathlib import Path
from types import SimpleNamespace

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_assistant as base  # noqa: E402
from websockets.asyncio.server import serve  # noqa: E402
from assistant import app as app_module, audio, music, xiaozhi  # noqa: E402
from assistant.config import Config  # noqa: E402
from assistant.devices import Devices, ToolServer  # noqa: E402
from assistant.reminders import Reminder  # noqa: E402
from assistant.shortcuts import light_command, music_command, queue_request, song_request, volume_command  # noqa: E402
from assistant.skills import InfoSkill, MusicSkill, VolumeSkill, describe_pi  # noqa: E402
from assistant.youtube_worker import related  # noqa: E402

MIXER = """Simple mixer control 'Mic',0
  Capabilities: pvolume cvolume pswitch
  Front Left: Playback 9 [90%] [on] Capture 3 [30%]
Simple mixer control 'PCM',0
  Capabilities: pvolume pvolume-joined pswitch
  Mono: Playback 5 [45%] [-18.00dB] [on]
"""


@pytest.mark.parametrize("text, wanted", [
    ("To lên", ("change", 15)), ("Trung ơi, nói to lên chút đi", ("change", 15)), ("Tăng âm lượng", ("change", 15)),
    ("Nhỏ lại", ("change", -15)), ("Vặn nhạc nhỏ xuống đi", ("change", -15)), ("Giảm âm lượng nha", ("change", -15)),
    ("Âm lượng 50%", ("volume", 50)), ("Chỉnh âm lượng còn 30 phần trăm", ("volume", 30)),
    ("Âm lượng 500", None), ("Giảm độ sáng", None), ("Cái nhà này to lên thấy rõ", None), ("Áo nhỏ quá", None), ("", None),
])
def test_volume_commands(text, wanted):
    assert volume_command(text) == wanted
    assert not wanted or light_command(text) is None and song_request(text) is None


@pytest.mark.parametrize("text, wanted", [
    ("Dừng nhạc", "stop"), ("Tắt nhạc đi", "stop"), ("Dừng lại", "stop"), ("Tắt", "stop"), ("Bài khác đi", "next"),
    ("Chuyển bài", "next"), ("Qua bài khác", "next"), ("Mở bài tiếp theo", "next"), ("Next", "next"), ("Phát tiếp đi", "resume"),
    ("Tiếp tục", "resume"), ("Tắt đèn", None), ("Bật bài Lạc Trôi", None), ("Mấy giờ rồi", None), ("", None),
])
def test_music_commands(text, wanted):
    assert music_command(text) == wanted


def test_queue_sentences():
    assert queue_request("Thêm bài Lạc Trôi vào hàng chờ") == "lạc trôi"
    assert queue_request("Lát nữa bật bài Chìm Sâu nha") == "chìm sâu"
    for text in ("Thêm bài nữa", "Thêm bài này đi", "Bật bài Lạc Trôi", "Thêm muối"):
        assert queue_request(text) is None


def test_mixer_prefers_the_speaker():
    assert audio.parse_mixer(MIXER) == ("PCM", 45)
    with pytest.raises(audio.AudioError):
        audio.parse_mixer("Simple mixer control 'Mic',0\n  Capabilities: cvolume\n  Mono: Capture 3 [30%]\n")


def test_volume_goes_through_amixer(monkeypatch):
    device, calls = audio.Audio("plughw:CARD=J410,DEV=0"), []

    async def run(*args, **pipes):
        calls.append(args)

        async def communicate():
            return MIXER.encode(), None
        return SimpleNamespace(communicate=communicate, returncode=0)

    monkeypatch.setattr(audio.asyncio, "create_subprocess_exec", run)
    done = asyncio.run(VolumeSkill(device).local("To lên"))
    assert done.text == "Âm lượng 60 phần trăm"
    assert calls[-1] == ("amixer", "-M", "-c", "J410", "sset", "PCM", "60%")


def test_related_songs_do_not_repeat():
    entries = [{"id": "a", "duration": 200}, None, {"id": "b", "duration": 200}, {"id": "c", "duration": 200}]
    assert related(entries, ["a", "b"])["id"] == "c" and related(entries, ["a", "b", "c"]) is None


def call(skill, name, **args):
    server = ToolServer(Devices(lambda line: None), [skill])
    request = {"id": 1, "method": "tools/call", "params": {"name": name, "arguments": args}}
    return asyncio.run(server.handle(request))["result"]["content"][0]["text"]


def test_information():
    day = {"temperature_2m_max": [33.2, 34], "temperature_2m_min": [24, 25], "precipitation_probability_max": [80, None],
           "weather_code": [95, 1]}
    weather = {"current": {"temperature_2m": 31.4, "relative_humidity_2m": 70, "apparent_temperature": 36, "weather_code": 2},
               "daily": day}
    pages = {"open-meteo": json.dumps(weather).encode(), "rss": "<rss><item><title>Tin A</title></item></rss>".encode(),
             "/api/status": b'{"allowed_now": true, "lockdown": true, "atom_online": false}'}
    asked = []

    def fetch(url):
        asked.append(url)
        return next(body for part, body in pages.items() if part in url)

    skill = InfoSkill(Config(hub_url="http://hub:8080/"), fetch)
    assert "31 độ" in call(skill, "self.info.weather") and "Hôm nay có dông" in call(skill, "self.info.weather")
    assert len(asked) == 1, "cached"
    assert call(skill, "self.info.news") == "1: Tin A."
    assert "khóa khẩn cấp" in call(skill, "self.info.door") and "MẤT KẾT NỐI" in call(skill, "self.info.door")
    assert asked[-1] == "http://hub:8080/api/status"
    for broken in (b"<html>", b"[]", b"{}"):
        assert call(InfoSkill(Config(), lambda url: broken), "self.info.weather").startswith("THẤT BẠI")
    assert "self.info.door" not in [t["name"] for t in InfoSkill(Config()).tools()]


def test_pi_status(tmp_path):
    for name, text in (("sys/class/thermal/thermal_zone0/temp", "52300\n"), ("proc/uptime", "93780.5 1\n"),
                       ("proc/meminfo", "MemTotal: 1000 kB\nMemAvailable: 750 kB\n")):
        (tmp_path / name).parent.mkdir(parents=True, exist_ok=True)
        (tmp_path / name).write_text(text)
    assert "52 độ, bộ nhớ đã dùng 25 phần trăm, đã chạy 1 ngày 2 giờ 3 phút" in describe_pi(tmp_path)


# ---- the whole assistant

def frame(number):
    return number.to_bytes(2, "little") * 1440


def play(script, says=(), length=10_000, silent=False, info=True, **cfg):
    """`says`: what the user says, one per sentence. Songs are numbered frames, so gaps would be seen."""
    asked, says = [], list(says)

    async def stream(query):
        asked.append(query)
        if query == "không có":
            raise music.MusicError("Không tìm thấy bài này trên YouTube")
        yield f"Bài {query}"
        for number in range(1, length):
            yield frame(number)

    async def server(ws):
        async for raw in ws:
            if isinstance(raw, bytes):
                continue
            msg = json.loads(raw)
            if msg["type"] == "hello":
                await ws.send(json.dumps({"type": "hello", "session_id": "s1"}))
            elif msg.get("state") == "stop" and says:
                await ws.send(json.dumps({"type": "stt", "text": says.pop(0)}))

    class Sound(base.FakeAudio):
        level = 50

        async def play(self, pcm):
            self.played.append(pcm)

        async def volume(self):
            return self.level

        async def set_volume(self, percent):
            self.level = percent

    async def body():
        async with serve(server, "127.0.0.1", 0) as s:
            url = f"ws://127.0.0.1:{s.sockets[0].getsockname()[1]}/"

            def check_in(*_):
                if not info:
                    raise OSError("server down")
                return xiaozhi.CheckIn(url)

            display, sound, skills = base.FakeDisplay(), Sound(talking=not silent), []
            tools = ToolServer(Devices(lambda line: None), skills)
            app = app_module.Assistant(Config(auto_listen=False, **cfg), "m", "c", display, sound, check_in, tools, stream)
            skills += [MusicSkill(app.player), VolumeSkill(sound)]
            runner = asyncio.create_task(app.run())
            await base.until(lambda: display.states)
            await asyncio.sleep(0.02)
            try:
                await script(app, display, sound)
            finally:
                runner.cancel()
                await asyncio.gather(runner, return_exceptions=True)
                app._task.cancel()
                await asyncio.gather(app._task, return_exceptions=True)
            assert sound.mic_open == 0 and not app.player.active

    asyncio.run(body())
    return asked


def songs(sound):
    return [int.from_bytes(pcm[:2], "little") for pcm in sound.played if len(pcm) == 2880 and pcm == pcm[:2] * 1440]


@pytest.fixture(autouse=True)
def fast(monkeypatch):
    for name in ("CONFIRM_SHOWN_S", "LOCAL_SHOWN_S", "ERROR_SHOWN_S", "RING_PAUSE_S"):
        monkeypatch.setattr(app_module, name, 0.02)
    monkeypatch.setattr(app_module, "SETTLE_S", 0.01)


def test_music_goes_on_where_it_was_after_a_volume_command():
    async def script(app, display, sound):
        await app.player.request("a")
        app.events.put_nowait("tap")
        await base.until(lambda: sound.level == 65)     # said "to lên" in the conversation
        app._task.cancel()                              # as a tap does
        await base.until(lambda: app._playing and len(songs(sound)) > 5)
        app.events.put_nowait("wake")
        await base.until(lambda: app._talk and app._talk.state == "listening")
        before = songs(sound)
        app._task.cancel()
        await base.until(lambda: len(songs(sound)) > len(before) + 12)
        after = songs(sound)[len(before):]
        assert after == list(range(after[0], after[0] + len(after)))
        assert before[-1] - 10 < after[0] <= before[-1] + 1, "nothing skipped, at most the last 0.6 s repeated"

    assert play(script, ["To lên"]) == ["a"]


def test_next_then_stop_by_voice():
    async def script(app, display, sound):
        await app.player.request("a")
        app._after()
        await base.until(lambda: "Bài a" in display.texts)
        app.events.put_nowait("wake")
        await base.until(lambda: "Bài None" in display.texts)  # a related song
        app.events.put_nowait("wake")
        await base.until(lambda: "Đã dừng nhạc" in display.texts and display.states[-1] == "idle")

    assert play(script, ["Bài khác đi", "Tắt nhạc"]) == ["a", None]


def test_queue_and_related_songs_follow():
    async def script(app, display, sound):
        app.player.queue.extend(["a", "b"])
        app._after()
        await base.until(lambda: display.states[-1] == "idle" and "Bài None" in display.texts)

    assert play(script, length=5, autoplay_songs=2) == ["a", "b", None, None]


def test_missing_song_does_not_stop_the_queue():
    async def script(app, display, sound):
        app.player.queue.extend(["không có", "b"])
        app._after()
        await base.until(lambda: "error" in display.states and "Bài b" in display.texts)

    play(script)


def test_alarm_rings_over_music_and_music_returns():
    async def script(app, display, sound):
        await app.player.request("a")
        app._after()
        await base.until(lambda: app._playing and songs(sound))
        app.on_due(Reminder(1, 0, "Họp nhóm"))
        await base.until(lambda: app._ringing and display.texts[-1] == "Họp nhóm")
        app.events.put_nowait("tap")
        await base.until(lambda: app._playing)
        app.on_due(Reminder(2, 0, "Tắt nhạc", action={"stop_music": True}))
        await base.until(lambda: display.states[-1] == "idle")

    assert play(script) == ["a"]


def test_alarm_waits_for_the_conversation_and_stops_by_itself():
    async def script(app, display, sound):
        app.events.put_nowait("wake")
        await base.until(lambda: app._talk and app._talk.state == "listening")
        app.on_due(Reminder(1, 0, "Một"))
        app.on_due(Reminder(2, 0, "Hai"))
        await asyncio.sleep(0.1)
        assert not app._ringing
        await base.until(lambda: "Hai" in display.texts and display.states[-1] == "idle")
        assert display.texts.index("Một") < display.texts.index("Hai")

    play(script, silent=True, ring_s=0.1, idle_timeout_s=0.4)


def test_alarm_rings_while_the_server_is_down():
    async def script(app, display, sound):
        await base.until(lambda: "error" in display.states)
        app.on_due(Reminder(1, 0, "Dậy đi"))
        await base.until(lambda: app._ringing)
        app.events.put_nowait("wake")  # no conversation possible, but it must be silenced
        await base.until(lambda: not app._ringing)
        assert app._info is None

    play(script, info=False)


def test_scheduled_song_and_failed_scheduled_light():
    async def script(app, display, sound):
        app.on_due(Reminder(1, 0, "x", action={"light": {"on": False}}))  # there is no lamp
        await base.until(lambda: app._ringing and "Không tìm thấy" in display.texts[-1])
        app.events.put_nowait("tap")
        await base.until(lambda: not app._ringing)
        app.on_due(Reminder(2, 0, "y", action={"song": "sáng"}))
        await base.until(lambda: "Bài sáng" in display.texts)
        app.events.put_nowait("tap")
        await base.until(lambda: display.states[-1] == "idle")

    play(script)


def test_stopping_a_process_that_still_has_output():
    """ffmpeg is always ahead of the music. Waiting for it with its sound unread used to hang the assistant for good."""
    async def body():
        proc = await asyncio.create_subprocess_exec(
            sys.executable, "-c", "import sys\nwhile True: sys.stdout.buffer.write(bytes(65536))", stdout=asyncio.subprocess.PIPE)
        await proc.stdout.readexactly(2880)
        await asyncio.sleep(0.3)
        await asyncio.wait_for(audio._stop(proc), 3)

    asyncio.run(body())


def test_noisy_room_is_left_alone_for_a_while(monkeypatch):
    pauses = []

    async def body():
        app = app_module.Assistant(Config(), "m", "c", base.FakeDisplay(), None)
        app._info = xiaozhi.CheckIn("ws://x/")
        app._after = lambda pause=0: pauses.append(pause)

        class Talk:
            song = None

            def __init__(self, *args, **kwargs):
                self.understood_any = len(pauses) == 6

            async def run(self):
                pass

        monkeypatch.setattr(app_module, "Conversation", Talk)
        for _ in range(8):
            await app._converse(heard=(None, []))

    asyncio.run(body())
    assert pauses == [0, 5, 10, 20, 40, 60, 0, 0]
