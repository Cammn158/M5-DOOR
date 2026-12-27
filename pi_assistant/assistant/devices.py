"""Lab devices reached through the Taiji Pi's ESP-NOW radio, and the tools that expose them to the AI."""
import asyncio
import json
import logging
import random
import re
import time
import unicodedata

log = logging.getLogger("devices")

ONLINE_S = 12.0        # devices announce themselves every 3 s
REPLY_TIMEOUT_S = 2.0  # the Taiji gives up after about 0.5 s and says so

# The AI only ever sees colour names: it tends to read codes such as #FFC000 aloud.
COLORS = {"đỏ": "#FF0000", "cam": "#FF7000", "vàng": "#FFC000", "xanh lá": "#00FF00", "xanh dương": "#0060FF",
          "tím": "#8000FF", "hồng": "#FF4090", "trắng": "#FFFFFF", "trắng ấm": "#FFD080"}


class DeviceError(Exception):
    """Message is shown to the AI, so it is in Vietnamese."""


def _key(name: str) -> str:
    name = unicodedata.normalize("NFD", name.casefold().replace("đ", "d"))
    return re.sub(r"[^a-z0-9]+", " ", "".join(c for c in name if not unicodedata.combining(c))).strip()


def describe(name: str, state: dict) -> str:
    """One plain sentence that sounds right when read aloud."""
    if not state.get("on"):
        return f"{name} đang tắt"
    parts = [f"{name} đang bật"]
    if "brightness" in state:
        parts.append(f"độ sáng {state['brightness']} phần trăm")
    color = next((n for n, code in COLORS.items() if code == state.get("color")), None)
    if color:
        parts.append(f"màu {color}")
    return ", ".join(parts)


class Devices:
    def __init__(self, send_line):
        self._send_line = send_line
        self._devices = {}  # mac -> {"name", "kind", "state", "rssi", "seen"}
        self._waiting = {}  # seq -> Future
        self._seq = random.getrandbits(31)  # random start: a device must not take us for a repeat after a restart

    def on_event(self, name: str, arg: str) -> None:
        try:
            if name == "dev":
                mac, rssi, body = arg.split(" ", 2)
                info = json.loads(body)
                if mac not in self._devices:
                    log.info("New device: %s (%s) %s, %s dBm", info["name"], info["kind"], mac, rssi)
                self._devices[mac] = {"name": info["name"], "kind": info["kind"], "state": info["state"],
                                      "rssi": int(rssi), "seen": time.monotonic()}
            elif name == "ack":
                seq, body = arg.split(" ", 1)
                self._resolve(int(seq), json.loads(body))
            elif name == "fail":
                self._resolve(int(arg), None)
        except (ValueError, KeyError, TypeError) as exc:
            log.warning("Bad '%s' line from the Taiji Pi: %r", name, exc)

    def _resolve(self, seq: int, state) -> None:
        future = self._waiting.get(seq)
        if future and not future.done():
            future.set_result(state)

    def list(self) -> list:
        now = time.monotonic()
        return [{"name": d["name"], "kind": d["kind"], "online": now - d["seen"] < ONLINE_S, "state": d["state"]}
                for d in self._devices.values()]

    def _find(self, name: str) -> str:
        wanted = _key(name)
        exact = [mac for mac, d in self._devices.items() if _key(d["name"]) == wanted]
        matches = exact or [mac for mac, d in self._devices.items()
                            if wanted and (wanted in _key(d["name"]) or _key(d["name"]) in wanted)]
        if len(matches) == 1:
            return matches[0]
        known = ", ".join(d["name"] for d in self._devices.values()) or "chưa có thiết bị nào"
        raise DeviceError(f"{'Có nhiều thiết bị trùng tên' if matches else 'Không tìm thấy thiết bị'} '{name}'. "
                          f"Các thiết bị hiện có: {known}.")

    async def control(self, name: str, changes: dict) -> dict:
        """Send the wanted state; returns the state the device confirmed."""
        mac = self._find(name)
        device = self._devices[mac]
        self._seq = (self._seq + 1) & 0xFFFFFFFF
        seq = self._seq
        future = self._waiting[seq] = asyncio.get_running_loop().create_future()
        try:
            self._send_line(f"@send {mac} {seq} {json.dumps(changes, separators=(',', ':'))}")
            state = await asyncio.wait_for(future, REPLY_TIMEOUT_S)
        except asyncio.TimeoutError:
            state = None
        finally:
            del self._waiting[seq]
        if state is None:
            raise DeviceError(f"'{device['name']}' không phản hồi, lệnh CHƯA được xác nhận.")
        device["state"], device["seen"] = state, time.monotonic()
        return state


