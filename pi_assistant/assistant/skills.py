"""What the assistant can do besides switching devices. Each skill offers tools to the AI and may also carry out
plain commands by itself, straight from the transcript, which is faster and does not depend on the AI."""
import asyncio
import json
import logging
import shutil
import time
import urllib.request
import xml.etree.ElementTree as ElementTree
from dataclasses import dataclass
from datetime import timedelta
from pathlib import Path

from .audio import AudioError
from .devices import DeviceError
from .shortcuts import cancel_request, fix_names, music_command, queue_request, reminder_request, volume_command

log = logging.getLogger("skills")


@dataclass
class Done:
    """Result of a command carried out on the Pi."""
    text: str          # for the screen
    ok: bool = True
    end: bool = False  # the conversation is over, e.g. to go back to the music


def tool(name: str, description: str, required=(), **properties) -> dict:
    return {"name": name, "description": description,
            "inputSchema": {"type": "object", "properties": properties, **({"required": list(required)} if required else {})}}


class Skill:
    end = False  # set by a tool after which the conversation should end

    def tools(self) -> list:
        return []

    async def call(self, name: str, args: dict):
        """The answer for the AI, or None if this skill does not have that tool. Raises DeviceError."""

    def local(self, text: str):
        """A coroutine returning Done if the sentence is a command this skill understands, else None."""


class ReminderSkill(Skill):
    DO = {"nhắc": None, "bật đèn": {"light": {"on": True}}, "tắt đèn": {"light": {"on": False}},
          "tắt nhạc": {"stop_music": True}}
    REPEAT = {"không": "", "mỗi ngày": "daily", "các ngày trong tuần": "weekdays"}

    def __init__(self, reminders):
        self._reminders = reminders

    def tools(self) -> list:
        return [
            tool("self.reminder.create",
                 "Đặt báo thức, hẹn giờ, lời nhắc, hoặc hẹn giờ bật tắt đèn và tắt nhạc. Dùng in_minutes cho 'bao lâu nữa', "
                 "hoặc time cho một giờ cụ thể.",
                 message={"type": "string", "description": "Nội dung cần nhắc, ví dụ: họp nhóm"},
                 in_minutes={"type": "number", "description": "Số phút tính từ bây giờ"},
                 time={"type": "string", "description": "Giờ trong ngày dạng 24 giờ HH:MM, ví dụ 07:30"},
                 days_ahead={"type": "integer", "minimum": 0, "maximum": 30, "description": "0 = hôm nay, 1 = ngày mai"},
                 repeat={"type": "string", "enum": list(self.REPEAT)},
                 do={"type": "string", "enum": list(self.DO), "description": "Việc cần làm khi tới giờ"}),
            tool("self.reminder.list", "Liệt kê các báo thức, hẹn giờ và lời nhắc đang chờ, kèm số thứ tự."),
            tool("self.reminder.cancel", "Hủy một lời nhắc theo số thứ tự, hoặc hủy tất cả.",
                 number={"type": "integer", "description": "Số thứ tự lấy từ danh sách"},
                 all={"type": "boolean", "description": "true = hủy tất cả"}),
        ]

    async def call(self, name: str, args: dict):
        if name == "self.reminder.create":
            return "Thành công: " + self._add(*self._read(args))
        if name == "self.reminder.list":
            return ". ".join(f"Số {r.id}: {self._reminders.describe(r)}" for r in self._reminders.list()) or "Không có lời nhắc nào."
        if name == "self.reminder.cancel":
            if args.get("all") is True:
                return f"Thành công: đã hủy {self._reminders.cancel()} lời nhắc."
            number = args.get("number")
            if isinstance(number, bool) or not isinstance(number, (int, float)):
                raise DeviceError("Cần số thứ tự của lời nhắc.")
            if not self._reminders.cancel(int(number)):
                raise DeviceError(f"Không có lời nhắc số {int(number)}.")
            return f"Thành công: đã hủy lời nhắc số {int(number)}."

    def _read(self, args: dict) -> tuple:
        now, minutes, clock = self._reminders.now(), args.get("in_minutes"), args.get("time")
        repeat, do = args.get("repeat") or "không", args.get("do") or "nhắc"
        if repeat not in self.REPEAT or do not in self.DO:
            raise DeviceError("Kiểu lặp lại hoặc việc cần làm không hợp lệ.")
        repeat = self.REPEAT[repeat]
        if clock:
            try:
                hour, minute = (int(part) for part in str(clock).split(":")[:2])
                ahead = int(args.get("days_ahead") or 0)
                at = now.replace(hour=hour, minute=minute, second=0, microsecond=0) + timedelta(days=ahead)
            except (ValueError, OverflowError):
                raise DeviceError("Giờ phải có dạng HH:MM.") from None
            if at <= now:
                at += timedelta(days=1)
            while repeat == "weekdays" and at.weekday() > 4:
                at += timedelta(days=1)
        elif isinstance(minutes, (int, float)) and not isinstance(minutes, bool) and 0 < minutes <= 30 * 1440:
            at = now + timedelta(minutes=minutes)
        else:
            raise DeviceError("Cần thời gian: in_minutes hoặc time.")
        message = " ".join(str(args.get("message") or "").split())[:200]
        return at, message or ("" if do == "nhắc" else do.capitalize()), repeat, self.DO[do]

    def _add(self, at, text, repeat, action) -> str:
        reminder = self._reminders.add(at, text, repeat, action)
        if reminder is None:
            raise DeviceError("Đã có quá nhiều lời nhắc, hãy hủy bớt.")
        return self._reminders.describe(reminder)

    def local(self, text: str):
        wanted = reminder_request(text, self._reminders.now())
        if wanted:
            return self._create(wanted)
        cancel = cancel_request(text)
        # With several, "hủy báo thức" does not say which one: the AI can ask.
        if cancel and (cancel == "all" or len(self._reminders.list()) == 1):
            return self._cancel()

    async def _create(self, wanted: tuple) -> Done:
        return Done("Đã hẹn: " + self._add(*wanted))

    async def _cancel(self) -> Done:
        return Done(f"Đã hủy {self._reminders.cancel()} lời nhắc")


