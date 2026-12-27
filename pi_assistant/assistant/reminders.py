"""Timers, alarms, reminders and delayed commands. Kept on disk, so they survive a restart or a power cut."""
import asyncio
import json
import logging
import os
import time
from dataclasses import asdict, dataclass
from datetime import datetime, timedelta
from pathlib import Path

from .when import say_time

log = logging.getLogger("reminders")

STATE_PATH = Path.home() / ".local" / "state" / "xiaozhi-assistant" / "reminders.json"
MAX_REMINDERS = 50
RING_LATE_S = 3600   # the Pi was off: still worth telling
ACT_LATE_S = 300     # but do not switch the lamp on an hour late
REPEATS = {"": "", "daily": "mỗi ngày", "weekdays": "các ngày trong tuần"}


@dataclass
class Reminder:
    id: int
    at: float              # Unix time
    text: str = ""
    repeat: str = ""       # a key of REPEATS
    action: dict = None    # {"light": changes}, {"song": query} or {"stop_music": true}; None = ring


class Reminders:
    def __init__(self, zone, path: Path = STATE_PATH):
        self.zone, self._path = zone, path
        self._items = self._load()

    def _load(self) -> list:
        try:
            return [Reminder(**item) for item in json.loads(self._path.read_text(encoding="utf-8"))]
        except FileNotFoundError:
            return []
        except (OSError, ValueError, TypeError) as exc:
            log.error("Cannot read %s, starting without reminders: %s", self._path, exc)
            try:
                self._path.replace(self._path.with_suffix(".bad"))
            except OSError:
                pass
            return []

    def _save(self) -> None:
        try:
            self._path.parent.mkdir(parents=True, exist_ok=True)
            draft = self._path.with_suffix(".tmp")
            with draft.open("w", encoding="utf-8") as file:
                json.dump([asdict(r) for r in self._items], file, ensure_ascii=False)
                file.flush()
                os.fsync(file.fileno())
            draft.replace(self._path)
        except OSError as exc:
            log.error("Cannot save reminders, a restart will lose them: %s", exc)

    def now(self) -> datetime:
        return datetime.now(self.zone)

    def add(self, at: datetime, text: str = "", repeat: str = "", action: dict = None):
        """Returns the new Reminder, or None when there are already too many."""
        if len(self._items) >= MAX_REMINDERS:
            return None
        number = next(n for n in range(1, MAX_REMINDERS + 1) if all(r.id != n for r in self._items))
        reminder = Reminder(number, at.timestamp(), text, repeat, action)
        self._items.append(reminder)
        self._save()
        log.info("Added: %s", self.describe(reminder))
        return reminder

    def list(self) -> list:
        return sorted(self._items, key=lambda r: r.at)

    def cancel(self, number: int = None) -> int:
        """Cancels one, or all of them; returns how many."""
        kept = [] if number is None else [r for r in self._items if r.id != number]
        gone = len(self._items) - len(kept)
        self._items = kept
        if gone:
            self._save()
        return gone

    def describe(self, r: Reminder) -> str:
        when = datetime.fromtimestamp(r.at, self.zone)
        repeat = f" {REPEATS[r.repeat]}" if r.repeat else ""
        clock = say_time(when, self.now())
        return f"{r.text or 'Báo thức'}, {clock}{repeat}"

    def take_due(self, now: float) -> list:
        """Those whose moment has come. Repeating ones are moved to their next day."""
        reached = [r for r in self.list() if r.at <= now]
        due = []
        for r in reached:
            if now - r.at <= (ACT_LATE_S if r.action else RING_LATE_S):
                due.append(Reminder(**asdict(r)))
            else:
                log.warning("Missed while the Pi was off: %s", self.describe(r))
            if r.repeat:
                at = datetime.fromtimestamp(r.at, self.zone)
                while at.timestamp() <= now or r.repeat == "weekdays" and at.weekday() > 4:
                    at += timedelta(days=1)
                r.at = at.timestamp()
            else:
                self._items.remove(r)
        if reached:
            self._save()
        return due

    async def run(self, on_due) -> None:
        """Looks at the clock itself, as it jumps when a Pi without a clock battery gets the time from the network."""
        while True:
            try:
                for reminder in self.take_due(time.time()):
                    log.info("Due: %s", reminder)
                    on_due(reminder)
            except Exception:
                log.exception("Reminder failed")  # the next ones must still work
            await asyncio.sleep(0.5)
