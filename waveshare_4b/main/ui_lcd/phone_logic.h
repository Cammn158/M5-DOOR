#pragma once

// What the phone's calculator and snake do, without anything of the screen (tested in tests/panel_assist).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace phone {

// Like a pocket calculator: every operation is done as soon as the next one is chosen.
class Calculator {
public:
    // Keys: 0-9 . + - * / = % s (sign) < (delete one digit) C (everything)
    void press(char key) {
        if (key == 'C') {
            *this = Calculator();
        } else if (failed_) {
            if ((key < '0' || key > '9') && key != '.') return;
            *this = Calculator();
            press(key);
        } else if ((key >= '0' && key <= '9') || key == '.') {
            if (!typing_) text_ = "0";
            typing_ = true;
            if (key == '.' && text_.find('.') != std::string::npos) return;
            if (text_.size() >= 13) return;
            if (text_ == "0" && key != '.') text_.clear();
            if (text_ == "-0" && key != '.') text_ = "-";
            text_ += key;
        } else if (key == '<') {
            if (!typing_) return;
            text_.pop_back();
            if (text_.empty() || text_ == "-") text_ = "0";
        } else if (key == 's') {
            if (text_ == "0") return;
            text_ = text_[0] == '-' ? text_.substr(1) : "-" + text_;
        } else if (key == '%') {  // 200 + 10 % is 220
            const double part = value() / 100;
            show(op_ == '+' || op_ == '-' ? left_ * part : part);
            typing_ = true;
        } else if (key == '=') {
            if (op_) {
                repeat_ = op_;
                right_ = value();
                op_ = 0;
                show(calculate(left_, repeat_, right_));
            } else if (repeat_) {  // once more
                show(calculate(value(), repeat_, right_));
            }
            typing_ = false;
        } else {
            if (op_ && typing_) show(calculate(left_, op_, value()));
            left_ = failed_ ? 0 : value();
            op_ = failed_ ? 0 : key;
            typing_ = false;
        }
    }
    const std::string& text() const { return text_; }
    char operation() const { return op_; }  // chosen, waiting for the second number; 0 = none

private:
    double value() const { return std::strtod(text_.c_str(), nullptr); }
    static double calculate(double a, char op, double b) {
        return op == '+' ? a + b : op == '-' ? a - b : op == '*' ? a * b : b == 0 ? NAN : a / b;
    }
    void show(double v) {
        char out[32];
        if (std::fabs(v) < 1e-12) v = 0;  // 0.3 - 0.1 - 0.2
        std::snprintf(out, sizeof(out), "%.10g", v);
        failed_ = !std::isfinite(v);
        text_ = failed_ ? "Không tính được" : out;
    }

    std::string text_ = "0";
    double left_ = 0, right_ = 0;
    char op_ = 0, repeat_ = 0;
    bool typing_ = false, failed_ = false;
};

// The edges are open: who leaves on one side comes back on the other.
class Snake {
public:
    static constexpr int W = 24, H = 16;
    enum Dir : uint8_t { Up, Right, Down, Left };

    explicit Snake(uint32_t seed = 1) : random_(seed | 1U) {
        length_ = 4;
        for (int i = 0; i < length_; ++i) body_[i] = cell(4 + i, H / 2);
        head_ = length_ - 1;
        place_food();
    }
    void turn(Dir d) {
        const Dir last = waiting_ ? turns_[waiting_ - 1] : dir_;
        if (d == last || (d + 2) % 4 == last || waiting_ == turns_.size()) return;
        turns_[waiting_++] = d;
    }
    // One cell further. False = it has bitten itself (or there is no room left).
    bool step() {
        if (waiting_) {
            dir_ = turns_[0];
            turns_[0] = turns_[1];
            --waiting_;
        }
        int x = body_[head_] % W, y = body_[head_] / W;
        x = (x + (dir_ == Right) - (dir_ == Left) + W) % W;
        y = (y + (dir_ == Down) - (dir_ == Up) + H) % H;
        const uint16_t next = cell(x, y);
        const bool eats = next == food_;
        for (int i = eats ? 0 : 1; i < length_; ++i) {  // the tail moves away, unless it grows
            if (at(i) == next) return false;
        }
        head_ = (head_ + 1) % SIZE;
        body_[head_] = next;
        if (!eats) return true;
        ++length_;
        ++score_;
        return length_ < SIZE && (place_food(), true);
    }
    int score() const { return score_; }
    int length() const { return length_; }
    int at(int i) const { return body_[(head_ - length_ + 1 + i + SIZE) % SIZE]; }  // 0 = tail; y * W + x
    int food() const { return food_; }
    int delay_ms() const { return std::max(80, 190 - 4 * score_); }

private:
    static constexpr int SIZE = W * H;
    static uint16_t cell(int x, int y) { return static_cast<uint16_t>(y * W + x); }
    void place_food() {
        random_ ^= random_ << 13, random_ ^= random_ >> 17, random_ ^= random_ << 5;
        for (int spot = random_ % SIZE;; spot = (spot + 1) % SIZE) {
            bool free = true;
            for (int i = 0; i < length_ && free; ++i) free = at(i) != spot;
            if (free) {
                food_ = static_cast<uint16_t>(spot);
                return;
            }
        }
    }

    std::array<uint16_t, SIZE> body_{};
    std::array<Dir, 2> turns_{};
    uint32_t random_;
    int head_ = 0, length_ = 0, score_ = 0;
    size_t waiting_ = 0;
    uint16_t food_ = 0;
    Dir dir_ = Right;
};

}  // namespace phone
