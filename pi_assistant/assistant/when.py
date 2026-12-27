"""Finds the time in a spoken Vietnamese sentence: "10 phút nữa", "7 giờ rưỡi sáng mai", "mỗi ngày lúc 22:15"."""
import re
from dataclasses import dataclass
from datetime import datetime, timedelta

_UNITS = {"một": 1, "mốt": 1, "hai": 2, "ba": 3, "bốn": 4, "tư": 4, "năm": 5, "lăm": 5, "sáu": 6, "bảy": 7, "bẩy": 7,
          "tám": 8, "chín": 9}
_U = "|".join(_UNITS)
_TENS = rf"(?:(?:{_U}) mươi|mười)(?: (?:{_U})\b)?"
_N = rf"(?:\d{{1,3}}|{_TENS}|(?:{_U})\b)"

_SECONDS = {"tiếng": 3600, "giờ": 3600, "phút": 60, "giây": 1}
_PIECE = re.compile(rf"\b({_N})\s*(tiếng|giờ|phút|giây)\b(\s*rưỡi\b)?")
_DURATION = re.compile(rf"(?P<before>\b(?:trong vòng|trong|sau)\s+)?"
                       rf"(?P<length>{_PIECE.pattern}(?:\s*(?:và\s+)?{_PIECE.pattern})*)"
                       rf"(?P<after>\s*(?:đồng hồ\s*)?\b(?:nữa|sau)\b)?")
_PART = r"sáng|trưa|chiều|tối|đêm|khuya"
_DAY = r"ngày mai|ngày mốt|hôm nay|mai|mốt|nay"
_REPEAT = r"mỗi ngày|h[àằ]ng ngày|ngày nào cũng|các ngày trong tuần|ngày thường"
_CLOCK = re.compile(
    rf"(?:\b(?P<repeat1>{_REPEAT}|mỗi(?= (?:{_PART})\b))\s+)?"
    rf"(?:\b(?P<part1>{_PART})\s+)?(?:\b(?P<day1>{_DAY})\s+)?(?P<at>\b(?:vào lúc|vào|lúc)\s+)?"
    # A spoken minute needs "phút" or a ten: in "7 giờ ba gọi điện" it is somebody's father.
    rf"\b(?P<hour>{_N})\s*(?:giờ|h|:)(?:\s*(?:(?P<half>rưỡi)\b|kém\s+(?P<to>{_N})(?:\s*phút\b)?|"
    rf"(?P<minute>\d{{1,2}}\b|{_TENS}|(?:{_U})(?= phút))(?:\s*phút\b)?))?(?![\w:])"
    rf"(?:\s+(?P<part2>{_PART})\b)?(?:\s+(?P<day2>{_DAY})\b)?(?:\s+(?P<repeat2>{_REPEAT})\b)?")


@dataclass
class When:
    at: datetime
    rest: str        # the sentence without the time
    repeat: str      # "", "daily" or "weekdays"
    length: str      # what was said, for a duration ("5 phút")
    anchored: bool   # clearly a moment in the future, not a number that happens to be in the sentence


def number(text: str) -> int:
    if text.isdigit():
        return int(text)
    words = text.split()
    if words[0] == "mười":
        return 10 + (_UNITS[words[1]] if len(words) > 1 else 0)
    if len(words) > 1:  # "hai mươi", "hai mươi lăm"
        return _UNITS[words[0]] * 10 + (_UNITS[words[2]] if len(words) > 2 else 0)
    return _UNITS[words[0]]


def _without(text: str, found) -> str:
    return " ".join((text[:found.start()] + " " + text[found.end():]).split()).strip(" ,")


def find_time(text: str, now: datetime):
    """`text` is lower case. Returns a When, or None when no usable time is mentioned."""
    text = re.sub(r"\bnửa (tiếng|giờ)\b", "30 phút", text)
    for found in _DURATION.finditer(text):
        marked = bool(found["before"] or found["after"])
        if "giờ" in found["length"] and not marked:
            continue  # "7 giờ 30 phút" is a time of day
        seconds = 0.0
        for count, unit, half in _PIECE.findall(found["length"]):
            seconds += (number(count) + (0.5 if half else 0)) * _SECONDS[unit]
        if not 0 < seconds <= 7 * 86400:
            return None
        return When(now + timedelta(seconds=seconds), _without(text, found), "", found["length"], marked)
    found = _CLOCK.search(text)
    return _clock(text, found, now) if found else None


def _clock(text: str, found, now: datetime):
    hour, minute = number(found["hour"]), 0
    if found["half"]:
        minute = 30
    elif found["minute"]:
        minute = number(found["minute"])
    elif found["to"]:
        hour, minute = hour - 1, 60 - number(found["to"])
    part, day = found["part1"] or found["part2"], found["day1"] or found["day2"] or ""
    if not (0 <= hour <= 24 and 0 <= minute <= 59):
        return None
    if part in ("chiều", "tối") and hour < 12 or part == "trưa" and hour < 5 or part in ("đêm", "khuya") and 7 < hour < 12:
        hour += 12
    elif part in ("tối", "đêm", "khuya") and hour == 12:
        hour = 24
    ahead = 1 if "mai" in day else 2 if "mốt" in day else 0
    midnight = now.replace(hour=0, minute=0, second=0, microsecond=0)
    at = midnight + timedelta(days=ahead, hours=hour, minutes=minute)
    if at <= now and not ahead:
        if not part and hour <= 12 and at + timedelta(hours=12) > now:
            at += timedelta(hours=12)  # "nhắc tôi lúc 3 giờ" said at noon
        elif "nay" in day:
            return None  # already past
        else:
            at += timedelta(days=1)
    said = found["repeat1"] or found["repeat2"]
    repeat = "" if not said else "weekdays" if "tuần" in said or "thường" in said else "daily"
    if repeat == "weekdays":
        while at.weekday() > 4:
            at += timedelta(days=1)
    return When(at, _without(text, found), repeat, "", bool(found["at"] or said or day) or found.start() == 0)


def say_time(at: datetime, now: datetime) -> str:
    """A moment, the way it is said aloud."""
    clock = f"{at.hour} giờ" + (f" {at.minute}" if at.minute else "")
    days = (at.date() - now.date()).days
    return f"{clock} " + ("hôm nay" if days == 0 else "ngày mai" if days == 1 else f"ngày {at.day} tháng {at.month}")
