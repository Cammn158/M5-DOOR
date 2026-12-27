import asyncio
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_assistant as base  # noqa: E402
from assistant import music, xiaozhi  # noqa: E402
from assistant import app as app_module  # noqa: E402
from assistant.config import Config  # noqa: E402
from assistant.devices import Devices, ToolServer  # noqa: E402
from assistant.youtube_worker import choose  # noqa: E402
from assistant.shortcuts import ANY_MUSIC, light_command, song_request  # noqa: E402


@pytest.mark.parametrize("text, query", [
    ("Khổ quá. Bật bài âm thầm bên em", "âm thầm bên em"), ("Bật âm thầm bên em đi", "âm thầm bên em"),
    ("Trung ơi, mở bài Lạc Trôi của Sơn Tùng đi.", "lạc trôi của sơn tùng"), ("Bật nhạc đi", ANY_MUSIC), ("Bật lạc trôi", "lạc trôi"),
    ("Trung ơi, bật ờ bật bài của quá đi", "WXRDIE"), ("Bật bài, bật bài của Wes đi, WX", "WXRDIE"),
    ("Bật nhạc WXRDIE đi", "WXRDIE"), ("Mở nhạc của Word Đi", "WXRDIE"), ("Bật bài Laviai của wxrdie", "laviai của WXRDIE"),
    ("Bọt ờ bọt ờ lạc trôi", "lạc trôi"), ("Trung ơi, bọt ờ bọt hãy trao cho anh", "hãy trao cho anh"),
    ("Bọc hãy treo cho anh. Bọc hãy treo cho anh đi", "hãy treo cho anh"), ("Ờ, bật bài lạc trôi", "lạc trôi"),
    ("Bật bài Hãy trao cho anh", "hãy trao cho anh"), ("Mở nhạc cho anh đi", ANY_MUSIC),
    ("Bật MCK", "MCK"), ("Trung ơi, mở WXRDIE đi", "WXRDIE"), ("Bật nhạc của em xi kây", "MCK"), ("Bật nhạc M C K", "MCK"),
    ("Bật bài Chìm Sâu của MCK", "chìm sâu của MCK"), ("Bật bài em của ngày hôm qua", "em của ngày hôm qua"),
    ("Mở bài Yêu em quá đi", "yêu em quá"), ("Bật bài mới nhất của Sơn Tùng", "mới nhất của sơn tùng"),
    ("Bật bài, bật bài hát trên YouTube, nơi anh tới là đảo xa", "nơi anh tới là đảo xa"),
    ("Ờ tôi muốn nghe nhạc ờ nhạc rap", "nhạc rap"), ("Bậc bài West Side Swap", "Westside Squad"),
    ("Website. Bài website, website squat hả? Bật bài website squat", "Westside Squad"),
    ("Bọt nhạc Giáng sinh", "giáng sinh"), ("Bật bài lâu đài tình ái", "lâu đài tình ái"),
    ("Bật nhạc Sơn Tùng MTP. Bài Lạc Trôi", "sơn tùng mtp bài lạc trôi"),
    ("Cho tôi nghe bài Chúng ta không thuộc về nhau", "chúng ta không thuộc về nhau"),
    ("Mở bài Nơi này có anh trên YouTube được không?", "nơi này có anh"),
])
def test_song_requests(text, query):
    assert song_request(text) == query
    assert light_command(text) is None


@pytest.mark.parametrize("text", [
    "", "Bật đèn", "Bật đèn màu đỏ đi", "Đừng bật nhạc", "Tắt nhạc đi", "Mở cái file đó ra", "Mở cửa sổ ra đi", "Em yêu",
    "Có nghe bài này chưa?", "Mở bài tập ra làm", "Bật lên coi", "Em si ca hát hay", "Bật luôn đi", "Mở nó đi", "Bọc cái này lại đi", "Bọn em đi ăn cơm", "Sạc của em là sạc điện thoại bình thường thôi", "Bật quạt số ba đi",
])
def test_not_song_requests(text):
    assert song_request(text) is None


