import asyncio
import sys
from datetime import datetime, timedelta
from pathlib import Path
from zoneinfo import ZoneInfo

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from assistant.devices import Devices, ToolServer  # noqa: E402
from assistant.reminders import MAX_REMINDERS, Reminders  # noqa: E402
from assistant.shortcuts import cancel_request, reminder_request  # noqa: E402
from assistant.skills import ReminderSkill  # noqa: E402

ZONE = ZoneInfo("Asia/Ho_Chi_Minh")
NOW = datetime(2026, 12, 25, 14, 0, tzinfo=ZONE)  # a Friday


def at(day, hour, minute=0):
    return datetime(2026, 12, day, hour, minute, tzinfo=ZONE)


@pytest.mark.parametrize("text, when, message", [
    ("Nhắc tôi 10 phút nữa tắt bếp", at(25, 14, 10), "Tắt bếp"),
    ("Trung ơi, nhắc anh sau hai mươi lăm phút lấy đồ nha", at(25, 14, 25), "Lấy đồ"),
    ("Một tiếng rưỡi nữa nhắc mình là họp nhóm", at(25, 15, 30), "Họp nhóm"),
    ("Nửa tiếng nữa họp nhóm, nhắc tôi nha", at(25, 14, 30), "Họp nhóm"),
    ("2 tiếng 15 phút nữa nhắc tôi uống thuốc", at(25, 16, 15), "Uống thuốc"),
    ("Hẹn giờ 5 phút", at(25, 14, 5), "Hết giờ: 5 phút"),
    ("Đặt hẹn giờ 90 giây được không?", NOW + timedelta(seconds=90), "Hết giờ: 90 giây"),
    ("Đặt báo thức 7 giờ sáng mai", at(26, 7), "Báo thức"),
    ("Đặt báo thức sáng mai lúc 6 giờ rưỡi", at(26, 6, 30), "Báo thức"),
    ("Báo thức 7:15", at(26, 2 + 5, 15) - timedelta(hours=12), "Báo thức"),  # 19:15 comes first
    ("Đánh thức tôi lúc 8 giờ kém 10 ngày mai", at(26, 7, 50), "Báo thức"),
    ("Nhắc tôi lúc 3 giờ gọi cho thầy", at(25, 15), "Gọi cho thầy"),
    ("Nhắc tôi 8 giờ tối nay nộp bài", at(25, 20), "Nộp bài"),
    ("Nhắc tôi lúc 7 giờ ba gọi điện", at(25, 19), "Ba gọi điện"),
    ("Báo thức 12 giờ đêm", at(26, 0), "Báo thức"),
])
def test_reminder_sentences(text, when, message):
    assert reminder_request(text, NOW) == (when, message, "", None)


@pytest.mark.parametrize("text, when, repeat, action", [
    ("10 phút nữa tắt đèn", at(25, 14, 10), "", {"light": {"on": False}}),
    ("Tắt đèn sau 1 tiếng nữa", at(25, 15), "", {"light": {"on": False}}),
    ("7 giờ tối bật đèn màu vàng", at(25, 19), "", {"light": {"on": True, "color": "vàng"}}),
    ("Mỗi ngày lúc 22 giờ 30 tắt đèn", at(25, 22, 30), "daily", {"light": {"on": False}}),
    ("30 phút nữa tắt nhạc", at(25, 14, 30), "", {"stop_music": True}),
    ("7 giờ sáng mai bật nhạc Sơn Tùng", at(26, 7), "", {"song": "sơn tùng"}),
    ("Báo thức 7 giờ sáng các ngày trong tuần", at(28, 7), "weekdays", None),
])
def test_scheduled_commands(text, when, repeat, action):
    found = reminder_request(text, NOW)
    assert (found[0], found[2], found[3]) == (when, repeat, action)


@pytest.mark.parametrize("text", [
    "", "Tắt đèn", "Bật bài 5 phút", "Đừng nhắc tôi lúc 7 giờ", "Mấy giờ rồi?", "10 phút nữa đi ăn cơm", "Hồi nãy 7 giờ tôi bật đèn",
    "Còn bao nhiêu phút nữa thì hết giờ?", "Nhắc tôi họp nhóm", "Báo thức 27 giờ", "Độ sáng 50%", "Hủy báo thức 7 giờ",
    "Bật bài lúc 0 giờ" + " dài" * 30, "Nhắc tôi 0 phút nữa",
])
def test_not_reminders(text):
    assert reminder_request(text, NOW) is None


def test_cancel_sentences():
    assert cancel_request("Hủy báo thức đi") == "one" and cancel_request("Xóa hết lời nhắc") == "all"
    assert cancel_request("Tắt đèn") is None and cancel_request("Đừng hủy báo thức") is None


def test_kept_on_disk_and_late_ones(tmp_path):
    path = tmp_path / "x" / "reminders.json"
    first = Reminders(ZONE, path)
    first.add(NOW, "họp")
    first.add(NOW, "đèn", action={"light": {"on": True}})
    first.add(NOW, "dậy", repeat="weekdays")
    again = Reminders(ZONE, path)
    assert [r.text for r in again.list()] == ["họp", "đèn", "dậy"]
    assert again.take_due(NOW.timestamp() - 1) == []
    # Half an hour late: still ring, but do not touch the lamp any more.
    assert [r.text for r in again.take_due(NOW.timestamp() + 1800)] == ["họp", "dậy"]
    left = Reminders(ZONE, path).list()
    assert [(r.text, datetime.fromtimestamp(r.at, ZONE)) for r in left] == [("dậy", at(28, 14))]  # Friday -> Monday


def test_damaged_file_is_set_aside(tmp_path):
    path = tmp_path / "reminders.json"
    path.write_text("[{", encoding="utf-8")
    assert Reminders(ZONE, path).list() == [] and path.with_suffix(".bad").exists()


def test_tools(tmp_path):
    store = Reminders(ZONE, tmp_path / "r.json")
    server = ToolServer(Devices(lambda line: None), [ReminderSkill(store)])

    def call(name, **args):
        request = {"id": 1, "method": "tools/call", "params": {"name": name, "arguments": args}}
        return asyncio.run(server.handle(request))["result"]["content"][0]["text"]

    assert call("self.reminder.create", message="họp", in_minutes=5).startswith("Thành công: họp")
    assert call("self.reminder.create", time="07:30", days_ahead=1, do="tắt đèn", repeat="mỗi ngày").startswith("Thành công")
    assert store.list()[1].action == {"light": {"on": False}} and store.list()[1].repeat == "daily"
    for bad in ({}, {"in_minutes": -1}, {"time": "25:00"}, {"time": "abc"}, {"in_minutes": True}, {"in_minutes": 5, "do": "x"}):
        assert call("self.reminder.create", **bad).startswith("THẤT BẠI"), bad
    assert "Số 1: họp" in call("self.reminder.list")
    assert call("self.reminder.cancel", number=9).startswith("THẤT BẠI")
    assert call("self.reminder.cancel", number=1).startswith("Thành công") and len(store.list()) == 1
    assert "1 lời nhắc" in call("self.reminder.cancel", all=True) and store.list() == []
    for _ in range(MAX_REMINDERS):
        store.add(NOW)
    assert call("self.reminder.create", in_minutes=5).startswith("THẤT BẠI")
