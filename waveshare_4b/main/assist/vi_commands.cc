#include "assist/vi_commands.h"

#include <algorithm>
#include <cstdio>
#include <vector>

#include "assist/vi_regex.h"

namespace vi {

namespace {

constexpr int kMaxWords = 12;
constexpr int kVolumeStep = 15;

struct Unit {
    const char32_t* word;
    int value;
};
constexpr Unit kUnits[] = {{U"một", 1}, {U"mốt", 1}, {U"hai", 2}, {U"ba", 3},  {U"bốn", 4}, {U"tư", 4},  {U"năm", 5},
                           {U"lăm", 5}, {U"sáu", 6}, {U"bảy", 7}, {U"bẩy", 7}, {U"tám", 8}, {U"chín", 9}};

// Pieces used inside several patterns
const std::string kU = "một|mốt|hai|ba|bốn|tư|năm|lăm|sáu|bảy|bẩy|tám|chín";
const std::string kTens = "(?:(?:" + kU + ") mươi|mười)(?: (?:" + kU + ")\\b)?";
const std::string kN = "(?:\\d{1,3}|" + kTens + "|(?:" + kU + ")\\b)";
const std::string kPiece = "\\b(" + kN + ")\\s*(tiếng|giờ|phút|giây)\\b(\\s*rưỡi\\b)?";
const std::string kPart = "sáng|trưa|chiều|tối|đêm|khuya";
const std::string kDay = "ngày mai|ngày mốt|hôm nay|mai|mốt|nay";
const std::string kRepeat = "mỗi ngày|h[àằ]ng ngày|ngày nào cũng|các ngày trong tuần|ngày thường";

struct NameFix {
    Regex wrong, twice;
    Text name;
    NameFix(const char* pattern, const std::string& n)
        : wrong(pattern, true), twice("\\b" + n + "(?:[\\s,.]+" + n + "\\b)+"), name(decode(n)) {}
};

struct Patterns {
    Regex on{R"(\b(bật|mở)\b)"};
    Regex off{R"(\btắt\b)"};
    Regex change{R"(\b(bật|mở|đổi|chuyển|chỉnh|đặt|cho|để|sang|qua|thành)\b)"};
    Regex color{R"(\b(xanh dương|trắng ấm|xanh lá|trắng|vàng|hồng|cam|tím|đỏ|xanh)\b)"};
    Regex percent{R"(\b(\d{1,3})\s*(?:%|phần trăm)|\bsáng\D{0,12}\b(\d{1,3})\b)"};
    // Questions, negations and talk about the lamp are not commands.
    Regex not_a_command{R"(\b(không|chưa|đừng|sao|đang|hả|nãy|hồi|khi|nếu|lúc)\b|\?)"};
    Regex lamp{R"(\bđèn\b)"};
    Regex ends{R"([.!…]+\s*)"};
    Regex code{R"([{}\[\]<>=`]|\w_\w|\w\.\w+[._(]|"\w+"\s*:|#[0-9A-Fa-f]{6}\b)"};