class MusicSkill(Skill):
    ACTIONS = {"bài tiếp": "next", "dừng hẳn": "stop", "phát tiếp": "resume"}

    def __init__(self, player):
        self._player = player

    def tools(self) -> list:
        return [
            tool("self.music.control", "Điều khiển nhạc đang phát: chuyển bài tiếp, dừng hẳn, hoặc phát tiếp.", ["action"],
                 action={"type": "string", "enum": list(self.ACTIONS)}),
            tool("self.music.queue_song", "Thêm một bài vào hàng chờ, phát sau bài hiện tại.", ["query"],
                 query={"type": "string", "description": "Tên bài hát và ca sĩ"}),
            tool("self.music.now_playing", "Cho biết bài đang phát và các bài trong hàng chờ."),
        ]

    async def call(self, name: str, args: dict):
        if name == "self.music.control":
            action = self.ACTIONS.get(args.get("action"))
            if action is None:
                raise DeviceError("Cần chọn: " + ", ".join(self.ACTIONS) + ".")
            if not self._player.active:
                raise DeviceError("Hiện không có nhạc nào đang phát.")
            self.end = True
            return "Thành công: " + (await self._control(action)).text
        if name == "self.music.queue_song":
            query = " ".join(str(args.get("query") or "").split())[:200]
            if not query:
                raise DeviceError("Cần tên bài hát hoặc ca sĩ.")
            self.end = not self._player.active  # start it right after the answer
            return "Thành công: " + (await self._queue(fix_names(query))).text
        if name == "self.music.now_playing":
            if not self._player.active:
                return "Hiện không có nhạc nào đang phát."
            waiting = ", ".join(q for q in self._player.queue if q) or "trống"
            return f"Đang phát: {self._player.title or 'đang tìm bài'}. Hàng chờ: {waiting}."

    def local(self, text: str):
        query = queue_request(text)
        if query:
            return self._queue(query)
        action = music_command(text) if self._player.active else None
        return self._control(action) if action else None

    async def _queue(self, query: str) -> Done:
        self._player.queue.append(query)  # with no music on, this starts it
        return Done(f"Đã thêm vào hàng chờ: {query}", end=True)

    async def _control(self, action: str) -> Done:
        if action == "stop":
            await self._player.stop()
            return Done("Đã dừng nhạc", end=True)
        if action == "next":
            await self._player.skip()
            return Done("Chuyển bài tiếp theo", end=True)
        return Done("Phát tiếp", end=True)


