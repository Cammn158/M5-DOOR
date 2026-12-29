#include "assist/vi_regex.h"

#include <algorithm>
#include <cstdlib>
#include <memory>

namespace vi {

namespace {

struct Compose {
    uint16_t letter, accent, joined;
};
constexpr Compose kCompose[] = {
#include "assist/vi_compose.inc"
};

bool is_accent(char32_t c) {
    return c == 0x300 || c == 0x301 || c == 0x302 || c == 0x303 || c == 0x306 || c == 0x309 || c == 0x31B || c == 0x323;
}

// Order in which Unicode joins them: horn, dot below, then the ones above.
int accent_order(char32_t c) { return c == 0x31B ? 0 : c == 0x323 ? 1 : 2; }

char32_t join(char32_t letter, char32_t accent) {
    for (const Compose& c : kCompose) {
        if (c.letter == letter && c.accent == accent) return c.joined;
    }
    return 0;
}

// Splits a joined letter again, so that "ậ" can also be reached from "â" + dot below.
bool split(char32_t joined, char32_t* letter, char32_t* accent) {
    for (const Compose& c : kCompose) {
        if (c.joined == joined) {
            *letter = c.letter;
            *accent = c.accent;
            return true;
        }
    }
    return false;
}

char32_t lower_char(char32_t c) {
    if (c < 0x80) return (c >= 'A' && c <= 'Z') ? c + 32 : c;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 32;
    if ((c >= 0x100 && c <= 0x137) || (c >= 0x1EA0 && c <= 0x1EF9)) return c | 1;
    if (c == 0x1A0) return 0x1A1;
    if (c == 0x1AF) return 0x1B0;
    return c;
}

bool is_digit(char32_t c) { return c >= '0' && c <= '9'; }

bool is_word(char32_t c) {
    if (c < 0x80) return is_digit(c) || c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    if (c < 0xC0) return c == 0xAA || c == 0xB5 || c == 0xBA;
    if (c == 0xD7 || c == 0xF7) return false;
    if (c >= 0x300 && c <= 0x36F) return false;    // separate accents
    if (c >= 0x2000 && c <= 0x2BFF) return false;  // punctuation, currency, arrows, symbols
    if (c >= 0x3000 && c <= 0x3004) return false;
    if (c >= 0xE000 && c <= 0xF8FF) return false;
    if (c >= 0xFE00 && c <= 0xFE6F) return false;
    if (c >= 0xFF00 && c <= 0xFF0F) return false;
    return c < 0x1F000 || c > 0x1FAFF;             // pictures
}

}  // namespace

bool is_space(char32_t c) {
    return c == ' ' || (c >= 9 && c <= 13) || (c >= 0x1C && c <= 0x1F) || c == 0x85 || c == 0xA0 || (c >= 0x2000 && c <= 0x200A) ||
           c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x3000;
}

Text decode(const std::string& s) {
    Text raw;
    raw.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const uint8_t b = static_cast<uint8_t>(s[i]);
        const int more = b < 0x80 ? 0 : (b >> 5) == 6 ? 1 : (b >> 4) == 14 ? 2 : (b >> 3) == 30 ? 3 : -1;
        if (more < 0 || i + more >= s.size()) {
            if (more == 0) raw.push_back(b);
            ++i;
            continue;
        }
        char32_t c = more == 0 ? b : b & (0x3F >> more);
        bool good = true;
        for (int k = 1; k <= more; ++k) {
            const uint8_t d = static_cast<uint8_t>(s[i + k]);
            if ((d >> 6) != 2) good = false;
            c = (c << 6) | (d & 0x3F);
        }
        if (good) raw.push_back(c);
        i += good ? more + 1 : 1;
    }
    Text out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size();) {
        char32_t base = raw[i++];
        if (i >= raw.size() || !is_accent(raw[i])) {
            out.push_back(base);
            continue;
        }
        Text accents;
        for (char32_t letter, accent; split(base, &letter, &accent); base = letter) accents.insert(accents.begin(), accent);
        while (i < raw.size() && is_accent(raw[i])) accents.push_back(raw[i++]);
        std::stable_sort(accents.begin(), accents.end(), [](char32_t a, char32_t b) { return accent_order(a) < accent_order(b); });
        Text left;
        for (char32_t a : accents) {
            const char32_t j = join(base, a);
            if (j) {
                base = j;
            } else {
                left.push_back(a);
            }
        }
        out.push_back(base);
        out += left;
    }
    return out;
}

