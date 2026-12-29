// The calculator and the snake of the panel's phone mode.
#include <cstdio>
#include <set>

#include "ui_lcd/phone_logic.h"

using phone::Calculator;
using phone::Snake;

static int g_failed = 0;
static void calc(const char* keys, const char* wanted) {
    Calculator c;
    for (const char* k = keys; *k; ++k) c.press(*k);
    if (c.text() != wanted) ++g_failed, std::printf("FAILED %s -> %s, not %s\n", keys, c.text().c_str(), wanted);
}
#define CHECK(ok) \
    if (!(ok)) ++g_failed, std::printf("FAILED line %d: %s\n", __LINE__, #ok)

int main() {
    calc("", "0");
    calc("007", "7");
    calc("1.5.2", "1.52");
    calc(".5", "0.5");
    calc("12+3=", "15");
    calc("2+3*4=", "20");
    calc("2+*3=", "6");
    calc("5+==", "15");
    calc("10-3==", "4");
    calc("0.1+0.2=", "0.3");
    calc("0.3-0.1-0.2=", "0");
    calc("200+10%=", "220");
    calc("50%", "0.5");
    calc("8/0=", "Không tính được");
    calc("8/0=+3", "3");
    calc("8/0=C", "0");
    calc("8/0=<", "Không tính được");
    calc("123<<", "1");
    calc("1<<", "0");
    calc("5s+8=", "3");
    calc("5s<", "0");
    calc("s5", "5");
    calc("3+4=5", "5");
    calc("12345678901234567", "1234567890123");
    calc("9999999999*9999999999=", "9.999999998e+19");
    calc("1/3=*3=", "0.9999999999");

    Snake s(7);
    CHECK(s.length() == 4 && s.at(3) % Snake::W == 7);
    s.turn(Snake::Left);  // it cannot turn back
    for (int i = 0; i < Snake::W; ++i) CHECK(s.step() || s.score());
    CHECK(s.at(s.length() - 1) / Snake::W == Snake::H / 2);  // round the edge, on the same row

    // A player that always heads for the food: the snake stays in one piece, and the food is never inside it.
    int best = 0;
    for (uint32_t seed = 1; seed < 40; ++seed) {
        Snake g(seed * 7919);
        for (int i = 0; i < 20000; ++i) {
            const int head = g.at(g.length() - 1), hx = head % Snake::W, hy = head / Snake::W;
            const int fx = g.food() % Snake::W, fy = g.food() / Snake::W;
            if (hx != fx) g.turn(fx > hx ? Snake::Right : Snake::Left);
            else if (hy != fy) g.turn(fy > hy ? Snake::Down : Snake::Up);
            const int before = g.length();
            if (!g.step()) break;
            CHECK(g.length() - before == 0 || g.length() - before == 1);
            std::set<int> cells;
            for (int k = 0; k < g.length(); ++k) {
                cells.insert(g.at(k));
                if (k) {
                    const int a = g.at(k - 1), b = g.at(k);
                    const int dx = (a % Snake::W - b % Snake::W + Snake::W) % Snake::W, dy = (a / Snake::W - b / Snake::W + Snake::H) % Snake::H;
                    CHECK((dx == 0 && (dy == 1 || dy == Snake::H - 1)) || (dy == 0 && (dx == 1 || dx == Snake::W - 1)));
                }
            }
            CHECK(static_cast<int>(cells.size()) == g.length() && !cells.count(g.food()));
            CHECK(g.length() == 4 + g.score() && g.delay_ms() >= 80);
        }
        best = std::max(best, g.score());
    }
    CHECK(best > 15);
    std::printf(g_failed ? "FAILED\n" : "ok, best score %d\n", best);
    return g_failed ? 1 : 0;
}
