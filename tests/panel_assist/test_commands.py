"""The panel understands spoken commands with its own C++ code; the Raspberry Pi with Python. Both must agree.

Run with:  python -m pytest tests/panel_assist   (needs g++ on the PATH or at C:/msys64/ucrt64/bin)
"""
import ast
import os
import random
import shutil
import subprocess
import sys
from datetime import datetime, timedelta
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "pi_assistant"))
from assistant import shortcuts, when  # noqa: E402

GXX = shutil.which("g++") or "C:/msys64/ucrt64/bin/g++.exe"
ASSIST = ROOT / "waveshare_4b" / "main" / "assist"
NOW = datetime(2026, 9, 25, 14, 20, 0)  # a Friday afternoon
EPOCH = datetime(1970, 1, 1)
REPEAT = {"": 0, "daily": 1, "weekdays": 2}
NAMES = "trung, chung, jarvis"


def seconds(at: datetime) -> int:
    return int((at - EPOCH) // timedelta(seconds=1))


def light(c):
    return "-" if c is None else f"{'on' if c['on'] else 'off'}/{c.get('color', '')}/{c.get('brightness', 0)}"


def python_answer(what: str, now: datetime, text: str) -> str:
    if what == "light":
        return light(shortcuts.light_command(text))
    if what == "name":
        return str(int(shortcuts.calls_by_name(text, NAMES)))
    if what == "code":
        return str(int(shortcuts.looks_like_code(text)))
    if what == "fix":
        return shortcuts.fix_names(text)
    if what == "song":
        return shortcuts.song_request(text) or ""
    if what == "queue":
        return shortcuts.queue_request(text) or ""
    if what == "music":
        return str({None: 0, "stop": 1, "next": 2, "resume": 3}[shortcuts.music_command(text)])
    if what == "cancel":
        return str({None: 0, "one": 1, "all": 2}[shortcuts.cancel_request(text)])
    if what == "volume":
        wanted = shortcuts.volume_command(text)
        return "0/0" if wanted is None else f"{1 if wanted[0] == 'volume' else 2}/{wanted[1]}"
    if what == "time":
        w = when.find_time(shortcuts.unicodedata.normalize("NFC", text).casefold(), now)
        return "-" if w is None else (f"{seconds(w.at)}|{w.rest}|{REPEAT[w.repeat]}|{w.length}|{int(w.anchored)}|"
                                      f"{when.say_time(w.at, now)}")
    wanted = shortcuts.reminder_request(text, now)
    if wanted is None:
        return "-"
    at, message, repeat, action = wanted
    action = action or {}
    kind = 1 if "light" in action else 2 if "stop_music" in action else 3 if "song" in action else 0
    return (f"{seconds(at)}|{message}|{REPEAT[repeat]}|{kind}|{light(action['light']) if kind == 1 else ''}|"
            f"{action.get('song', '')}")


FUNCTIONS = ("light", "name", "code", "fix", "song", "queue", "music", "cancel", "volume", "time", "reminder")


@pytest.fixture(scope="session")
def panel(tmp_path_factory):
    if not Path(GXX).exists():
        pytest.skip("g++ not found")
    exe = tmp_path_factory.mktemp("bin") / "commands_cli.exe"
    env = {**os.environ, "PATH": str(Path(GXX).parent) + os.pathsep + os.environ["PATH"]}
    subprocess.run([GXX, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", "-static", f"-I{ASSIST.parent}",
                    str(Path(__file__).with_name("commands_cli.cc")), str(ASSIST / "vi_commands.cc"), str(ASSIST / "vi_regex.cc"),
                    "-o", str(exe)], check=True, env=env)

    def ask(questions):
        text = "".join(f"{what}\t{seconds(now)}\t{said}\n" for what, now, said in questions)
        out = subprocess.run([str(exe)], input=text.encode(), stdout=subprocess.PIPE, check=True, timeout=300).stdout
        return out.decode().replace("\r", "").split("\n")[:-1]

    return ask


def compare(panel, questions):
    answers = panel(questions)
    assert len(answers) == len(questions)
    wrong = [(q[0], str(q[1]), q[2], "Pi: " + p, "panel: " + a)
             for q, a in zip(questions, answers) if a != (p := python_answer(*q))]
    assert not wrong, f"{len(wrong)} of {len(questions)} differ, e.g. " + "\n".join(map(str, wrong[:15]))


def sentences_in_pi_tests():
    """Every text in the Pi's tests, so that a case added there is checked here too."""
    found = set()
    for path in sorted((ROOT / "pi_assistant" / "tests").glob("test_*.py")):
        for node in ast.walk(ast.parse(path.read_text(encoding="utf-8"))):
            if isinstance(node, ast.Constant) and isinstance(node.value, str) and len(node.value) < 300:
                found.update(line for line in node.value.splitlines() if "\t" not in line)
    return sorted(found)


def test_same_answers_as_the_pi_on_its_test_sentences(panel):
    texts = sentences_in_pi_tests()
    assert len(texts) > 300
    compare(panel, [(f, NOW, t) for t in texts for f in FUNCTIONS])


WORDS = """bật mở tắt đèn đèn lab màu đỏ|xanh|xanh lá|xanh dương|trắng ấm|vàng|sáng|độ sáng 30 phần trăm|50%|500%|bật đèn|tắt đèn|bật nhạc|
mở bài|phát bài hát|chơi nhạc|nghe bài|bài|nhạc|của|Sơn Tùng M-TP|Lạc Trôi|hãy trao cho anh|em xi kây|wx r đi|quá đi|MCK|west side squat|trung ơi|Trung à,|chung ơi|jarvis|
Trung Quốc|đi|nha|nhé|với|được không|được không?|trên youtube|youtube|cho anh nghe|không|chưa|đừng|sao|đang|.|...|?|!|,|ờ|ừm|bọt|bọc|
nhắc tôi|nhắc nhở mình là|báo thức|đặt báo thức|hẹn giờ|đếm ngược|gọi tôi dậy|hủy|xóa|hủy báo thức|bỏ hết hẹn giờ|tất cả|họp nhóm|uống thuốc|gọi điện cho ba|
10 phút|10 phút nữa|sau nửa tiếng|trong vòng 2 tiếng rưỡi|một tiếng ba mươi phút nữa|hai mươi lăm phút|5 giây|lúc|vào lúc|7 giờ|7h30|7:15|22:15|19 giờ 30 phút|bảy giờ rưỡi|
tám giờ kém mười lăm|mười hai giờ|3 giờ|0 giờ|24 giờ|25 giờ|12 giờ đêm|sáng|trưa|chiều|tối|đêm|khuya|mai|ngày mốt|hôm nay|tối nay|sáng mai|mỗi ngày|hằng ngày|
mỗi sáng|các ngày trong tuần|ngày thường|bài khác|qua bài|chuyển bài tiếp theo|dừng nhạc|tắt nhạc|phát tiếp|tiếp tục|thêm bài|vào hàng chờ|lát nữa mở bài|xong bài này thì bật nhạc|
mở to lên|nhỏ lại chút|tăng âm lượng|âm lượng 50|loa lên 80%|giảm tiếng xuống tí nữa|cho loa còn 200|{"on": true}|self.lab.control|#FFC000|sao rồi|này|đó|gì|cái quạt|cửa|
máy|lên|luôn|hết|nó|và|rồi|thì|1|2|30|100|ba|năm|hai|mười|phút|giờ|tiếng|rưỡi|kém|nữa|sau|trong""".replace("\n", "").split("|")
MOMENTS = [NOW, NOW.replace(hour=0, minute=0), NOW.replace(hour=23, minute=59, second=59), NOW.replace(hour=6, minute=5),
           NOW.replace(hour=12), datetime(2026, 12, 31, 22, 0), datetime(2028, 2, 28, 21, 45, 3)]


@pytest.mark.parametrize("seed", range(4))
def test_same_answers_on_made_up_sentences(panel, seed):
    rng = random.Random(seed)
    questions = []
    for _ in range(12000):
        text = " ".join(rng.choices(WORDS, k=rng.randint(1, 6)))
        text = text.replace(" .", ".").replace(" ,", ",").replace(" ?", "?")
        text = rng.choice((text, text, text.capitalize(), text.upper()))
        if rng.random() < 0.15:
            text = shortcuts.unicodedata.normalize("NFD", text)
        questions.append((rng.choice(FUNCTIONS + ("reminder", "time", "song")), rng.choice(MOMENTS), text))
    compare(panel, questions)


def test_a_very_long_sentence_does_not_hang(panel):
    panel([(f, NOW, " ".join(WORDS * 3)) for f in FUNCTIONS])
    panel([(f, NOW, "bật bài " * 200 + "10 phút " * 100) for f in FUNCTIONS])
