"""Light commands the Pi understands by itself, and detection of AI answers that are code.

The language model on the server sometimes reads a tool call aloud instead of making it. Plain light
commands are therefore carried out here, straight from the transcript; everything else is left to the AI.
"""
import re
import unicodedata

from .devices import COLORS
from .when import find_time

_ON = re.compile(r"\b(bật|mở)\b")
_OFF = re.compile(r"\btắt\b")
_CHANGE = re.compile(r"\b(bật|mở|đổi|chuyển|chỉnh|đặt|cho|để|sang|qua|thành)\b")
_COLOR = re.compile(r"\b(" + "|".join(sorted(COLORS, key=len, reverse=True)) + r"|xanh)\b")
_PERCENT = re.compile(r"\b(\d{1,3})\s*(?:%|phần trăm)|\bsáng\D{0,12}\b(\d{1,3})\b")
# Questions, negations and talk about the lamp are not commands.
_NOT_A_COMMAND = re.compile(r"\b(không|chưa|đừng|sao|đang|hả|nãy|hồi|khi|nếu|lúc)\b|\?")
_MAX_WORDS = 12

_CODE = re.compile(r"[{}\[\]<>=`]|\w_\w|\w\.\w+[._(]|\"\w+\"\s*:|#[0-9A-Fa-f]{6}\b")


def light_command(text: str):
    """The changes a sentence asks for, or None when it is not a plain light command."""
    text = unicodedata.normalize("NFC", text).casefold()
    # Other people's words may come first; the command is what was said last.
    text = [part for part in re.split(r"[.!…]+\s*", text) if part.strip()][-1:]
    if not text or _NOT_A_COMMAND.search(text[0]) or len(text[0].split()) > _MAX_WORDS:
        return None
    text = text[0]
    lamp = re.search(r"\bđèn\b", text)
    on, off = _ON.search(text), _OFF.search(text)
    if off:
        return {"on": False} if lamp and not on else None
    changes = {}
    color, percent = _COLOR.search(text), _PERCENT.search(text)
    if color and _CHANGE.search(text) and (lamp or "màu" in text):
        changes["color"] = "xanh dương" if color[1] == "xanh" else color[1]
    if percent and (lamp or "độ sáng" in text or percent[1] and "sáng" in text):
        value = int(percent[1] or percent[2])
        if 1 <= value <= 100:
            changes["brightness"] = value
    if changes or (on and lamp):
        changes["on"] = True
    return changes or None


def calls_by_name(text: str, names: str) -> bool:
    """"Trung ơi, ..." but not "Trung Quốc" or "giống anh Trung"."""
    text = unicodedata.normalize("NFC", text).casefold()
    any_name = "|".join(re.escape(name.strip()) for name in names.casefold().split(",") if name.strip())
    return bool(any_name and re.search(rf"\b(?:{any_name})(?: (?:ơi|à|ới)\b|$|[.!?]*$)|(?:^|[.!?,] *)(?:{any_name}),", text))


def looks_like_code(text: str) -> bool:
    return bool(_CODE.search(text))


ANY_MUSIC = "nhạc trẻ Việt Nam hay nhất"
_SONG = re.compile(r"\b(bật|mở|phát|chơi|nghe)\b(?P<between>.{0,25}?)\b(?:bài hát|bài nhạc|bản nhạc|ca khúc|bài|nhạc)\b(?P<title>.*)")
_BARE_SONG = re.compile(r"(?:trung (?:ơi|à)[ ,]*)?(?:bật|mở|phát)\s+(?P<title>\S+(?: \S+){1,8})")
_NOT_A_SONG = re.compile(r"\b(đèn|quạt|màu|máy|ổ cắm|cửa|tivi|điều hòa|điều hoà|sáng|cái|con|file|web|app|màn hình|wifi|"
                         r"lên|luôn|nó|hết|rồi|loa|điện|tiếng|ra|này|đó|kia|thử|giùm|không|chưa|sao|hả|gì|nào)\b")
