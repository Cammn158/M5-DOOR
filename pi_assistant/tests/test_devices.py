import asyncio
import json
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
sys.path.insert(0, str(Path(__file__).resolve().parent))
from assistant import devices as mod  # noqa: E402
from assistant.devices import DeviceError, Devices, ToolServer, check_changes  # noqa: E402

MAC = "ec:64:c9:9f:16:10"


class Radio:
    """Plays the Taiji Pi and one lamp."""

    def __init__(self, mode="ok"):
        self.mode, self.sent = mode, []
        self.state = {"on": False, "brightness": 80, "color": "#FFD080"}
        self.devices = Devices(self.send)
        self.hello()

    def hello(self, mac=MAC, name="đèn lab"):
        self.devices.on_event("dev", f"{mac} -40 " + json.dumps({"name": name, "kind": "light", "state": self.state}))

    def send(self, line):
        self.sent.append(line)
        _, mac, seq, body = line.split(" ", 3)
        if self.mode == "ok":
            self.state = {**self.state, **json.loads(body)}
            self.devices.on_event("ack", f"{seq} {json.dumps(self.state)}")
        elif self.mode == "fail":
            self.devices.on_event("fail", seq)


def call(radio, name, **args):
    request = {"jsonrpc": "2.0", "id": 7, "method": "tools/call", "params": {"name": name, "arguments": args}}
    response = asyncio.run(ToolServer(radio.devices).handle(request))
    assert response["id"] == 7
    return response["result"]["content"][0]["text"]


@pytest.mark.parametrize("spoken", ["đèn lab", "Đèn Lab", "den lab", "đèn", "cái đèn lab"])
def test_lamp_is_found_by_any_reasonable_name(spoken):
    radio = Radio()
    text = call(radio, "self.lab.control_device", device=spoken, on=True, color="Màu vàng")
    assert text == f"Thành công: {spoken} đang bật, độ sáng 80 phần trăm, màu vàng."
    assert json.loads(radio.sent[0].split(" ", 3)[3]) == {"on": True, "color": "#FFC000"}
    assert radio.devices.list()[0]["state"]["on"] is True


@pytest.mark.parametrize("mode", ["fail", "lost"])
def test_unconfirmed_command_is_never_reported_as_done(mode, monkeypatch):
    monkeypatch.setattr(mod, "REPLY_TIMEOUT_S", 0.05)
    radio = Radio(mode)
    assert call(radio, "self.lab.control_device", device="đèn lab", on=True).startswith("THẤT BẠI")
    assert radio.devices.list()[0]["state"]["on"] is False
    assert radio.devices._waiting == {}


def test_unknown_and_ambiguous_names():
    radio = Radio()
    assert "Không tìm thấy" in call(radio, "self.lab.control_device", device="quạt", on=True)
    assert "Không tìm thấy" in call(radio, "self.lab.control_device", device="", on=True)
    radio.hello("aa:aa:aa:aa:aa:aa", "đèn bàn")
    assert "nhiều" in call(radio, "self.lab.control_device", device="đèn", on=True)
    assert radio.sent == []


def test_validation():
    assert check_changes({"brightness": 30}) == {"brightness": 30, "on": True}
    assert check_changes({"on": False, "color": ""}) == {"on": False}
    for bad in ({}, {"on": "yes"}, {"brightness": 0}, {"brightness": 101}, {"brightness": True}, {"color": "#FFC000"}, {"color": "nâu"}):
        with pytest.raises(DeviceError):
            check_changes(bad)


def test_nothing_the_ai_receives_looks_like_code():
    radio = Radio()
    texts = [call(radio, "self.lab.list_devices"), call(radio, "self.lab.control_device", device="đèn lab", color="tím"),
             call(radio, "self.lab.list_devices"), call(radio, "self.lab.control_device", device="đèn lab", color="nâu")]
    assert texts[0] == "đèn lab đang tắt"
    assert texts[2] == "đèn lab đang bật, độ sáng 80 phần trăm, màu tím"
    assert not any(c in text for text in texts for c in '#{}"_')


def test_garbage_lines_are_ignored_and_offline_is_reported(monkeypatch):
    radio = Radio()
    for name, arg in (("dev", "x"), ("dev", f"{MAC} -1 {{bad"), ("ack", "zz {}"), ("ack", "99 {}"), ("fail", "")):
        radio.devices.on_event(name, arg)
    assert radio.devices.list()[0]["online"] is True
    monkeypatch.setattr(mod, "ONLINE_S", -1)
    assert radio.devices.list()[0]["online"] is False


def test_protocol_handshake():
    server = ToolServer(Radio().devices)

    async def body():
        init = await server.handle({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
        assert init["result"]["protocolVersion"] == "2024-11-05"
        assert await server.handle({"jsonrpc": "2.0", "method": "notifications/initialized"}) is None
        tools = (await server.handle({"jsonrpc": "2.0", "id": 2, "method": "tools/list", "params": {"cursor": ""}}))["result"]["tools"]
        assert [t["name"] for t in tools] == ["self.lab.list_devices", "self.lab.control_device",
                                                    "self.music.play_youtube"]
        assert "đèn lab" in tools[1]["description"]
        assert "error" in await server.handle({"jsonrpc": "2.0", "id": 3, "method": "nope"})

    asyncio.run(body())


def test_tool_call_during_a_conversation():
    from test_assistant import FakeAudio, FakeDisplay, until
    from websockets.asyncio.server import serve
    from assistant import xiaozhi
    from assistant.app import Assistant
    from assistant.config import Config
    radio, seen = Radio(), []

    async def server(ws):
        async for raw in ws:
            if isinstance(raw, bytes):
                continue
            msg = json.loads(raw)
            seen.append(msg)
            if msg["type"] == "hello":
                await ws.send(json.dumps({"type": "hello", "session_id": "s1"}))
                await ws.send(json.dumps({"type": "mcp", "payload": {
                    "jsonrpc": "2.0", "id": 5, "method": "tools/call",
                    "params": {"name": "self.lab.control_device", "arguments": {"device": "đèn lab", "on": True}}}}))

    async def body():
        async with serve(server, "127.0.0.1", 0) as ws_server:
            info = xiaozhi.CheckIn(f"ws://127.0.0.1:{ws_server.sockets[0].getsockname()[1]}/")
            display = FakeDisplay()
            app = Assistant(Config(auto_listen=False), "m", "c", display, FakeAudio(), lambda *a: info, ToolServer(radio.devices))
            runner = asyncio.create_task(app.run())
            await until(lambda: "idle" in display.states)
            await asyncio.sleep(0.02)
            app.events.put_nowait("wake")
            await until(lambda: any(m["type"] == "mcp" for m in seen))
            runner.cancel()
            app._task.cancel()
            await asyncio.gather(app._task, return_exceptions=True)

    asyncio.run(body())
    reply = next(m for m in seen if m["type"] == "mcp")
    assert seen[0]["features"] == {"mcp": True}
    assert reply["session_id"] == "s1" and reply["payload"]["id"] == 5
    assert "Thành công" in reply["payload"]["result"]["content"][0]["text"]
    assert radio.state["on"] is True
