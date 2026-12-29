#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Small regular expressions over Unicode text. std::regex works on bytes, so \b, \w and [..] go wrong on
// Vietnamese letters, and it recurses once per character, which a task stack cannot take.
// Same syntax and results as Python's `re` for: | ( ) (?:..) (?P<name>..) (?=..) (?!..) (?<=..) [..] . ^ $
// \b \d \D \s \S \w * + ? {m,n} and the lazy forms.
namespace vi {

using Text = std::u32string;

Text decode(const std::string& utf8);  // accents written separately are joined to their letter
std::string encode(const Text& text);
Text lower(Text text);
bool is_space(char32_t c);

struct Match {
    std::vector<int> at;  // start and end of each group, -1 = not there; group 0 is the whole match

    int start(int group = 0) const { return at[2 * group]; }
    int end(int group = 0) const { return at[2 * group + 1]; }
    bool has(int group) const { return at[2 * group] >= 0; }
};

class Regex {
public:
    explicit Regex(const std::string& pattern, bool ignore_case = false);

    // First match at or after `from`.
    bool search(const Text& text, Match* m, size_t from = 0) const;
    bool match(const Text& text, Match* m) const;      // at the start of the text
    bool fullmatch(const Text& text, Match* m) const;  // the whole text
    bool found_in(const Text& text) const;

    int group(const char* name) const;  // -1 = no such group
    // The group's text, "" when it is not part of the match.
    Text get(const Text& text, const Match& m, int group) const;
    Text get(const Text& text, const Match& m, const char* name) const { return get(text, m, group(name)); }

    Text replace(const Text& text, const Text& with) const;  // every match

    size_t size() const { return code_.size(); }

private:
    struct Inst {
        uint8_t op;
        bool flag;
        uint16_t x;
        uint32_t y;
    };
    struct Class {
        std::vector<std::pair<char32_t, char32_t>> ranges;
        std::string kinds;  // d, D, s, S, w, W
        bool negated = false;
    };
    struct Node;
    struct Parser;

    bool run(size_t pc, const Text& text, int from, std::vector<int>* caps, int must_end, int* end, int* steps) const;
    bool try_at(const Text& text, int from, bool full, Match* m) const;
    bool in_class(const Class& c, char32_t ch) const;
    void emit(const Node& n);
    static int width(const Node& n);
    static bool can_be_empty(const Node& n);

    std::vector<Inst> code_;
    std::vector<Class> classes_;
    std::vector<std::pair<std::string, int>> names_;
    int groups_ = 1;
    int slots_ = 0;
    bool ignore_case_ = false;
};

}  // namespace vi