_REFUSED = re.compile(r"\b(không|chưa|đừng|sao|đang|nãy|hồi|khi|nếu|lúc|tắt|dừng)\b")
_NO_TITLE = re.compile(r"(này|đó|kia|gì|nào|tập|học|báo|viết|làm|toán)\b")
_POLITE_END = re.compile(r"(?:[\s,]+(?:được không|đi|nha|nhé|nào|với|coi|giùm|dùm|trung|trung ơi|"
                         r"(?:trên|từ|ở) youtube|youtube))+$")


# Names the server's speech recognition gets wrong: what it writes -> what to look for.
_NAMES = [
    (re.compile(r"\b(?:wx\w*(?: ?(?:r ?d|đi|die|ride)\b)?|w x(?: r d(?: i e)?)?|(?:wes|west|word|quơ|quở|guơ|goa|goát|quớt|uớt|wơ|"
                r"quer|were) ?(?:đi|di|die|đì|đy)|wordy|wordie|weirdie|birdie)\b"), "WXRDIE"),
    # Ordinary words, so only as the artist: "bài của quá đi", "nhạc quá đi"
    (re.compile(r"(?:^|(?<=\bcủa )|(?<=\bnhạc ))quá đi\b"), "WXRDIE"),
    (re.compile(r"\b(?:em|m)[ .-]*(?:xi|xy|si|sy|ci|xê|sê|c)[ .-]*(?:kây|cây|kê|kay|key|cay|ca|k)\b"), "MCK"),
    (re.compile(r"\b(?:website|west ?side) (?:squat|squad|squát|quát|swap)\b"), "Westside Squad"),
]
_ARTISTS = {"WXRDIE", "MCK"}
_HESITATION = re.compile(r"(?<=\s)(?:ờ|ừm|ờm)[ ,]+")  # not at the start, where it may be a misheard "bật"
_WHERE = re.compile(r"^(?:(?:trên|từ|ở) )?youtube[ ,]+")


def fix_names(text: str) -> str:
    text = unicodedata.normalize("NFC", text)
    for wrong, name in _NAMES:
        text = re.sub(wrong.pattern, name, text, flags=re.I)
        text = re.sub(rf"\b{name}(?:[\s,.]+{name}\b)+", name, text)
    return text


# "Bật ờ bật ..." is often written as "Bọt ờ bọt ..." or "Bọc ..."
_MISHEARD_ON = re.compile(r"^((?:trung (?:ơi|à)[ ,]*)?)(?:ờ[ ,]*)?(?:(?:bật|bọt|bọc|bậc)[ ,]+(?:ờ[ ,]+)?)+(?=\S)")


def song_request(text: str):
    """What to look for on YouTube, or None when no music is asked for."""
    text = _HESITATION.sub("", unicodedata.normalize("NFC", text).casefold())
    parts = [p.strip(" ,;:\"") for p in re.split(r"([.!?…]+(?:\s+|$))", text)]
    sentences = [(p, "?" in end) for p, end in zip(parts[::2], parts[1::2] + [""]) if p]
    for i in range(len(sentences) - 1, -1, -1):  # what was said last counts
        sentence, question = sentences[i]
        sentence = _MISHEARD_ON.sub(r"\1bật ", sentence)
        found = _SONG.search(sentence)
        if found:
            title = found["title"].strip(" ,:")
            while again := _SONG.match(title):  # "Bật bài, bật bài Lạc Trôi"
                title = again["title"].strip(" ,:")
            title = re.sub(r"^của\s+", "", fix_names(_WHERE.sub("", title)))
            title = _POLITE_END.sub("", " " + title).strip(" ,")
            before = sentence[:found.start()] + found["between"]
            if _REFUSED.search(before) or _NO_TITLE.match(title) or (question and found[1] == "nghe"):
                continue
            for more, _ in sentences[i + 1:i + 2]:  # "Bật nhạc Sơn Tùng. Bài Lạc Trôi"
                if re.match(r"(bài|bản)\b", more) and len(more.split()) <= 8:
                    title = f"{title} {_POLITE_END.sub('', more)}".strip()
            # Not removed after a title: "Hãy Trao Cho Anh" is one
            only_polite = re.fullmatch(r"cho (?:tôi|tui|mình|anh|em|chị)(?: nghe)?", title)
            return ANY_MUSIC if not title or only_polite else title
        plain = _POLITE_END.sub("", fix_names(sentence))
        artist = re.fullmatch(r"(?:trung (?:ơi|à)[ ,]*)?(?:bật|mở|phát)\s+(\S+)", plain)
        if artist and artist[1] in _ARTISTS:  # "Bật MCK"
            return artist[1]
        bare = _BARE_SONG.fullmatch(plain)
        if bare and len({_MISHEARD_ON.sub('bật ', _POLITE_END.sub('', s)) for s, _ in sentences}) == 1 and not question and not _NOT_A_SONG.search(bare["title"]):
            return bare["title"]
    return None


