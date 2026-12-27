import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
sys.path.insert(0, str(Path(__file__).resolve().parent))
from assistant.shortcuts import calls_by_name, light_command, looks_like_code  # noqa: E402


@pytest.mark.parametrize("text, expected", [
    ("Bật đèn", {"on": True}), ("Mở đèn lên đi.", {"on": True}), ("Tắt đèn", {"on": False}),
    ("Trung ơi tắt đèn lab giùm anh", {"on": False}),
    ("Bật đèn màu vàng", {"on": True, "color": "vàng"}), ("đổi qua màu đỏ", {"on": True, "color": "đỏ"}),
    ("Đổi đèn sang xanh lá", {"on": True, "color": "xanh lá"}), ("Chuyển sang màu xanh", {"on": True, "color": "xanh dương"}),
    ("Đổi màu trắng ấm", {"on": True, "color": "trắng ấm"}),
    ("Giảm độ sáng còn 30 phần trăm", {"on": True, "brightness": 30}), ("Độ sáng 50%", {"on": True, "brightness": 50}),
    ("Bật đèn và bật màu đỏ", {"on": True, "color": "đỏ"}), ("Chị bật luôn. Bật đèn coi", {"on": True}),
    ("Ráp lại xong rồi nãy xíu. Bật đèn", {"on": True}),
])
def test_commands(text, expected):
    assert light_command(text) == expected


@pytest.mark.parametrize("text", [
    "", "...", "Đèn đang bật hay tắt?", "Trạng thái hiện tại của đèn", "Đừng tắt đèn", "Sao chưa bật đèn", "Đổi màu",
    "Bật nhạc đi", "Tắt máy đi", "Áo màu đỏ đẹp quá", "Hồi nãy tắt đèn rồi", "Sáng nay 30 người tới", "Độ sáng 500%",
    "Bật rồi tắt đèn", "Cái đèn này là do bạn sinh viên khoá trước làm rồi để lại mở cho lab dùng",
])
def test_everything_else_is_left_to_the_ai(text):
    assert light_command(text) is None


def test_called_by_name():
    names = "trung, chung, jarvis"
    for text in ("Trung ơi", "Hẹ hẹ! Trung ơi", "Trung ơi, kể chuyện đi", "Alo, chung ơi.", "Trung, mấy giờ rồi?", "Jarvis"):
        assert calls_by_name(text, names), text
    for text in ("", "Trung Quốc xa lắm", "Trời giống anh Trung này á", "Chúng ta", "Chung quy là vậy", "Kể chuyện đi"):
        assert not calls_by_name(text, names), text
    assert not calls_by_name("Trung ơi", "")


def test_code_detection_on_answers_from_the_log():
    for code in ('{"device": "đèn lab", "on', "true}", 'self.lab.control_device(device="đèn lab", on=true)', '{"tool_calls',
                 "I need to call `self.lab.list_devices` to get the real-time status", "#FFC000 (vàng cam)"):
        assert looks_like_code(code), code
    for speech in ("Trung bật đèn vàng rồi nha, hẹ hẹ hẹ", "Độ sáng 80%, được chưa?", "Bây giờ là 4:30.", "Ok... xong rồi", "TP.HCM"):
        assert not looks_like_code(speech), speech


@pytest.mark.parametrize("mode", ["ok", "fail"])
def test_light_works_although_the_ai_only_reads_the_command(mode, monkeypatch):
    import test_assistant as base
    import json
    from test_devices import Radio
    from websockets.asyncio.server import serve
    from assistant import app as app_module, opus, xiaozhi
    from assistant.app import Assistant
    from assistant.audio import chime
    from assistant.config import Config
    from assistant.devices import ToolServer
    import asyncio
    monkeypatch.setattr(app_module, "CONFIRM_SHOWN_S", 0)
    radio, seen = Radio(mode), []

    async def server(ws):
        encoder = opus.Encoder(24000)
        async for raw in ws:
            if isinstance(raw, bytes):
                continue
            msg = json.loads(raw)
            seen.append(msg)
            if msg["type"] == "hello":
                await ws.send(json.dumps({"type": "hello", "session_id": "s1"}))
            elif msg.get("state") == "stop":
                for reply in ({"type": "stt", "text": "Bật đèn."}, {"type": "tts", "state": "start"},
                              {"type": "tts", "state": "sentence_start", "text": '{"device": "đèn lab", "on'}):
                    await ws.send(json.dumps(reply))
                for _ in range(5):
                    await ws.send(encoder.encode(base.tone(24000)))

    async def body():
        async with serve(server, "127.0.0.1", 0) as ws_server:
            info = xiaozhi.CheckIn(f"ws://127.0.0.1:{ws_server.sockets[0].getsockname()[1]}/")
            display, sound = base.FakeDisplay(), base.FakeAudio()
            app = Assistant(Config(auto_listen=False), "m", "c", display, sound, lambda *a: info, ToolServer(radio.devices))
            runner = asyncio.create_task(app.run())
            await base.until(lambda: "idle" in display.states)
            await asyncio.sleep(0.02)
            app.events.put_nowait("wake")
            await base.until(lambda: len(sound.played) >= 2)
            await asyncio.sleep(0.1)
            assert set(sound.played) == {len(chime())}, "only chimes may be heard, no code read aloud"
            assert not any("{" in t for t in display.texts)
            assert any(("đang bật" if mode == "ok" else "không phản hồi") in t for t in display.texts)
            runner.cancel()
            app._task.cancel()
            await asyncio.gather(app._task, return_exceptions=True)

    asyncio.run(body())
    assert [m.get("state", m["type"]) for m in seen][:5] == ["hello", "start", "stop", "abort", "start"]
    assert radio.state["on"] is (mode == "ok")