def test_choose_prefers_a_song_over_mixes_and_live_streams():
    live, channel = {"id": "a", "duration": 200, "live_status": "is_live"}, {"id": "x", "duration": None}
    mix, short, song = {"id": "b", "duration": 5400.0}, {"id": "s", "duration": 20}, {"id": "c", "duration": 290.0}
    assert choose([live, channel, mix, short, song]) is song
    assert choose([live, channel, mix]) is mix
    assert choose([live, channel]) is None


def run(monkeypatch, script, transcript, failing=False):
    asked = []

    async def stream(query):
        asked.append(query)
        if failing:
            raise music.MusicError("Không tìm thấy bài này trên YouTube")
        yield "Tên bài"
        while True:
            yield base.tone(24000)

    monkeypatch.setattr(app_module, "ERROR_SHOWN_S", 0.05)

    async def server(ws):
        import json
        async for raw in ws:
            if isinstance(raw, bytes):
                continue
            msg = json.loads(raw)
            if msg["type"] == "hello":
                await ws.send(json.dumps({"type": "hello", "session_id": "s1"}))
            elif msg.get("state") == "stop":
                await transcript(ws, json)

    async def body():
        from websockets.asyncio.server import serve
        async with serve(server, "127.0.0.1", 0) as s:
            info = xiaozhi.CheckIn(f"ws://127.0.0.1:{s.sockets[0].getsockname()[1]}/")
            display, sound = base.FakeDisplay(), base.FakeAudio()
            app = app_module.Assistant(Config(auto_listen=False), "m", "c", display, sound, lambda *a: info,
                                       ToolServer(Devices(lambda line: None)), stream)
            runner = asyncio.create_task(app.run())
            await base.until(lambda: "idle" in display.states)
            await asyncio.sleep(0.02)
            app.events.put_nowait("wake")
            await script(app, display, sound)
            runner.cancel()
            app._task.cancel()
            await asyncio.gather(app._task, runner, return_exceptions=True)

    asyncio.run(body())
    return asked


async def spoken(ws, json):
    await ws.send(json.dumps({"type": "stt", "text": "Bật bài Lạc Trôi"}))


@pytest.mark.parametrize("event", ["tap", "wake"])
def test_song_plays_until_stopped(monkeypatch, event):
    async def script(app, display, sound):
        await base.until(lambda: "Tên bài" in display.texts)
        assert app._playing and sound.mic_open == 0
        heard = len(display.states)
        app.events.put_nowait(event)
        await base.until(lambda: not app._playing)
        await base.until(lambda: display.states[-1] == "idle" if event == "tap" else "listening" in display.states[heard:])
        assert sound.flushes

    assert run(monkeypatch, script, spoken)[0] == "lạc trôi"


def test_song_not_found_is_shown(monkeypatch):
    async def script(app, display, sound):
        await base.until(lambda: "error" in display.states and display.states[-1] == "idle")
        assert any("Không tìm thấy" in t for t in display.texts)

    run(monkeypatch, script, spoken, failing=True)


def test_ai_can_ask_for_a_song(monkeypatch):
    async def by_tool(ws, json):
        call = {"jsonrpc": "2.0", "id": 1, "method": "tools/call",
                "params": {"name": "self.music.play_youtube", "arguments": {"query": "Lạc Trôi"}}}
        await ws.send(json.dumps({"type": "stt", "text": "Tôi buồn quá"}))
        await ws.send(json.dumps({"type": "mcp", "payload": call}))
        await asyncio.sleep(0.05)
        for state in ("start", "stop"):
            await ws.send(json.dumps({"type": "tts", "state": state}))

    async def script(app, display, sound):
        await base.until(lambda: app._playing and "Tên bài" in display.texts)

    assert run(monkeypatch, script, by_tool) == ["Lạc Trôi"]