class VolumeSkill(Skill):
    def __init__(self, audio):
        self._audio = audio

    def tools(self) -> list:
        return [tool("self.audio.set_volume", "Chỉnh âm lượng loa: volume là mức mới, change là tăng hoặc giảm bao nhiêu.",
                     volume={"type": "integer", "minimum": 0, "maximum": 100, "description": "Mức mới (%)"},
                     change={"type": "integer", "minimum": -100, "maximum": 100, "description": "Ví dụ 15 hoặc -15"})]

    async def call(self, name: str, args: dict):
        if name != "self.audio.set_volume":
            return None
        for key in ("volume", "change"):
            value = args.get(key)
            if isinstance(value, (int, float)) and not isinstance(value, bool):
                return "Thành công: " + (await self._set((key, round(value)))).text
        raise DeviceError("Cần volume hoặc change.")

    def local(self, text: str):
        wanted = volume_command(text)
        return self._set(wanted) if wanted else None

    async def _set(self, wanted: tuple) -> Done:
        kind, value = wanted
        try:
            if kind == "change":
                value += await self._audio.volume()
            value = max(0, min(100, value))
            await self._audio.set_volume(value)
        except (AudioError, OSError) as exc:
            log.warning("Volume: %s", exc)
            raise DeviceError("Loa này không chỉnh được âm lượng.") from None
        return Done(f"Âm lượng {value} phần trăm")


WEATHER_URL = ("https://api.open-meteo.com/v1/forecast?latitude={}&longitude={}"
               "&current=temperature_2m,relative_humidity_2m,apparent_temperature,weather_code"
               "&daily=temperature_2m_max,temperature_2m_min,precipitation_probability_max,weather_code"
               "&timezone=Asia%2FHo_Chi_Minh&forecast_days=2")
_SKY = {0: "trời quang", 1: "ít mây", 2: "mây rải rác", 3: "nhiều mây", 45: "có sương mù", 48: "có sương mù"}


def _sky(code) -> str:
    if code in _SKY:
        return _SKY[code]
    return ("mưa phùn" if 51 <= code <= 57 else "có mưa" if 61 <= code <= 67 else "mưa rào" if 80 <= code <= 82
            else "có dông" if code >= 95 else "thời tiết thất thường")


def describe_weather(data: dict) -> str:
    now, daily = data["current"], data["daily"]
    text = (f"Hiện tại {_sky(now['weather_code'])}, {now['temperature_2m']:.0f} độ, cảm giác như "
            f"{now['apparent_temperature']:.0f} độ, độ ẩm {now['relative_humidity_2m']:.0f} phần trăm.")
    for i, day in enumerate(("Hôm nay", "Ngày mai")):
        text += (f" {day} {_sky(daily['weather_code'][i])}, từ {daily['temperature_2m_min'][i]:.0f} đến "
                 f"{daily['temperature_2m_max'][i]:.0f} độ, khả năng mưa {daily['precipitation_probability_max'][i] or 0:.0f} phần trăm.")
    return text