    Regex song{R"(\b(bật|mở|phát|chơi|nghe)\b(?P<between>.{0,25}?)\b(?:bài hát|bài nhạc|bản nhạc|ca khúc|bài|nhạc)\b(?P<title>.*))"};
    Regex bare_song{R"((?:trung (?:ơi|à)[ ,]*)?(?:bật|mở|phát)\s+(?P<title>\S+(?: \S+){1,8}))"};
    Regex not_a_song{R"(\b(đèn|quạt|màu|máy|ổ cắm|cửa|tivi|điều hòa|điều hoà|sáng|cái|con|file|web|app|màn hình|wifi|)"
                     R"(lên|luôn|nó|hết|rồi|loa|điện|tiếng|ra|này|đó|kia|thử|giùm|không|chưa|sao|hả|gì|nào)\b)"};
    Regex refused{R"(\b(không|chưa|đừng|sao|đang|nãy|hồi|khi|nếu|lúc|tắt|dừng)\b)"};
    Regex no_title{R"((này|đó|kia|gì|nào|tập|học|báo|viết|làm|toán)\b)"};
    Regex polite_end{R"((?:[\s,]+(?:được không|đi|nha|nhé|nào|với|coi|giùm|dùm|trung|trung ơi|)"
                     R"((?:trên|từ|ở) youtube|youtube))+$)"};
    // Names the server's speech recognition gets wrong: what it writes -> what to look for.
    NameFix names[4] = {
        {R"(\b(?:wx\w*(?: ?(?:r ?d|đi|die|ride)\b)?|w x(?: r d(?: i e)?)?|(?:wes|west|word|quơ|quở|guơ|goa|goát|quớt|uớt|wơ|)"
         R"(quer|were) ?(?:đi|di|die|đì|đy)|wordy|wordie|weirdie|birdie)\b)", "WXRDIE"},
        // Ordinary words, so only as the artist: "bài của quá đi", "nhạc quá đi"
        {R"((?:^|(?<=\bcủa )|(?<=\bnhạc ))quá đi\b)", "WXRDIE"},
        {R"(\b(?:em|m)[ .-]*(?:xi|xy|si|sy|ci|xê|sê|c)[ .-]*(?:kây|cây|kê|kay|key|cay|ca|k)\b)", "MCK"},
        {R"(\b(?:website|west ?side) (?:squat|squad|squát|quát|swap)\b)", "Westside Squad"},
    };
    Regex hesitation{R"((?<=\s)(?:ờ|ừm|ờm)[ ,]+)"};  // not at the start, where it may be a misheard "bật"
    Regex where{R"(^(?:(?:trên|từ|ở) )?youtube[ ,]+)"};
    // "Bật ờ bật ..." is often written as "Bọt ờ bọt ..." or "Bọc ..."
    Regex misheard_on{R"(^((?:trung (?:ơi|à)[ ,]*)?)(?:ờ[ ,]*)?(?:(?:bật|bọt|bọc|bậc)[ ,]+(?:ờ[ ,]+)?)+(?=\S))"};
    Regex sentence_end{R"([.!?…]+(?:\s+|$))"};
    Regex by{R"(^của\s+)"};
    Regex more_title{R"((bài|bản)\b)"};
    Regex only_polite{R"(cho (?:tôi|tui|mình|anh|em|chị)(?: nghe)?)"};
    Regex one_word{R"((?:trung (?:ơi|à)[ ,]*)?(?:bật|mở|phát)\s+(\S+))"};

    Regex statement_end{R"([.!…]+(?:\s+|$))"};
    Regex address{R"(^(?:trung|jarvis) ?(?:ơi|à)?[ ,]+)"};
    Regex cancel{R"((?:hủy|huỷ|xóa|xoá|bỏ|tắt)(?P<all> hết| tất cả| toàn bộ)?(?: các| cái| mấy cái)? )"
                 R"((?:báo thức|hẹn giờ|lời nhắc|nhắc nhở|đếm ngược)(?P<all2> hết| tất cả)?)"};
    Regex music_stop{R"((?:tắt|dừng|ngừng|ngưng)(?: (?:nhạc|bài|bài hát|phát nhạc))?(?: này| lại| hẳn| luôn)*)"};
    Regex music_next{R"((?:(?:chuyển|qua|sang|đổi|bật|mở|phát|next|bỏ qua|nghe) )?(?:bài )(?:khác|tiếp|tiếp theo|kế|kế tiếp|sau|mới))"
                     R"(|(?:chuyển|qua|đổi|next|bỏ qua)(?: bài)?(?: này)?)"};
    Regex music_resume{R"((?:phát|bật|nghe|mở|chơi) tiếp(?: nhạc| bài này| đi)*|tiếp tục(?: phát)?(?: nhạc)?)"};
    Regex queue{R"(thêm (?:bài hát|bài|nhạc) (?P<title>.+?)(?: vào (?:hàng chờ|danh sách(?: phát)?|hàng đợi))?)"
                R"(|(?:lát|lát nữa|tiếp theo|xong bài này)(?: thì)? (?:bật|mở|phát) (?:bài hát|bài|nhạc) (?P<title2>.+))"};
    Regex louder{R"((?:(?:nói|mở|bật|cho|vặn|chỉnh) )?(?:(?:nhạc|loa|tiếng|âm lượng) )?(?:to|lớn)(?: tiếng)?(?: lên| hơn)(?: (?:chút|xíu|tí|một chút|nữa|hơn))*)"
                 R"(|tăng (?:âm lượng|tiếng|loa|volume)(?: lên)?(?: (?:chút|xíu|tí|một chút|nữa))*)"};
    Regex softer{R"((?:(?:nói|mở|bật|cho|vặn|chỉnh) )?(?:(?:nhạc|loa|tiếng|âm lượng) )?nhỏ(?: tiếng)?(?: lại| xuống| hơn)(?: (?:chút|xíu|tí|một chút|nữa))*)"
                 R"(|giảm (?:âm lượng|tiếng|loa|volume)(?: xuống| lại)?(?: (?:chút|xíu|tí|một chút|nữa))*)"};
    Regex volume{R"((?:(?:chỉnh|đặt|để|cho|tăng|giảm|mở|vặn) )?(?:âm lượng|volume|loa)(?: (?:lên|xuống|còn|về|mức|ở|là|tới|đến))* )"
                 R"((?P<value>\d{1,3})(?: ?%| phần trăm)?)"};

