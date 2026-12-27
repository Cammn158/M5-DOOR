"""Xiaozhi server API: device check-in over HTTP, conversation over WebSocket."""
import json
import urllib.request
from dataclasses import dataclass

from websockets.asyncio.client import connect

from .audio import FRAME_MS, MIC_RATE

APP_NAME = "pi-assistant"
APP_VERSION = "2.0.0"


@dataclass
class CheckIn:
    ws_url: str = ""
    ws_token: str = ""
    code: str = ""  # set while the device still has to be added on the Xiaozhi console


def check_in(ota_url: str, device_id: str, client_id: str) -> CheckIn:
    body = {
        "version": 2,
        "language": "vi-VN",
        "mac_address": device_id,
        "uuid": client_id,
        "chip_model_name": "raspberrypi",
        "application": {"name": APP_NAME, "version": APP_VERSION},
        "board": {"type": APP_NAME, "name": APP_NAME, "mac": device_id},
    }
    request = urllib.request.Request(ota_url, json.dumps(body).encode(), {
        "Content-Type": "application/json",
        "Device-Id": device_id,
        "Client-Id": client_id,
        "Activation-Version": "1",
        "Accept-Language": "vi-VN",
        "User-Agent": f"{APP_NAME}/{APP_VERSION}",
    })
    with urllib.request.urlopen(request, timeout=15) as response:
        return parse_check_in(json.load(response))


def parse_check_in(data: dict) -> CheckIn:
    ws = data.get("websocket") or {}
    activation = data.get("activation") or {}
    result = CheckIn(ws.get("url") or "", ws.get("token") or "", str(activation.get("code") or ""))
    if not result.ws_url and not result.code:
        raise ValueError("the server returned neither a WebSocket address nor an activation code")
    return result


class Link:
    """One WebSocket conversation. Use as an async context manager."""

    def __init__(self, info: CheckIn, device_id: str, client_id: str):
        headers = {"Protocol-Version": "1", "Device-Id": device_id, "Client-Id": client_id}
        if info.ws_token:
            headers["Authorization"] = f"Bearer {info.ws_token}"
        self._connect = connect(info.ws_url, additional_headers=headers, open_timeout=10, close_timeout=2)
        self._session = ""

    async def __aenter__(self):
        self.ws = await self._connect.__aenter__()
        return self

    async def __aexit__(self, *exc):
        await self._connect.__aexit__(*exc)

    async def send_hello(self) -> None:
        await self._send(type="hello", version=1, transport="websocket", features={"mcp": True}, audio_params={
            "format": "opus", "sample_rate": MIC_RATE, "channels": 1, "frame_duration": FRAME_MS})

    def on_hello(self, msg: dict) -> None:
        self._session = msg.get("session_id") or ""

    async def listen(self) -> None:
        # "manual": we say when the sentence is over, the server does not guess.
        await self._send(session_id=self._session, type="listen", state="start", mode="manual")

    async def sentence_done(self) -> None:
        await self._send(session_id=self._session, type="listen", state="stop")

    async def abort(self) -> None:
        await self._send(session_id=self._session, type="abort", reason="wake_word_detected")

    async def reply_tool(self, payload: dict) -> None:
        await self._send(session_id=self._session, type="mcp", payload=payload)

    async def _send(self, **msg) -> None:
        await self.ws.send(json.dumps(msg))
