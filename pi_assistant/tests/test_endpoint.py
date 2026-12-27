import random
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from assistant.endpoint import Ambient, Endpointer  # noqa: E402


def run(levels, **kw):
    """Frame indexes (60 ms each) where speech starts and where the sentence ends."""
    e = Endpointer(kw.get("end_silence_ms", 800), kw.get("max_sentence_s", 12), 60)
    start = None
    for i, value in enumerate(levels):
        done = e.feed(value)
        if e.speaking and start is None:
            start = i
        if done:
            return start, i
    return start, None


def room(n, low=14, high=26):
    return [random.Random(i).randint(low, high) for i in range(n)]


def speech(n, low=60, high=100):
    """Syllables with short dips, like the levels measured on the Jabra."""
    return [random.Random(i).randint(low, high) if i % 5 else 30 for i in range(n)]


def test_sentence_ends_after_the_pause():
    start, end = run(room(20) + speech(25) + room(40))
    assert 20 <= start <= 25
    assert 44 + 12 <= end <= 45 + 15  # 0.8 s after the last word


def test_short_pause_inside_a_sentence_is_kept():
    _, end = run(room(10) + speech(15) + room(9) + speech(15) + room(40))
    assert end > 49


def test_distant_chatter_does_not_keep_the_sentence_open():
    chatter = [random.Random(i).randint(25, 55) for i in range(200)]
    _, end = run(room(10) + speech(25) + chatter)
    assert end is not None and end < 35 + 60


def test_room_noise_and_knocks_do_not_start_a_sentence():
    assert run(room(400)) == (None, None)
    assert run(room(20) + [100, 95] + room(50) + [100] + room(50)) == (None, None)


def test_loud_steady_noise_is_cut_at_the_limit():
    start, end = run([80] * 400)
    assert end - start == 200


def test_quiet_speaker_after_loud_room():
    start, end = run(room(60, 25, 35) + speech(25, 58, 75) + room(40, 25, 35))
    assert start is not None and end is not None


def first_trigger(levels):
    a = Ambient(45, 20)
    return next((i for i, value in enumerate(levels) if a.feed(value)), None)


def test_ambient_ignores_the_room_and_notices_a_voice():
    assert first_trigger(room(600)) is None
    assert first_trigger(room(100) + [100, 95] + room(100)) is None  # a knock
    assert 100 < first_trigger(room(100) + speech(20)) < 112


def test_ambient_learns_the_room_before_it_may_start():
    chatter = [random.Random(i).randint(40, 66) for i in range(600)]
    assert first_trigger(chatter) is None  # people were already talking when the program started


def test_own_command_does_not_make_the_room_seem_loud():
    a = Ambient(45, 20)
    for value in room(900):
        a.feed(value)
    for value in speech(170):  # 10 s of commands during a conversation
        a.learn(value)
    assert a.threshold == 45


def test_ambient_adapts_to_a_busy_room():
    chatter = [random.Random(i).randint(35, 60) for i in range(600)]
    a = Ambient(45, 20)
    for value in chatter:
        a.feed(value)
    assert a.threshold > 65
    assert not any(a.feed(value) for value in chatter)       # the same chatter no longer starts it
    assert any(a.feed(value) for value in speech(20, 80, 100))  # someone close still does