def _last_sentence(text: str) -> str:
    text = unicodedata.normalize("NFC", text).casefold()
    parts = [part.strip(" ,") for part in re.split(r"[.!…]+(?:\s+|$)", text) if part.strip(" ,")]
    return parts[-1] if parts else ""


def _plain(text: str) -> str:
    """The last sentence without a form of address, politeness or question mark."""
    text = re.sub(r"^(?:trung|jarvis) ?(?:ơi|à)?[ ,]+", "", _last_sentence(text))
    return _POLITE_END.sub("", " " + text.rstrip("? ")).strip(" ,")


_REMIND = re.compile(r"\bnhắc(?: nhở)?\b(?:\s+(?:cho|tôi|tui|tớ|mình|anh|em|chị|bọn|tụi|cả|nhóm)\b)*(?:\s+(?:là|rằng)\b)?")
_ALARM = re.compile(r"\b(?:đặt|cài|hẹn|để|báo)?\s*\b(?:báo thức|đánh thức|hẹn giờ|đếm ngược|bấm giờ|gọi (?:\w+ )?dậy)\b")
_NO_REMINDER = re.compile(r"\b(đừng|khỏi|sao|hồi|nãy|hôm qua|mấy|bao nhiêu|bao lâu|hủy|huỷ|xóa|xoá|bỏ)\b")
_STOP_MUSIC = re.compile(r"\b(tắt|dừng|ngừng|ngưng)\s+(?:nhạc|bài)\b")


def reminder_request(text: str, now):
    """(moment, text, repeat, action) for "nhắc tôi 10 phút nữa ...", "báo thức 7 giờ", "10 phút nữa tắt đèn"; else None."""
    said = re.sub(r"\s*\b(?:được|đc) không\s*\?*$", "", _last_sentence(text))
    if "?" in said or _NO_REMINDER.search(said) or len(said.split()) > 30:
        return None
    when = find_time(said, now)
    if when is None:
        return None
    remind = _REMIND.search(when.rest)
    if remind:
        message = _POLITE_END.sub("", when.rest[remind.end():]).strip(" ,")
        if not message:  # "10 phút nữa họp nhóm, nhắc tôi nha"
            message = re.sub(r"^(?:trung|jarvis) ?(?:ơi|à)?[ ,]*|\bnhớ$", "", when.rest[:remind.start()].strip(" ,")).strip(" ,")
        return when.at, message[:1].upper() + message[1:] or "Tới giờ rồi", when.repeat, None
    alarm = _ALARM.search(when.rest)
    if not alarm and not when.anchored:
        return None
    command = " ".join(_ALARM.sub(" ", when.rest).split()).strip(" ,")
    changes = light_command(command)
    if changes:
        return when.at, command[:1].upper() + command[1:], when.repeat, {"light": changes}
    if _STOP_MUSIC.search(command) and len(command.split()) <= 8:
        return when.at, "Tắt nhạc", when.repeat, {"stop_music": True}
    song = song_request(command)
    if song:
        return when.at, f"Bật nhạc: {song}", when.repeat, {"song": song}
    if alarm:
        return when.at, f"Hết giờ: {when.length}" if when.length else "Báo thức", when.repeat, None
    return None