def describe_news(xml: bytes, count: int = 5) -> str:
    titles = [" ".join((item.findtext("title") or "").split()) for item in ElementTree.fromstring(xml).iter("item")]
    return " ".join(f"{i}: {t}." for i, t in enumerate([t for t in titles if t][:count], 1)) or "Chưa có tin nào."


def describe_door(data: dict) -> str:
    text = "Đang trong giờ mở cửa" if data.get("allowed_now") else "Đang ngoài giờ mở cửa"
    if data.get("lockdown"):
        text += ", cửa đang bị khóa khẩn cấp"
    return text + (", bộ điều khiển cửa đang hoạt động." if data.get("atom_online") else ", bộ điều khiển cửa MẤT KẾT NỐI.")


def describe_pi(root: Path = Path("/")) -> str:
    parts = []
    try:
        parts.append(f"nhiệt độ chip {int((root / 'sys/class/thermal/thermal_zone0/temp').read_text()) / 1000:.0f} độ")
    except (OSError, ValueError):
        pass
    try:
        memory = dict(line.split(":", 1) for line in (root / "proc/meminfo").read_text().splitlines() if ":" in line)
        total, free = (int(memory[key].split()[0]) for key in ("MemTotal", "MemAvailable"))
        parts.append(f"bộ nhớ đã dùng {100 - 100 * free // total} phần trăm")
        minutes = int(float((root / "proc/uptime").read_text().split()[0])) // 60
        parts.append(f"đã chạy {minutes // 1440} ngày {minutes // 60 % 24} giờ {minutes % 60} phút")
    except (OSError, ValueError, KeyError):
        pass
    disk = shutil.disk_usage(root)
    parts.append(f"ổ đĩa đã dùng {100 * disk.used // disk.total} phần trăm")
    return "Raspberry Pi: " + ", ".join(parts) + "."


def _fetch(url: str) -> bytes:
    with urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"}), timeout=8) as response:
        return response.read(2_000_000)


class InfoSkill(Skill):
    CACHE_S = {"weather": 600, "news": 600, "door": 0}

    def __init__(self, cfg, fetch=_fetch):
        self._fetch, self._cache = fetch, {}
        self._sources = {
            "weather": (WEATHER_URL.format(cfg.latitude, cfg.longitude), lambda raw: describe_weather(json.loads(raw))),
            "news": (cfg.news_url, describe_news),
            "door": (cfg.hub_url and cfg.hub_url.rstrip("/") + "/api/status", lambda raw: describe_door(json.loads(raw))),
        }

    def tools(self) -> list:
        return [tool("self.info." + key, text) for key, text in (
            ("weather", "Thời tiết hiện tại, hôm nay và ngày mai tại lab."),
            ("news", "Các tin tức mới nhất trong ngày."),
            ("door", "Tình trạng cửa lab: giờ mở cửa, khóa khẩn cấp, kết nối. Chỉ xem, không mở được cửa."),
        ) if self._sources[key][0]] + [tool("self.info.raspberry_pi", "Nhiệt độ, bộ nhớ, ổ đĩa và thời gian chạy của máy này.")]

    async def call(self, name: str, args: dict):
        key = name.removeprefix("self.info.")
        if name == "self.info.raspberry_pi":
            return describe_pi()
        if key == name or key not in self._sources or not self._sources[key][0]:
            return None
        saved, text = self._cache.get(key, (0, ""))
        if text and time.monotonic() - saved < self.CACHE_S[key]:
            return text
        url, describe = self._sources[key]
        try:
            text = describe(await asyncio.to_thread(self._fetch, url))
        except (OSError, ValueError, KeyError, TypeError, IndexError, ElementTree.ParseError) as exc:
            log.warning("%s: %r", key, exc)
            raise DeviceError("Không lấy được thông tin, có thể do mạng.") from None
        self._cache[key] = time.monotonic(), text
        return text