std::string encode(const Text& text) {
    std::string s;
    s.reserve(text.size() * 2);
    for (char32_t c : text) {
        if (c < 0x80) {
            s += static_cast<char>(c);
        } else if (c < 0x800) {
            s += static_cast<char>(0xC0 | (c >> 6));
            s += static_cast<char>(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            s += static_cast<char>(0xE0 | (c >> 12));
            s += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            s += static_cast<char>(0x80 | (c & 0x3F));
        } else {
            s += static_cast<char>(0xF0 | (c >> 18));
            s += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
            s += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            s += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    return s;
}

Text lower(Text text) {
    for (char32_t& c : text) c = lower_char(c);
    return text;
}

// ------------------------------------------------------------------------------------------------
// Pattern -> tree -> program

enum : uint8_t { CHAR, ANY, CLASS, SPLIT, JUMP, SAVE, WORD_EDGE, NOT_WORD_EDGE, START, END, LOOK, MARK, MOVED, MATCH };

struct Regex::Node {
    enum Kind { Empty, Char, Any, Set, Seq, Alt, Repeat, Group, Edge, NotEdge, Start, End, Ahead, NotAhead, Behind } kind = Empty;
    char32_t c = 0;
    int index = 0;  // class or group
    int min = 0, max = -1;
    bool greedy = true;
    std::vector<Node> kids;
};

struct Regex::Parser {
    Regex& re;
    Text p;
    size_t i = 0;

    [[noreturn]] static void bad() { std::abort(); }  // the patterns are constants: a wrong one never leaves the tests
    bool more() const { return i < p.size(); }
    bool take(const char* s) {
        size_t n = 0;
        for (; s[n]; ++n) {
            if (i + n >= p.size() || p[i + n] != static_cast<char32_t>(s[n])) return false;
        }
        i += n;
        return true;
    }

    Node alternatives() {
        std::vector<Node> options{sequence()};
        while (take("|")) options.push_back(sequence());
        if (options.size() == 1) return std::move(options[0]);
        Node n;
        n.kind = Node::Alt;
        n.kids = std::move(options);
        return n;
    }

    Node sequence() {
        Node n;
        n.kind = Node::Seq;
        while (more() && p[i] != '|' && p[i] != ')') n.kids.push_back(repeated(atom()));
        return n;
    }

    int number() {
        if (!more() || !is_digit(p[i])) return -1;
        int v = 0;
        while (more() && is_digit(p[i])) v = v * 10 + static_cast<int>(p[i++] - '0');
        return v;
    }

    Node repeated(Node a) {
        for (;;) {
            int min, max;
            if (take("*")) {
                min = 0, max = -1;
            } else if (take("+")) {
                min = 1, max = -1;
            } else if (take("?")) {
                min = 0, max = 1;
            } else if (take("{")) {
                min = max = number();
                if (take(",")) max = number();
                if (min < 0 || !take("}")) bad();
            } else {
                return a;
            }
            Node n;
            n.kind = Node::Repeat;
            n.min = min;
            n.max = max;
            n.greedy = !take("?");
            n.kids.push_back(std::move(a));
            a = std::move(n);
        }
    }

    Node group(Node::Kind kind) {
        Node n;
        n.kind = kind;
        n.kids.push_back(alternatives());
        if (!take(")")) bad();
        return n;
    }

    Node capture(const std::string& name) {
        const int index = re.groups_++;
        if (!name.empty()) re.names_.emplace_back(name, index);
        Node n = group(Node::Group);
        n.index = index;
        return n;
    }

    Node set(Class c) {
        Node n;
        n.kind = Node::Set;
        n.index = static_cast<int>(re.classes_.size());
        re.classes_.push_back(std::move(c));
        return n;
    }

    Node atom() {
        if (take("(?:")) {
            Node n = alternatives();
            if (!take(")")) bad();
            return n;
        }
        if (take("(?=")) return group(Node::Ahead);
        if (take("(?!")) return group(Node::NotAhead);
        if (take("(?<=")) return group(Node::Behind);
        if (take("(?P<")) {
            std::string name;
            while (more() && p[i] != '>') name += static_cast<char>(p[i++]);
            if (!take(">")) bad();
            return capture(name);
        }
        if (take("(")) return capture("");
        if (take("[")) return char_class();
        Node n;
        if (take("^")) {
            n.kind = Node::Start;
        } else if (take("$")) {
            n.kind = Node::End;
        } else if (take(".")) {
            n.kind = Node::Any;
        } else if (take("\\")) {
            if (!more()) bad();
            const char32_t c = p[i++];
            if (c == 'b') {
                n.kind = Node::Edge;
            } else if (c == 'B') {
                n.kind = Node::NotEdge;
            } else if (c < 0x80 && std::string("dDsSwW").find(static_cast<char>(c)) != std::string::npos) {
                Class k;
                k.kinds = static_cast<char>(c);
                return set(std::move(k));
            } else {
                n.kind = Node::Char;
                n.c = c;
            }
        } else {
            if (std::string("*+?{").find(static_cast<char>(p[i])) != std::string::npos && p[i] < 0x80) bad();
            n.kind = Node::Char;
            n.c = p[i++];
        }
        if (re.ignore_case_) n.c = lower_char(n.c);
        return n;
    }

    Node char_class() {
        Class c;
        c.negated = take("^");
        for (bool first = true; more() && (first || p[i] != ']'); first = false) {
            char32_t a = p[i++];
            if (a == '\\') {
                if (!more()) bad();
                a = p[i++];
                if (a < 0x80 && std::string("dDsSwW").find(static_cast<char>(a)) != std::string::npos) {
                    c.kinds += static_cast<char>(a);
                    continue;
                }
            }
            char32_t b = a;
            if (i + 1 < p.size() && p[i] == '-' && p[i + 1] != ']') {
                b = p[i + 1];
                i += 2;
            }
            if (re.ignore_case_) a = lower_char(a), b = lower_char(b);
            c.ranges.emplace_back(a, b);
        }
        if (!take("]")) bad();
        return set(std::move(c));
    }
};

Regex::Regex(const std::string& pattern, bool ignore_case) : ignore_case_(ignore_case) {
    Parser parser{*this, decode(pattern)};
    const Node root = parser.alternatives();
    if (parser.more()) Parser::bad();
    slots_ = 2 * groups_;
    emit(root);
    code_.push_back({MATCH, false, 0, 0});
    code_.shrink_to_fit();
}

bool Regex::can_be_empty(const Node& n) {
    switch (n.kind) {
        case Node::Char:
        case Node::Any:
        case Node::Set: return false;
        case Node::Seq: return std::all_of(n.kids.begin(), n.kids.end(), can_be_empty);
        case Node::Alt: return std::any_of(n.kids.begin(), n.kids.end(), can_be_empty);
        case Node::Repeat: return n.min == 0 || can_be_empty(n.kids[0]);
        case Node::Group: return can_be_empty(n.kids[0]);
        default: return true;
    }
}

int Regex::width(const Node& n) {
    switch (n.kind) {
        case Node::Char:
        case Node::Any:
        case Node::Set: return 1;
        case Node::Group: return width(n.kids[0]);
        case Node::Seq: {
            int sum = 0;
            for (const Node& k : n.kids) sum += width(k);
            return sum;
        }
        case Node::Alt:
            for (const Node& k : n.kids) {
                if (width(k) != width(n.kids[0])) Parser::bad();
            }
            return width(n.kids[0]);
        case Node::Repeat:
            if (n.min != n.max) Parser::bad();
            return n.min * width(n.kids[0]);
        default: return 0;
    }
}

void Regex::emit(const Node& n) {
    const auto here = [this] { return static_cast<uint32_t>(code_.size()); };
    const auto put = [this](uint8_t op, bool flag = false, size_t x = 0, uint32_t y = 0) {
        if (x > 0xFFFF || code_.size() > 0xFFF0) Parser::bad();
        code_.push_back({op, flag, static_cast<uint16_t>(x), y});
        return code_.size() - 1;
    };
    switch (n.kind) {
        case Node::Empty: break;
        case Node::Char: put(CHAR, false, 0, n.c); break;
        case Node::Any: put(ANY); break;
        case Node::Set: put(CLASS, false, n.index); break;
        case Node::Edge: put(WORD_EDGE); break;
        case Node::NotEdge: put(NOT_WORD_EDGE); break;
        case Node::Start: put(START); break;
        case Node::End: put(END); break;
        case Node::Seq:
            for (const Node& k : n.kids) emit(k);
            break;
        case Node::Group:
            put(SAVE, false, 2 * n.index);
            emit(n.kids[0]);
            put(SAVE, false, 2 * n.index + 1);
            break;
        case Node::Alt: {
            std::vector<size_t> ends;
            for (size_t k = 0; k < n.kids.size(); ++k) {
                const bool last = k + 1 == n.kids.size();
                const size_t s = last ? 0 : put(SPLIT);  // x: first choice, y: second
                if (!last) code_[s].x = here();
                emit(n.kids[k]);
                if (!last) {
                    ends.push_back(put(JUMP));
                    code_[s].y = here();
                }
            }
            for (size_t e : ends) code_[e].x = here();
            break;
        }
        case Node::Repeat: {
            for (int k = 0; k < n.min; ++k) emit(n.kids[0]);
            const auto choice = [&](size_t s, size_t body, size_t out) {
                code_[s].x = static_cast<uint16_t>(n.greedy ? body : out);
                code_[s].y = static_cast<uint32_t>(n.greedy ? out : body);
            };
            if (n.max < 0) {
                const bool guard = can_be_empty(n.kids[0]);
                const int slot = guard ? slots_++ : 0;
                const size_t s = put(SPLIT);
                const size_t body = here();
                if (guard) put(MARK, false, slot);
                emit(n.kids[0]);
                if (guard) put(MOVED, false, slot);  // a round that consumed nothing ends the loop
                put(JUMP, false, s);
                choice(s, body, here());
            } else {
                std::vector<std::pair<size_t, size_t>> splits;
                for (int k = n.min; k < n.max; ++k) {
                    const size_t s = put(SPLIT);
                    splits.emplace_back(s, here());
                    emit(n.kids[0]);
                }
                for (const auto& s : splits) choice(s.first, s.second, here());
            }
            break;
        }
        case Node::Ahead:
        case Node::NotAhead:
        case Node::Behind: {
            const size_t look = put(LOOK, n.kind == Node::NotAhead);
            code_[look].y = n.kind == Node::Behind ? 1U + static_cast<uint32_t>(width(n.kids[0])) : 0U;
            emit(n.kids[0]);
            put(MATCH);
            code_[look].x = here();
            break;
        }
    }
}

// ------------------------------------------------------------------------------------------------
// Matching

bool Regex::in_class(const Class& c, char32_t ch) const {
    bool in = false;
    for (const auto& r : c.ranges) in = in || (ch >= r.first && ch <= r.second);
    for (char k : c.kinds) {
        switch (k) {
            case 'd': in = in || is_digit(ch); break;
            case 'D': in = in || !is_digit(ch); break;
            case 's': in = in || is_space(ch); break;
            case 'S': in = in || !is_space(ch); break;
            case 'w': in = in || is_word(ch); break;
            default: in = in || !is_word(ch); break;
        }
    }
    return in != c.negated;
}

bool Regex::run(size_t pc, const Text& text, int from, std::vector<int>* caps, int must_end, int* out_end, int* steps) const {
    struct Choice {
        uint32_t pc;
        int at;
        size_t undo;
    };
    std::vector<Choice> choices;
    std::vector<std::pair<int, int>> undo;
    const int n = static_cast<int>(text.size());
    int at = from;
    const auto set = [&](int slot, int value) {
        undo.emplace_back(slot, (*caps)[slot]);
        (*caps)[slot] = value;
    };
    for (;;) {
        bool ok = true;
        if (--*steps <= 0) return false;
        const Inst& in = code_[pc];
        switch (in.op) {
            case CHAR:
                ok = at < n && (ignore_case_ ? lower_char(text[at]) : text[at]) == in.y;
                ++at, ++pc;
                break;
            case ANY:
                ok = at < n && text[at] != '\n';
                ++at, ++pc;
                break;
            case CLASS:
                ok = at < n && in_class(classes_[in.x], ignore_case_ ? lower_char(text[at]) : text[at]);
                ++at, ++pc;
                break;
            case SPLIT:
                choices.push_back({in.y, at, undo.size()});
                pc = in.x;
                break;
            case JUMP: pc = in.x; break;
            case SAVE:
            case MARK:
                set(in.x, at);
                ++pc;
                break;
            case MOVED:
                ok = (*caps)[in.x] != at;
                ++pc;
                break;
            case WORD_EDGE:
            case NOT_WORD_EDGE: {
                const bool before = at > 0 && is_word(text[at - 1]);
                const bool after = at < n && is_word(text[at]);
                ok = (before != after) == (in.op == WORD_EDGE);
                ++pc;
                break;
            }
            case START:
                ok = at == 0;
                ++pc;
                break;
            case END:
                ok = at == n || (at == n - 1 && text[at] == '\n');
                ++pc;
                break;
            case LOOK: {
                const int back = in.y ? static_cast<int>(in.y) - 1 : 0;
                int end = 0;
                std::vector<int> inner = *caps;
                const bool there = at >= back && run(pc + 1, text, at - back, &inner, in.y ? at : -1, &end, steps);
                ok = there != in.flag;
                pc = in.x;
                break;
            }
            case MATCH:
                if (must_end < 0 || at == must_end) {
                    *out_end = at;
                    return true;
                }
                ok = false;
                break;
        }
        if (ok) continue;
        if (choices.empty()) return false;
        const Choice c = choices.back();
        choices.pop_back();
        while (undo.size() > c.undo) {
            (*caps)[undo.back().first] = undo.back().second;
            undo.pop_back();
        }
        pc = c.pc;
        at = c.at;
    }
}

bool Regex::try_at(const Text& text, int from, bool full, Match* m) const {
    std::vector<int> caps(slots_, -1);
    int end = 0;
    int steps = 200000;  // far more than any sentence needs; stops a pattern that would search forever
    if (!run(0, text, from, &caps, full ? static_cast<int>(text.size()) : -1, &end, &steps)) return false;
    caps[0] = from;
    caps[1] = end;
    caps.resize(2 * groups_);
    m->at = std::move(caps);
    return true;
}

bool Regex::search(const Text& text, Match* m, size_t from) const {
    for (size_t i = from; i <= text.size(); ++i) {
        if (try_at(text, static_cast<int>(i), false, m)) return true;
    }
    return false;
}

bool Regex::match(const Text& text, Match* m) const { return try_at(text, 0, false, m); }
bool Regex::fullmatch(const Text& text, Match* m) const { return try_at(text, 0, true, m); }

bool Regex::found_in(const Text& text) const {
    Match m;
    return search(text, &m);
}

int Regex::group(const char* name) const {
    for (const auto& n : names_) {
        if (n.first == name) return n.second;
    }
    return -1;
}

Text Regex::get(const Text& text, const Match& m, int group) const {
    if (group < 0 || !m.has(group) || m.end(group) < m.start(group)) return {};
    return text.substr(m.start(group), m.end(group) - m.start(group));
}

Text Regex::replace(const Text& text, const Text& with) const {
    Text out;
    size_t done = 0;
    Match m;
    for (size_t from = 0; from <= text.size() && search(text, &m, from);) {
        const size_t s = m.start(), e = m.end();
        out.append(text, done, s - done);
        out += with;
        done = e;
        if (e > s) {
            from = e;
        } else {
            if (e < text.size()) out += text[e];
            done = std::min(e + 1, text.size());
            from = e + 1;
        }
    }
    if (done < text.size()) out.append(text, done, std::string::npos);
    return out;
}

}  // namespace vi