_CANCEL = re.compile(r"(?:hủy|huỷ|xóa|xoá|bỏ|tắt)(?P<all> hết| tất cả| toàn bộ)?(?: các| cái| mấy cái)? "
                     r"(?:báo thức|hẹn giờ|lời nhắc|nhắc nhở|đếm ngược)(?P<all2> hết| tất cả)?")


def cancel_request(text: str):
    """"all", "one" or None."""
    found = _CANCEL.fullmatch(_plain(text))
    return None if not found else "all" if found["all"] or found["all2"] else "one"


_MUSIC = [
    ("stop", re.compile(r"(?:tắt|dừng|ngừng|ngưng)(?: (?:nhạc|bài|bài hát|phát nhạc))?(?: này| lại| hẳn| luôn)*")),
    ("next", re.compile(r"(?:(?:chuyển|qua|sang|đổi|bật|mở|phát|next|bỏ qua|nghe) )?(?:bài )(?:khác|tiếp|tiếp theo|kế|kế tiếp|sau|mới)"
                        r"|(?:chuyển|qua|đổi|next|bỏ qua)(?: bài)?(?: này)?")),
    ("resume", re.compile(r"(?:phát|bật|nghe|mở|chơi) tiếp(?: nhạc| bài này| đi)*|tiếp tục(?: phát)?(?: nhạc)?")),
]


def music_command(text: str):
    """"stop", "next", "resume" or None. Only meant for when there is music."""
    plain = _plain(text)
    return next((name for name, pattern in _MUSIC if pattern.fullmatch(plain)), None)


_QUEUE = re.compile(r"thêm (?:bài hát|bài|nhạc) (?P<title>.+?)(?: vào (?:hàng chờ|danh sách(?: phát)?|hàng đợi))?"
                    r"|(?:lát|lát nữa|tiếp theo|xong bài này)(?: thì)? (?:bật|mở|phát) (?:bài hát|bài|nhạc) (?P<title2>.+)")


def queue_request(text: str):
    """The song to play after the current one, or None."""
    found = _QUEUE.fullmatch(_plain(text))
    title = found and (found["title"] or found["title2"])
    return None if not title or _NO_TITLE.match(title) or title in ("nữa", "khác", "mới") else fix_names(title)


VOLUME_STEP = 15
_LOUDER = re.compile(r"(?:(?:nói|mở|bật|cho|vặn|chỉnh) )?(?:(?:nhạc|loa|tiếng|âm lượng) )?(?:to|lớn)(?: tiếng)?(?: lên| hơn)(?: (?:chút|xíu|tí|một chút|nữa|hơn))*"
                     r"|tăng (?:âm lượng|tiếng|loa|volume)(?: lên)?(?: (?:chút|xíu|tí|một chút|nữa))*")
_SOFTER = re.compile(r"(?:(?:nói|mở|bật|cho|vặn|chỉnh) )?(?:(?:nhạc|loa|tiếng|âm lượng) )?nhỏ(?: tiếng)?(?: lại| xuống| hơn)(?: (?:chút|xíu|tí|một chút|nữa))*"
                     r"|giảm (?:âm lượng|tiếng|loa|volume)(?: xuống| lại)?(?: (?:chút|xíu|tí|một chút|nữa))*")
_VOLUME = re.compile(r"(?:(?:chỉnh|đặt|để|cho|tăng|giảm|mở|vặn) )?(?:âm lượng|volume|loa)(?: (?:lên|xuống|còn|về|mức|ở|là|tới|đến))* "
                     r"(?P<value>\d{1,3})(?: ?%| phần trăm)?")


def volume_command(text: str):
    """("volume", percent), ("change", difference) or None."""
    plain = _plain(text)
    exact = _VOLUME.fullmatch(plain)
    if exact:
        return ("volume", int(exact["value"])) if int(exact["value"]) <= 100 else None
    return ("change", VOLUME_STEP) if _LOUDER.fullmatch(plain) else ("change", -VOLUME_STEP) if _SOFTER.fullmatch(plain) else None