class ToolServer:
    """The device side of Xiaozhi's MCP: answers JSON-RPC requests sent by the server."""

    def __init__(self, devices: Devices, skills=()):
        self._devices, self._skills = devices, skills
        self.song = None  # set when the AI asks for music; the conversation plays it after the answer

    def reset(self) -> None:
        """A new conversation starts."""
        self.song = None
        for skill in self._skills:
            skill.end = False

    @property
    def end(self) -> bool:
        """A tool was used after which the conversation should end."""
        return any(skill.end for skill in self._skills)

    def local(self, text: str):
        """A coroutine that carries out a sentence understood on the Pi: (done, sentence, end). None = ask the AI."""
        for skill in self._skills:
            work = skill.local(text)
            if work:
                return self._local(work)
        return None

    async def _local(self, work) -> tuple:
        try:
            result = await work
            log.info("Understood on the Pi: %s", result.text)
            return result.ok, result.text, result.end
        except DeviceError as exc:
            log.warning("Command failed: %s", exc)
            return False, str(exc), False

    def _tools(self) -> list:
        names = ", ".join(d["name"] for d in self._devices.list()) or "chưa có"
        return [{
            "name": "self.lab.list_devices",
            "description": "Liệt kê thiết bị trong lab (đèn, quạt, ổ cắm), trạng thái bật/tắt và còn kết nối hay không.",
            "inputSchema": {"type": "object", "properties": {}},
        }, {
            "name": "self.lab.control_device",
            "description": "Điều khiển một thiết bị trong lab: bật, tắt, chỉnh độ sáng, đổi màu đèn. Luôn gọi công cụ "
                           "này khi người dùng ra lệnh, và chỉ nói đã làm xong khi kết quả trả về là thành công. "
                           f"Thiết bị hiện có: {names}.",
            "inputSchema": {"type": "object", "required": ["device"], "properties": {
                "device": {"type": "string", "description": "Tên thiết bị, ví dụ: đèn lab"},
                "on": {"type": "boolean", "description": "true = bật, false = tắt"},
                "brightness": {"type": "integer", "minimum": 1, "maximum": 100, "description": "Độ sáng (%)"},
                "color": {"type": "string", "enum": list(COLORS), "description": "Tên màu đèn"},
            }},
        }, {
            "name": "self.music.play_youtube",
            "description": "Tìm và phát nhạc từ YouTube trên loa. Luôn dùng công cụ này khi người dùng muốn nghe nhạc "
                           "hoặc nêu tên bài hát, ca sĩ. Sau khi gọi chỉ nói một câu thật ngắn.",
            "inputSchema": {"type": "object", "required": ["query"], "properties": {
                "query": {"type": "string", "description": "Tên bài hát và ca sĩ, ví dụ: Lạc Trôi Sơn Tùng"},
            }},
        }, *(tool for skill in self._skills for tool in skill.tools())]

    async def handle(self, request: dict):
        """Returns the JSON-RPC response, or None for notifications."""
        if "id" not in request:
            return None
        method, params = request.get("method"), request.get("params") or {}
        response = {"jsonrpc": "2.0", "id": request["id"]}
        if method == "initialize":
            response["result"] = {"protocolVersion": "2024-11-05", "capabilities": {"tools": {}},
                                  "serverInfo": {"name": "pi-assistant", "version": "2.0.0"}}
        elif method == "tools/list":
            response["result"] = {"tools": self._tools()}
        elif method == "tools/call":
            text = await self._call(params.get("name"), params.get("arguments") or {})
            # Failures go back as text too: the AI then explains them instead of a generic error.
            response["result"] = {"content": [{"type": "text", "text": text}], "isError": False}
        else:
            response["error"] = {"code": -32601, "message": f"Unknown method {method}"}
        return response

    async def light(self, changes: dict) -> tuple:
        """Carry out a light command understood on the Pi: (done, sentence for the screen)."""
        try:
            state = await self._devices.control("đèn", check_changes(changes))
            log.info("đèn <- %s: ok (understood on the Pi)", changes)
            return True, describe("Đèn", state)
        except DeviceError as exc:
            log.warning("Light command failed: %s", exc)
            return False, str(exc)

    async def _call(self, name: str, args: dict) -> str:
        try:
            if name == "self.lab.list_devices":
                return ". ".join(describe(d["name"], d["state"]) if d["online"] else f"{d['name']} đang mất kết nối"
                                 for d in self._devices.list()) or "Chưa có thiết bị nào."
            if name == "self.lab.control_device":
                device, changes = str(args.get("device") or ""), check_changes(args)
                state = await self._devices.control(device, changes)
                log.info("%s <- %s: ok", device, changes)
                return f"Thành công: {describe(device, state)}."
            if name == "self.music.play_youtube":
                from .shortcuts import fix_names  # shortcuts needs the colours defined here
                query = str(args.get("query") or "").strip()
                if not query:
                    raise DeviceError("Cần tên bài hát hoặc ca sĩ.")
                self.song = fix_names(query[:200])
                return f"Thành công: sẽ phát {self.song} ngay sau câu trả lời này."
            for skill in self._skills:
                text = await skill.call(name, args)
                if text is not None:
                    return text
            raise DeviceError(f"Không có công cụ {name}.")
        except DeviceError as exc:
            log.warning("Tool %s failed: %s", name, exc)
            return f"THẤT BẠI: {exc}"


def check_changes(args: dict) -> dict:
    """Validate what the AI asked for."""
    changes = {}
    on, brightness, color = args.get("on"), args.get("brightness"), args.get("color")
    if on is not None:
        if not isinstance(on, bool):
            raise DeviceError("'on' phải là true hoặc false.")
        changes["on"] = on
    if brightness not in (None, ""):
        if isinstance(brightness, bool) or not isinstance(brightness, (int, float)) or not 1 <= brightness <= 100:
            raise DeviceError("Độ sáng phải từ 1 đến 100.")
        changes["brightness"] = round(brightness)
    if color not in (None, ""):
        wanted = _key(str(color)).removeprefix("mau ")
        code = next((c for n, c in COLORS.items() if _key(n) == wanted), None)
        if code is None:
            raise DeviceError(f"Không có màu '{color}'. Các màu có sẵn: {', '.join(COLORS)}.")
        changes["color"] = code
    if not changes:
        raise DeviceError("Chưa có thay đổi nào: cần on, brightness hoặc color.")
    if "on" not in changes:
        changes["on"] = True  # changing the colour or brightness of a lamp means it should be lit
    return changes