    Regex remind{R"(\bnhắc(?: nhở)?\b(?:\s+(?:cho|tôi|tui|tớ|mình|anh|em|chị|bọn|tụi|cả|nhóm)\b)*(?:\s+(?:là|rằng)\b)?)"};
    Regex alarm{R"(\b(?:đặt|cài|hẹn|để|báo)?\s*\b(?:báo thức|đánh thức|hẹn giờ|đếm ngược|bấm giờ|gọi (?:\w+ )?dậy)\b)"};
    Regex no_reminder{R"(\b(đừng|khỏi|sao|hồi|nãy|hôm qua|mấy|bao nhiêu|bao lâu|hủy|huỷ|xóa|xoá|bỏ)\b)"};
    Regex stop_music{R"(\b(tắt|dừng|ngừng|ngưng)\s+(?:nhạc|bài)\b)"};
    Regex can_you{R"(\s*\b(?:được|đc) không\s*\?*$)"};
    Regex before_remind{R"(^(?:trung|jarvis) ?(?:ơi|à)?[ ,]*|\bnhớ$)"};

    Regex half_hour{R"(\bnửa (tiếng|giờ)\b)"};
    Regex piece{kPiece};
    Regex duration{R"((?P<before>\b(?:trong vòng|trong|sau)\s+)?(?P<length>)" + kPiece + R"((?:\s*(?:và\s+)?)" + kPiece +
                   R"()*)(?P<after>\s*(?:đồng hồ\s*)?\b(?:nữa|sau)\b)?)"};
    // A spoken minute needs "phút" or a ten: in "7 giờ ba gọi điện" it is somebody's father.
    Regex clock{R"((?:\b(?P<repeat1>)" + kRepeat + "|mỗi(?= (?:" + kPart + R"()\b))\s+)?(?:\b(?P<part1>)" + kPart +
                R"()\s+)?(?:\b(?P<day1>)" + kDay + R"()\s+)?(?P<at>\b(?:vào lúc|vào|lúc)\s+)?\b(?P<hour>)" + kN +
                R"()\s*(?:giờ|h|:)(?:\s*(?:(?P<half>rưỡi)\b|kém\s+(?P<to>)" + kN + R"()(?:\s*phút\b)?|(?P<minute>\d{1,2}\b|)" + kTens +
                "|(?:" + kU + R"()(?= phút))(?:\s*phút\b)?))?(?![\w:])(?:\s+(?P<part2>)" + kPart + R"()\b)?(?:\s+(?P<day2>)" + kDay +
                R"()\b)?(?:\s+(?P<repeat2>)" + kRepeat + R"()\b)?)"};
};

const Patterns& P() {
    static const Patterns patterns;
    return patterns;
}

bool contains(const Text& text, const char32_t* part) { return text.find(part) != Text::npos; }

Text strip(const Text& text, const char32_t* chars) {
    const size_t first = text.find_first_not_of(chars);
    if (first == Text::npos) return {};
    return text.substr(first, text.find_last_not_of(chars) - first + 1);
}

Text rstrip(const Text& text, const char32_t* chars) {
    const size_t last = text.find_last_not_of(chars);
    return last == Text::npos ? Text() : text.substr(0, last + 1);
}

std::vector<Text> words(const Text& text) {
    std::vector<Text> out;
    Text word;
    for (char32_t c : text) {
        if (!is_space(c)) {
            word += c;
        } else if (!word.empty()) {
            out.push_back(std::move(word));
            word.clear();
        }
    }
    if (!word.empty()) out.push_back(std::move(word));
    return out;
}

size_t word_count(const Text& text) { return words(text).size(); }

Text one_spaced(const Text& text) {
    Text out;
    for (const Text& w : words(text)) {
        if (!out.empty()) out += U' ';
        out += w;
    }
    return out;
}

// The parts between the matches; `marks` gets the matches themselves.
std::vector<Text> split(const Regex& at, const Text& text, std::vector<Text>* marks = nullptr) {
    std::vector<Text> parts;
    size_t from = 0;
    Match m;
    while (from <= text.size() && at.search(text, &m, from) && m.end() > m.start()) {
        parts.push_back(text.substr(from, m.start() - from));
        if (marks) marks->push_back(text.substr(m.start(), m.end() - m.start()));
        from = m.end();
    }
    parts.push_back(text.substr(from));
    return parts;
}

Text without_polite_end(const Text& text) { return P().polite_end.replace(U" " + text, U""); }

Text fix(Text text) {
    for (const NameFix& f : P().names) text = f.twice.replace(f.wrong.replace(text, f.name), f.name);
    return text;
}

Text last_sentence(const std::string& text) {
    Text last;
    for (const Text& part : split(P().statement_end, lower(decode(text)))) {
        Text s = strip(part, U" ,");
        if (!s.empty()) last = std::move(s);
    }
    return last;
}

// The last sentence without a form of address, politeness or question mark.
Text plain(const std::string& text) {
    const Text said = P().address.replace(last_sentence(text), U"");
    return strip(without_polite_end(rstrip(said, U"? ")), U" ,");
}

Text capital(Text text) {
    if (!text.empty()) {
        char32_t& c = text[0];
        for (char32_t up : {c - 32, c - 1}) {
            if (up < c && lower(Text(1, up))[0] == c) {
                c = up;
                break;
            }
        }
    }
    return text;
}

int64_t day_start(int64_t t) { return t - (t % 86400 + 86400) % 86400; }
int weekday(int64_t t) { return static_cast<int>(((day_start(t) / 86400) % 7 + 7 + 3) % 7); }  // 1970-01-01 was a Thursday

int number(const Text& text) {
    if (text[0] >= '0' && text[0] <= '9') {
        int v = 0;
        for (char32_t c : text) v = v * 10 + static_cast<int>(c - '0');
        return v;
    }
    const auto unit = [](const Text& w) {
        for (const Unit& u : kUnits) {
            if (w == u.word) return u.value;
        }
        return 0;
    };
    const std::vector<Text> w = words(text);
    if (w[0] == U"mười") return 10 + (w.size() > 1 ? unit(w[1]) : 0);
    if (w.size() > 1) return unit(w[0]) * 10 + (w.size() > 2 ? unit(w[2]) : 0);  // "hai mươi", "hai mươi lăm"
    return unit(w[0]);
}

Text without(const Text& text, const Match& m) {
    return strip(one_spaced(text.substr(0, m.start()) + U" " + text.substr(m.end())), U" ,");
}

bool clock_time(const Text& text, const Match& m, int64_t now, When* out) {
    const Regex& re = P().clock;
    const auto get = [&](const char* name) { return re.get(text, m, name); };
    int hour = number(get("hour")), minute = 0;
    if (m.has(re.group("half"))) {
        minute = 30;
    } else if (m.has(re.group("minute"))) {
        minute = number(get("minute"));
    } else if (m.has(re.group("to"))) {
        --hour;
        minute = 60 - number(get("to"));
    }
    const Text part = m.has(re.group("part1")) ? get("part1") : get("part2");
    const Text day = m.has(re.group("day1")) ? get("day1") : get("day2");
    if (hour < 0 || hour > 24 || minute < 0 || minute > 59) return false;
    const bool night = part == U"đêm" || part == U"khuya";
    if (((part == U"chiều" || part == U"tối") && hour < 12) || (part == U"trưa" && hour < 5) || (night && hour > 7 && hour < 12)) {
        hour += 12;
    } else if ((part == U"tối" || night) && hour == 12) {
        hour = 24;
    }
    const int ahead = contains(day, U"mai") ? 1 : contains(day, U"mốt") ? 2 : 0;
    int64_t at = day_start(now) + ahead * 86400LL + hour * 3600LL + minute * 60LL;
    if (at <= now && !ahead) {
        if (part.empty() && hour <= 12 && at + 12 * 3600 > now) {
            at += 12 * 3600;  // "nhắc tôi lúc 3 giờ" said at noon
        } else if (contains(day, U"nay")) {
            return false;     // already past
        } else {
            at += 86400;
        }
    }
    const Text said = m.has(re.group("repeat1")) ? get("repeat1") : get("repeat2");
    out->repeat = said.empty() ? Repeat::None : contains(said, U"tuần") || contains(said, U"thường") ? Repeat::Weekdays : Repeat::Daily;
    while (out->repeat == Repeat::Weekdays && weekday(at) > 4) at += 86400;
    out->at = at;
    out->rest = encode(without(text, m));
    out->length.clear();
    out->anchored = m.has(re.group("at")) || !said.empty() || !day.empty() || m.start() == 0;
    return true;
}

}  // namespace

Moment moment(int64_t t) {
    const int64_t days = day_start(t) / 86400;
    const int left = static_cast<int>(t - day_start(t));
    // Days -> civil date (Howard Hinnant's algorithm)
    const int64_t z = days + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int doe = static_cast<int>(z - era * 146097);
    const int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int mp = (5 * doy + 2) / 153;
    const int month = mp < 10 ? mp + 3 : mp - 9;
    return {static_cast<int>(yoe + era * 400) + (month <= 2 ? 1 : 0), month, doy - (153 * mp + 2) / 5 + 1,
            left / 3600, left / 60 % 60, left % 60, weekday(t)};
}

std::string capitalized(const std::string& text) { return encode(capital(decode(text))); }

bool light_command(const std::string& said, LightChange* out) {
    // Other people's words may come first; the command is what was said last.
    Text text;
    for (const Text& part : split(P().ends, lower(decode(said)))) {
        if (word_count(part) > 0) text = part;
    }
    if (text.empty() || P().not_a_command.found_in(text) || word_count(text) > kMaxWords) return false;
    const bool lamp = P().lamp.found_in(text), on = P().on.found_in(text);
    *out = {};
    if (P().off.found_in(text)) return lamp && !on;
    Match color, percent;
    if (P().color.search(text, &color) && P().change.found_in(text) && (lamp || contains(text, U"màu"))) {
        const Text name = P().color.get(text, color, 1);
        out->color = name == U"xanh" ? "xanh dương" : encode(name);
    }
    if (P().percent.search(text, &percent) &&
        (lamp || contains(text, U"độ sáng") || (percent.has(1) && contains(text, U"sáng")))) {
        const int value = number(P().percent.get(text, percent, percent.has(1) ? 1 : 2));
        if (value >= 1 && value <= 100) out->brightness = value;
    }
    out->on = !out->color.empty() || out->brightness > 0 || (on && lamp);
    return out->on;
}

bool calls_by_name(const std::string& said, const std::string& names) {
    std::string any;
    size_t from = 0;
    const std::string list = encode(lower(decode(names)));
    while (from <= list.size()) {
        const size_t comma = std::min(list.find(',', from), list.size());
        const std::string name = encode(one_spaced(decode(list.substr(from, comma - from))));
        from = comma + 1;
        if (name.empty()) continue;
        if (!any.empty()) any += '|';
        for (char c : name) {
            if (static_cast<uint8_t>(c) < 0x80 && std::string("\\^$.|?*+()[]{}-").find(c) != std::string::npos) any += '\\';
            any += c;
        }
    }
    if (any.empty()) return false;
    const Regex called("\\b(?:" + any + ")(?: (?:ơi|à|ới)\\b|$|[.!?]*$)|(?:^|[.!?,] *)(?:" + any + "),");
    return called.found_in(lower(decode(said)));
}

bool looks_like_code(const std::string& text) { return P().code.found_in(decode(text)); }

std::string fix_names(const std::string& text) { return encode(fix(decode(text))); }

std::string song_request(const std::string& said) {
    const Patterns& p = P();
    struct Sentence {
        Text text;
        bool question;
    };
    std::vector<Sentence> sentences;
    std::vector<Text> marks;
    const std::vector<Text> parts = split(p.sentence_end, p.hesitation.replace(lower(decode(said)), U""), &marks);
    for (size_t i = 0; i < parts.size(); ++i) {
        Text s = strip(parts[i], U" ,;:\"");
        if (!s.empty()) sentences.push_back({std::move(s), i < marks.size() && contains(marks[i], U"?")});
    }
    const auto heard_right = [&p](const Text& s, bool keep_address) {  // "Bọt ờ bọt" -> "bật"
        Match m;
        if (!p.misheard_on.search(s, &m)) return s;
        return (keep_address ? p.misheard_on.get(s, m, 1) : Text()) + U"bật " + s.substr(m.end());
    };
    for (size_t i = sentences.size(); i-- > 0;) {  // what was said last counts
        const bool question = sentences[i].question;
        const Text sentence = heard_right(sentences[i].text, true);
        Match m;
        if (p.song.search(sentence, &m)) {
            Text title = strip(p.song.get(sentence, m, "title"), U" ,:");
            for (Match again; p.song.match(title, &again);) {  // "Bật bài, bật bài Lạc Trôi"
                title = strip(p.song.get(title, again, "title"), U" ,:");
            }
            title = p.by.replace(fix(p.where.replace(title, U"")), U"");
            title = strip(without_polite_end(title), U" ,");
            const Text before = sentence.substr(0, m.start()) + p.song.get(sentence, m, "between");
            Match no;
            if (p.refused.found_in(before) || p.no_title.match(title, &no) || (question && p.song.get(sentence, m, 1) == U"nghe")) continue;
            if (i + 1 < sentences.size()) {  // "Bật nhạc Sơn Tùng. Bài Lạc Trôi"
                const Text& more = sentences[i + 1].text;
                if (p.more_title.match(more, &no) && word_count(more) <= 8) {
                    title = strip(title + U" " + p.polite_end.replace(more, U""), U" \t");
                }
            }
            // Not removed after a title: "Hãy Trao Cho Anh" is one
            return title.empty() || p.only_polite.fullmatch(title, &no) ? kAnyMusic : encode(title);
        }
        const Text bare = p.polite_end.replace(fix(sentence), U"");
        if (p.one_word.fullmatch(bare, &m)) {  // "Bật MCK"
            const Text artist = p.one_word.get(bare, m, 1);
            if (artist == U"WXRDIE" || artist == U"MCK") return encode(artist);
        }
        if (p.bare_song.fullmatch(bare, &m) && !question) {
            const Text title = p.bare_song.get(bare, m, "title");
            bool same = true;  // nothing else may have been said
            const Text first = heard_right(p.polite_end.replace(sentences[0].text, U""), false);
            for (const Sentence& s : sentences) same = same && heard_right(p.polite_end.replace(s.text, U""), false) == first;
            if (same && !p.not_a_song.found_in(title)) return encode(title);
        }
    }
    return "";
}

std::string queue_request(const std::string& text) {
    const Regex& re = P().queue;
    const Text said = plain(text);
    Match m, no;
    if (!re.fullmatch(said, &m)) return "";
    Text title = re.get(said, m, "title");
    if (title.empty()) title = re.get(said, m, "title2");
    if (title.empty() || P().no_title.match(title, &no) || title == U"nữa" || title == U"khác" || title == U"mới") return "";
    return encode(fix(title));
}

MusicCommand music_command(const std::string& text) {
    const Text said = plain(text);
    Match m;
    return P().music_stop.fullmatch(said, &m)     ? MusicCommand::Stop
           : P().music_next.fullmatch(said, &m)   ? MusicCommand::Next
           : P().music_resume.fullmatch(said, &m) ? MusicCommand::Resume
                                                  : MusicCommand::None;
}

VolumeCommand volume_command(const std::string& text) {
    const Text said = plain(text);
    Match m;
    if (P().volume.fullmatch(said, &m)) {
        const int value = number(P().volume.get(said, m, "value"));
        return value <= 100 ? VolumeCommand{VolumeKind::Exact, value} : VolumeCommand{};
    }
    if (P().louder.fullmatch(said, &m)) return {VolumeKind::Change, kVolumeStep};
    if (P().softer.fullmatch(said, &m)) return {VolumeKind::Change, -kVolumeStep};
    return {};
}

Cancel cancel_request(const std::string& text) {
    const Regex& re = P().cancel;
    Match m;
    if (!re.fullmatch(plain(text), &m)) return Cancel::None;
    return m.has(re.group("all")) || m.has(re.group("all2")) ? Cancel::All : Cancel::One;
}

bool find_time(const std::string& said, int64_t now, When* out) {
    const Patterns& p = P();
    const Text text = p.half_hour.replace(decode(said), U"30 phút");
    Match m;
    for (size_t from = 0; from <= text.size() && p.duration.search(text, &m, from); from = m.end()) {
        const bool marked = m.has(p.duration.group("before")) || m.has(p.duration.group("after"));
        const Text length = p.duration.get(text, m, "length");
        if (contains(length, U"giờ") && !marked) continue;  // "7 giờ 30 phút" is a time of day
        double seconds = 0;
        Match piece;
        for (size_t at = 0; at <= length.size() && p.piece.search(length, &piece, at); at = piece.end()) {
            const Text unit = p.piece.get(length, piece, 2);
            seconds += (number(p.piece.get(length, piece, 1)) + (piece.has(3) ? 0.5 : 0.0)) *
                       (unit == U"phút" ? 60 : unit == U"giây" ? 1 : 3600);
        }
        if (seconds <= 0 || seconds > 7 * 86400) return false;
        out->at = now + static_cast<int64_t>(seconds);
        out->rest = encode(without(text, m));
        out->repeat = Repeat::None;
        out->length = encode(length);
        out->anchored = marked;
        return true;
    }
    return p.clock.search(text, &m) && clock_time(text, m, now, out);
}

std::string say_time(int64_t at, int64_t now) {
    const Moment m = moment(at);
    const int64_t days = (day_start(at) - day_start(now)) / 86400;
    char clock[32], day[40];
    std::snprintf(clock, sizeof(clock), m.minute ? "%d giờ %d" : "%d giờ", m.hour, m.minute);
    std::snprintf(day, sizeof(day), "ngày %d tháng %d", m.day, m.month);
    return std::string(clock) + " " + (days == 0 ? "hôm nay" : days == 1 ? "ngày mai" : day);
}

bool reminder_request(const std::string& text, int64_t now, ReminderRequest* out) {
    const Patterns& p = P();
    const Text said = p.can_you.replace(last_sentence(text), U"");
    if (contains(said, U"?") || p.no_reminder.found_in(said) || word_count(said) > 30) return false;
    When when;
    if (!find_time(encode(said), now, &when)) return false;
    *out = {};
    out->at = when.at;
    out->repeat = when.repeat;
    const Text rest = decode(when.rest);
    Match m;
    if (p.remind.search(rest, &m)) {
        Text message = strip(p.polite_end.replace(rest.substr(m.end()), U""), U" ,");
        if (message.empty()) {  // "10 phút nữa họp nhóm, nhắc tôi nha"
            message = strip(p.before_remind.replace(strip(rest.substr(0, m.start()), U" ,"), U""), U" ,");
        }
        out->text = message.empty() ? "Tới giờ rồi" : encode(capital(message));
        return true;
    }
    const bool alarm = p.alarm.found_in(rest);
    if (!alarm && !when.anchored) return false;
    const Text command = strip(one_spaced(p.alarm.replace(rest, U" ")), U" ,");
    const std::string plain_command = encode(command);
    if (light_command(plain_command, &out->light)) {
        out->action = Action::Light;
        out->text = encode(capital(command));
        return true;
    }
    if (p.stop_music.found_in(command) && word_count(command) <= 8) {
        out->action = Action::StopMusic;
        out->text = "Tắt nhạc";
        return true;
    }
    out->song = song_request(plain_command);
    if (!out->song.empty()) {
        out->action = Action::PlaySong;
        out->text = "Bật nhạc: " + out->song;
        return true;
    }
    if (!alarm) return false;
    out->text = when.length.empty() ? "Báo thức" : "Hết giờ: " + when.length;
    return true;
}

size_t prepare_commands() {
    const Patterns& p = P();
    return p.clock.size() + p.duration.size();
}

}  // namespace vi
