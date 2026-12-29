#include "screen_eyes.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "ambient_audio_observer.h"
#include "board_hal.h"
#include "esp_random.h"
#include "ui_kit.h"

// The face of the assistant: two eyes drawn from rectangles, arcs and triangles. The colors, sizes and switches are those
// of the settings page, whose sizes are meant for the panel (480x480) and are scaled here.
namespace {

using namespace kit;

constexpr int FACE_X = 34, FACE_Y = 24, FACE_W = 252, FACE_H = 142;  // the only part that is redrawn for a movement
constexpr int EYES_Y = 88, MOUTH_Y = 149;
constexpr int TEXT_Y = 170, LINE_H = 21, KEYS_Y = 217;
constexpr float SCALE = 0.56f;
constexpr int64_t TALK_HOLD_MS = 400, DOUBLE_TAP_MS = 350;
constexpr int BARS = 9;

enum Style : uint8_t { VECTOR = 0, KAWAII = 1, NEON = 2, MINIMAL = 3, MECHA = 4 };  // more on the panel, drawn like VECTOR here

lv_obj_t* s_root = nullptr;
lv_obj_t* s_face = nullptr;
lv_obj_t* s_lbl_clock = nullptr;
lv_obj_t* s_lbl_status = nullptr;
lv_obj_t* s_lbl_text = nullptr;
lv_obj_t* s_keys[3] = {};
lv_obj_t* s_dots = nullptr;
AmbientEdge s_edge;

EyesConfig s_cfg = {};
EyesAmbientConfig s_ambient = {};
uint32_t s_back = BACK;

XiaozhiState s_state = XiaozhiState::Idle;
char s_status[64] = "";     // Wi-Fi, NUC, AI, battery
char s_tool[96] = "";
int64_t s_tool_until = 0;
bool s_tool_active = false;
int64_t s_text_until = 0;   // a message shown while idle; 0 = none
char s_question[160] = "";  // what was understood, repeated at the start of the answer
int64_t s_speaking_since = 0;
bool s_heard = false;       // someone is speaking right now

// ---- Mood ----
enum class Why : uint8_t { None, Idle, Sound, Asked };  // the higher ones win
XiaozhiEmotion s_mood = XiaozhiEmotion::Neutral;
Why s_why = Why::None;
int64_t s_mood_until = 0;   // 0 = stays
int64_t s_pinned_until = 0; // chosen by the user: the AI must not change it
int64_t s_next_idle_mood = 0;
int64_t s_quiet_until[3] = {};  // per kind of sound, so that the face is not always startled

void set_mood(XiaozhiEmotion mood, Why why, int64_t ms) {
    s_mood = mood;
    s_why = mood == XiaozhiEmotion::Neutral ? Why::None : why;
    s_mood_until = ms ? now_ms() + ms : 0;
}

uint32_t between(uint32_t low, uint32_t high) { return low + esp_random() % (high - low + 1); }

void react_to_sound(int64_t t) {
    AmbientAudioSnapshot heard = {};
    ambient_audio_get_snapshot(&heard);
    const auto is = [&](AmbientAudioFlag flag) { return (heard.event_flags & flag) != 0; };
    if (s_why == Why::Sound && s_mood == XiaozhiEmotion::Sleepy && !is(kAmbientFlagLongSilence)) set_mood(XiaozhiEmotion::Neutral, Why::None, 0);
    if (is(kAmbientFlagSpike) && t >= s_quiet_until[0]) {
        set_mood(XiaozhiEmotion::Surprised, Why::Sound, 1800);
        s_quiet_until[0] = t + 4000;
    } else if (s_why == Why::Sound) {
        return;
    } else if (is(kAmbientFlagLoudNoise) && t >= s_quiet_until[1]) {
        set_mood(esp_random() & 1 ? XiaozhiEmotion::Angry : XiaozhiEmotion::Confused, Why::Sound, 2500);
        s_quiet_until[1] = t + 12000;
    } else if (is(kAmbientFlagMusicBeat)) {
        set_mood(esp_random() & 1 ? XiaozhiEmotion::Laughing : XiaozhiEmotion::Happy, Why::Sound, 2000);
    } else if (is(kAmbientFlagSpeechChatter) && t >= s_quiet_until[2]) {
        set_mood(XiaozhiEmotion::Thinking, Why::Sound, 2500);
        s_quiet_until[2] = t + 7000;
    } else if (is(kAmbientFlagLongSilence)) {
        set_mood(XiaozhiEmotion::Sleepy, Why::Sound, 0);
    }
}

void idle_mood(int64_t t) {
    if (t < s_next_idle_mood) return;
    const bool first = s_next_idle_mood == 0;
    s_next_idle_mood = t + between(6000, 12000);
    if (first) return;
    const uint32_t r = between(0, 99);
    if (r < 45) set_mood(XiaozhiEmotion::Neutral, Why::None, 0);
    else if (r < 60) set_mood(XiaozhiEmotion::Cool, Why::Idle, between(4200, 6200));
    else if (r < 72) set_mood(XiaozhiEmotion::Winking, Why::Idle, between(1800, 2600));
    else if (r < 82) set_mood(XiaozhiEmotion::Thinking, Why::Idle, between(3800, 5600));
    else if (r < 92) set_mood(esp_random() & 1 ? XiaozhiEmotion::Happy : XiaozhiEmotion::Laughing, Why::Idle, between(3200, 4800));
    else set_mood(XiaozhiEmotion::Loving, Why::Idle, between(3400, 5000));
}

void update_mood(int64_t t) {
    if (s_mood_until && t >= s_mood_until) set_mood(XiaozhiEmotion::Neutral, Why::None, 0);
    const bool alone = s_state == XiaozhiState::Idle && !ui_lcd_get_focus_state(nullptr);
    ambient_audio_set_suppressed(!alone || !s_ambient.ambient_audio_enabled);
    if (!alone) {
        if (s_why == Why::Idle || s_why == Why::Sound) set_mood(XiaozhiEmotion::Neutral, Why::None, 0);
        return;
    }
    if (s_why == Why::Asked) return;
    if (s_ambient.ambient_audio_enabled) react_to_sound(t);
    if (s_ambient.mood_cycle_enabled && s_why != Why::Sound) idle_mood(t);
}

// ---- Drawing ----
struct Frame {  // everything the picture depends on: the same frame is not drawn twice
    XiaozhiEmotion mood;
    uint32_t color;
    int16_t w, h, gap, radius, dx, dy;
    int16_t bounce;
    uint8_t mouth[BARS];  // half heights; [0] == 0: no bars
    bool blink;
    bool operator!=(const Frame& o) const {
        return mood != o.mood || color != o.color || w != o.w || h != o.h || gap != o.gap || radius != o.radius || dx != o.dx ||
               dy != o.dy || bounce != o.bounce || blink != o.blink || std::memcmp(mouth, o.mouth, sizeof(mouth)) != 0;
    }
};
Frame s_frame = {};

struct Pen {
    lv_draw_ctx_t* ctx;
    void rect(int x, int y, int w, int h, uint32_t color, int radius, lv_opa_t opa = LV_OPA_COVER) const {
        if (w <= 0 || h <= 0) return;
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.bg_color = lv_color_hex(color);
        d.bg_opa = opa;
        d.radius = static_cast<lv_coord_t>(radius);
        const lv_area_t area = {static_cast<lv_coord_t>(x), static_cast<lv_coord_t>(y), static_cast<lv_coord_t>(x + w - 1), static_cast<lv_coord_t>(y + h - 1)};
        lv_draw_rect(ctx, &d, &area);
    }
    void frame(int x, int y, int w, int h, uint32_t color, int radius, int width) const {
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.bg_opa = LV_OPA_TRANSP;
        d.border_color = lv_color_hex(color);
        d.border_width = static_cast<lv_coord_t>(width);
        d.border_opa = LV_OPA_COVER;
        d.radius = static_cast<lv_coord_t>(radius);
        const lv_area_t area = {static_cast<lv_coord_t>(x), static_cast<lv_coord_t>(y), static_cast<lv_coord_t>(x + w - 1), static_cast<lv_coord_t>(y + h - 1)};
        lv_draw_rect(ctx, &d, &area);
    }
    void arc(int x, int y, int radius, int from, int to, int width, uint32_t color) const {
        lv_draw_arc_dsc_t d;
        lv_draw_arc_dsc_init(&d);
        d.color = lv_color_hex(color);
        d.width = static_cast<lv_coord_t>(width);
        d.rounded = 1;
        const lv_point_t middle = {static_cast<lv_coord_t>(x), static_cast<lv_coord_t>(y)};
        lv_draw_arc(ctx, &d, &middle, static_cast<uint16_t>(radius), static_cast<uint16_t>(from), static_cast<uint16_t>(to));
    }
    void line(int x1, int y1, int x2, int y2, int width, uint32_t color) const {
        lv_draw_line_dsc_t d;
        lv_draw_line_dsc_init(&d);
        d.color = lv_color_hex(color);
        d.width = static_cast<lv_coord_t>(width);
        d.round_start = d.round_end = 1;
        const lv_point_t a = {static_cast<lv_coord_t>(x1), static_cast<lv_coord_t>(y1)}, b = {static_cast<lv_coord_t>(x2), static_cast<lv_coord_t>(y2)};
        lv_draw_line(ctx, &d, &a, &b);
    }
    void triangle(int x1, int y1, int x2, int y2, int x3, int y3, uint32_t color) const {
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.bg_color = lv_color_hex(color);
        const lv_point_t p[] = {{static_cast<lv_coord_t>(x1), static_cast<lv_coord_t>(y1)},
                                {static_cast<lv_coord_t>(x2), static_cast<lv_coord_t>(y2)},
                                {static_cast<lv_coord_t>(x3), static_cast<lv_coord_t>(y3)}};
        lv_draw_triangle(ctx, &d, p);
    }
    void text(int x, int y, const lv_font_t* font, uint32_t color, const char* what) const {
        lv_draw_label_dsc_t d;
        lv_draw_label_dsc_init(&d);
        d.font = font;
        d.color = lv_color_hex(color);
        const lv_area_t area = {static_cast<lv_coord_t>(x), static_cast<lv_coord_t>(y), static_cast<lv_coord_t>(x + 60), static_cast<lv_coord_t>(y + 40)};
        lv_draw_label(ctx, &d, &area, what, nullptr);
    }
};

uint32_t mix(uint32_t a, uint32_t b, int part_of_b) {  // 0..255
    uint32_t out = 0;
    for (int shift = 0; shift <= 16; shift += 8) {
        const int x = (a >> shift) & 0xFF, y = (b >> shift) & 0xFF;
        out |= static_cast<uint32_t>(x + (y - x) * part_of_b / 255) << shift;
    }
    return out;
}
bool is_light(uint32_t color) { return ((color >> 16 & 0xFF) * 299 + (color >> 8 & 0xFF) * 587 + (color & 0xFF) * 114) / 1000 > 140; }

// One open eye with its middle at x, y
void open_eye(const Pen& pen, int x, int y, int w, int h, int radius, uint32_t color) {
    const int left = x - w / 2, top = y - h / 2;
    radius = std::min({radius, w / 2, h / 2});
    if (s_cfg.glow_level > 15 && h > 20) {  // instead of a real glow, which is slow to draw
        pen.rect(left - 5, top - 5, w + 10, h + 10, mix(s_back, color, 20 + s_cfg.glow_level * 60 / 100), radius + 5);
    }
    if (s_cfg.style == NEON) {
        pen.rect(left, top, w, h, mix(s_back, color, 50), radius);
        pen.frame(left, top, w, h, color, radius, 5);
        if (h > 40) pen.rect(x - 7 + s_frame.dx / 2, y - 7 + s_frame.dy / 2, 14, 14, color, 7);
        return;
    }
    pen.rect(left, top, w, h, color, radius);
    if (h < 34 || s_cfg.style == MINIMAL) return;
    if (s_cfg.style == MECHA) {
        for (int i = 1; i < 5; ++i) pen.rect(left, top + h * i / 5, w, 2, s_back, 0);
        return;
    }
    if (s_cfg.style == KAWAII) {
        const int size = w * 6 / 10;
        pen.rect(x - size / 2 + s_frame.dx / 2, y - size / 2 + s_frame.dy / 2, size, std::min(size, h - 12), 0x0F172A, size / 2);
    }
    pen.rect(x - w / 4 + s_frame.dx / 3, top + h / 7, w / 4, w / 4, 0xFFFFFF, w / 8);  // the light in the eye
    pen.rect(x + w / 8 + s_frame.dx / 3, top + h * 6 / 10, w / 9, w / 9, mix(color, 0xFFFFFF, 190), w / 18);
}

void closed_eye(const Pen& pen, int x, int y, int w, uint32_t color) { pen.rect(x - w / 2, y - 4, w, 8, color, 4); }

void smiling_eye(const Pen& pen, int x, int y, int w, uint32_t color) { pen.arc(x, y + w / 4, w / 2, 195, 345, std::max(8, w / 6), color); }

void heart(const Pen& pen, int x, int y, int size, uint32_t color) {
    const int r = size * 29 / 100;
    pen.rect(x - 2 * r + 1, y - r - r / 2, 2 * r, 2 * r, color, r);
    pen.rect(x - 1, y - r - r / 2, 2 * r, 2 * r, color, r);
    pen.rect(x - r / 2, y - r / 2, r, r, color, 0);  // where the circles meet the triangle
    pen.triangle(x - 2 * r + r / 4, y + r / 5, x + 2 * r - r / 4, y + r / 5, x, y + r * 2, color);
    pen.rect(x - r - r / 3, y - r, r / 2, r / 2, 0xFFFFFF, r / 4, LV_OPA_80);
}

void draw_face(lv_event_t* e) {
    const Pen pen = {lv_event_get_draw_ctx(e)};
    const Frame& f = s_frame;
    const uint32_t color = f.color;
    const int reach = (f.w + f.gap) / 2;
    const int y = EYES_Y + f.dy + f.bounce;
    for (const int side : {-1, 1}) {
        const int x = UI_LCD_W / 2 + side * reach + f.dx;
        const int left = x - f.w / 2, right = x + f.w / 2;
        if (f.blink) {
            closed_eye(pen, x, y, f.w, color);
            continue;
        }
        switch (f.mood) {
            case XiaozhiEmotion::Happy:
            case XiaozhiEmotion::Laughing:
                smiling_eye(pen, x, y, f.w, color);
                break;
            case XiaozhiEmotion::Loving:
                heart(pen, x, y, f.w, 0xF43F5E);
                break;
            case XiaozhiEmotion::Winking:
                if (side > 0) smiling_eye(pen, x, y, f.w, color);
                else open_eye(pen, x, y, f.w, f.h, f.radius, color);
                break;
            case XiaozhiEmotion::Surprised:
                open_eye(pen, x, y - 2, f.w * 11 / 10, std::min(118, f.h * 12 / 10), f.w, color);
                break;
            case XiaozhiEmotion::Thinking:
                open_eye(pen, x, y - 8, f.w, side < 0 ? f.h * 9 / 10 : f.h * 6 / 10, f.radius, color);
                break;
            case XiaozhiEmotion::Sad:
                open_eye(pen, x, y + 6, f.w, f.h * 8 / 10, f.radius, color);
                pen.triangle(left - 8, y - f.h / 2 - 6, right + 8, y - f.h / 2 - 6, side < 0 ? left - 8 : right + 8, y + f.h / 10, s_back);
                if (side > 0) pen.rect(right - 12, y + f.h / 2, 9, 14, 0x38BDF8, 4);
                break;
            case XiaozhiEmotion::Angry:
                open_eye(pen, x, y + 4, f.w, f.h * 8 / 10, f.radius, color);
                pen.triangle(left - 8, y - f.h / 2 - 6, right + 8, y - f.h / 2 - 6, side < 0 ? right + 8 : left - 8, y + f.h / 10, s_back);
                break;
            case XiaozhiEmotion::Sleepy:
                pen.rect(x - f.w / 2, y + 4, f.w, 12, color, 6);
                break;
            case XiaozhiEmotion::Confused:
                open_eye(pen, x, y, f.w * (side < 0 ? 11 : 8) / 10, f.h * (side < 0 ? 10 : 6) / 10, f.radius, color);
                break;
            case XiaozhiEmotion::Cool:
                pen.rect(x - f.w / 2 - 6, y - 24, f.w + 12, 52, is_light(s_back) ? 0x0F172A : 0x1E293B, 16);
                pen.frame(x - f.w / 2 - 6, y - 24, f.w + 12, 52, color, 16, 4);
                pen.line(x - 16, y + 12, x - 2, y - 12, 5, mix(0x1E293B, 0xFFFFFF, 120));
                break;
            default:
                open_eye(pen, x, y, f.w, f.h, f.radius, color);
                break;
        }
    }
    if (f.mood == XiaozhiEmotion::Cool && !f.blink) pen.rect(UI_LCD_W / 2 - f.gap / 2 + f.dx, y - 16, f.gap, 6, color, 0);
    if (f.mood == XiaozhiEmotion::Sleepy && f.bounce == 0) pen.text(248, 34, &kit_font_22, mix(s_back, color, 170), "z z");
    if (f.mood == XiaozhiEmotion::Confused) pen.text(256, 36, &kit_font_22, mix(s_back, color, 200), "?");

    if (f.mouth[0]) {
        const int step = 13, x = UI_LCD_W / 2 - (BARS - 1) * step / 2;
        for (int i = 0; i < BARS; ++i) pen.rect(x + i * step - 4, MOUTH_Y - f.mouth[i], 8, 2 * f.mouth[i], color, 4);
        return;
    }
    const int x = UI_LCD_W / 2 + f.dx;
    switch (f.mood) {
        case XiaozhiEmotion::Laughing: pen.arc(x, MOUTH_Y - 8, 14, 0, 180, 8, color); break;
        case XiaozhiEmotion::Happy:
        case XiaozhiEmotion::Loving:
        case XiaozhiEmotion::Winking:
        case XiaozhiEmotion::Cool: pen.arc(x, MOUTH_Y - 14, 18, 40, 140, 5, color); break;
        case XiaozhiEmotion::Sad:
        case XiaozhiEmotion::Angry: pen.arc(x, MOUTH_Y + 14, 18, 230, 310, 5, color); break;
        case XiaozhiEmotion::Surprised: pen.frame(x - 8, MOUTH_Y - 6, 16, 18, color, 8, 4); break;
        default: break;
    }
}

uint32_t state_color() {
    switch (s_state) {
        case XiaozhiState::Connecting: return AMBER;
        case XiaozhiState::Listening:
        case XiaozhiState::FollowUp:   return s_cfg.listen_color;
        case XiaozhiState::Thinking:   return s_cfg.think_color;
        case XiaozhiState::Speaking:   return s_cfg.speak_color;
        case XiaozhiState::Error:      return 0xEF4444;
        default:                       return ui_lcd_is_night_mode() ? mix(BACK, s_cfg.idle_color, 130) : s_cfg.idle_color;
    }
}

float s_gaze_x = 0, s_gaze_y = 0, s_aim_x = 0, s_aim_y = 0;
int64_t s_next_look = 0, s_next_blink = 0;
bool s_touched = false;
float s_level = 0, s_phase = 0;

void update_face(int64_t t) {
    Frame f = {};
    f.color = state_color();
    f.w = static_cast<int16_t>(std::clamp(s_cfg.eye_w * SCALE, 38.0f, 96.0f));
    f.h = static_cast<int16_t>(std::clamp(s_cfg.eye_h * SCALE, 38.0f, 104.0f));
    f.radius = static_cast<int16_t>(s_cfg.style == MECHA ? 6 : s_cfg.eye_radius * SCALE);
    f.gap = static_cast<int16_t>(std::clamp(s_cfg.eye_gap * SCALE, 14.0f, 60.0f));
    f.mood = s_mood;
    if (f.mood == XiaozhiEmotion::Neutral && s_state == XiaozhiState::Thinking) f.mood = XiaozhiEmotion::Thinking;
    if (f.mood == XiaozhiEmotion::Neutral && s_state == XiaozhiState::Error) f.mood = XiaozhiEmotion::Sad;
    if (f.mood == XiaozhiEmotion::Neutral && ui_lcd_get_focus_state(nullptr) && s_state == XiaozhiState::Idle) f.h = static_cast<int16_t>(f.h * 6 / 10);

    if (s_cfg.gaze_enabled) {
        if (!s_touched && t >= s_next_look) {
            s_next_look = t + between(1800, 5200);
            const bool ahead = s_state != XiaozhiState::Idle || between(0, 2) == 0;
            s_aim_x = ahead ? 0 : static_cast<float>(between(0, 24)) - 12;
            s_aim_y = ahead ? 0 : static_cast<float>(between(0, 12)) - 6;
        }
    } else {
        s_aim_x = s_aim_y = 0;
    }
    const float x = f.mood == XiaozhiEmotion::Thinking ? 8 : s_aim_x;
    s_gaze_x += (x - s_gaze_x) * 0.3f;
    s_gaze_y += (s_aim_y - s_gaze_y) * 0.3f;
    f.dx = static_cast<int16_t>(std::lround(s_gaze_x));
    f.dy = static_cast<int16_t>(std::lround(s_gaze_y));

    if (s_cfg.blink_enabled) {
        if (t >= s_next_blink + 130) s_next_blink = t + between(2200, 6000);
        f.blink = t >= s_next_blink && f.mood != XiaozhiEmotion::Sleepy && f.mood != XiaozhiEmotion::Cool;
    }
    if (f.mood == XiaozhiEmotion::Laughing) f.bounce = static_cast<int16_t>((t / 140) % 2 ? -4 : 2);
    if (f.mood == XiaozhiEmotion::Sleepy) f.bounce = static_cast<int16_t>((t / 1200) % 2 ? 0 : 2);

    // Voice: the bars follow the microphone or the speaker.
    const bool listening = s_state == XiaozhiState::Listening || s_state == XiaozhiState::FollowUp;
    float level = 0;
    if (listening) {
        AmbientAudioSnapshot heard = {};
        ambient_audio_get_snapshot(&heard);
        level = heard.rms_norm;
        s_heard = heard.vad_speech;
    } else if (s_state == XiaozhiState::Speaking) {
        level = board_audio_get_playback_level() * 1.6f;
    }
    s_level += (std::min(level, 100.0f) - s_level) * (level > s_level ? 0.6f : 0.3f);
    if (s_cfg.show_voice_fx && (listening || s_state == XiaozhiState::Speaking)) {
        s_phase += 0.6f;
        for (int i = 0; i < BARS; ++i) {
            const float side = std::fabs(i - BARS / 2) / (BARS / 2 + 1.0f);
            const float wobble = 0.65f + 0.35f * std::sin(s_phase + i * 1.9f);
            f.mouth[i] = static_cast<uint8_t>(3 + s_level * 0.12f * (1 - side * side) * wobble);
        }
    }
    if (f != s_frame) {
        s_frame = f;
        lv_obj_invalidate(s_face);
    }
}

// ---- Texts ----
bool is_active(XiaozhiState s) { return s != XiaozhiState::Idle; }

const char* tool_text(const char* tool) {
    static constexpr const char* TEXTS[][2] = {
        {"lab.get_weather", LV_SYMBOL_REFRESH " Đang xem thời tiết..."},
        {"lab.unlock_door", LV_SYMBOL_OK " Đang mở khóa cửa lab..."},
        {"lab.lock_door", LV_SYMBOL_WARNING " Đang khóa cửa lab..."},
        {"lab.set_door_latch", LV_SYMBOL_OK " Đang chỉnh chế độ giữ mở cửa..."},
        {"lab.get_door_schedule", LV_SYMBOL_LIST " Đang xem lịch mở cửa..."},
        {"lab.get_system_status", LV_SYMBOL_SETTINGS " Đang kiểm tra trạng thái lab..."},
        {"lab.get_recent_logs", LV_SYMBOL_LIST " Đang xem nhật ký ra vào..."},
        {"lab.ring_doorbell", LV_SYMBOL_BELL " Đang bấm chuông gọi trong lab..."},
        {"lab.list_devices", LV_SYMBOL_LIST " Đang xem các thiết bị..."},
        {"lab.control_device", LV_SYMBOL_WIFI " Đang điều khiển thiết bị..."},
        {"lab.get_news", LV_SYMBOL_LIST " Đang đọc tin tức..."},
        {"panel.set_audio_display", LV_SYMBOL_VOLUME_MAX " Đang chỉnh loa, độ sáng..."},
        {"panel.adjust_audio_display", LV_SYMBOL_VOLUME_MAX " Đang chỉnh loa, độ sáng..."},
        {"panel.switch_screen", LV_SYMBOL_EYE_OPEN " Đang chuyển màn hình..."},
        {"panel.set_focus_mode", LV_SYMBOL_MUTE " Đang chỉnh chế độ Họp..."},
        {"panel.set_eyes_expression", LV_SYMBOL_EYE_OPEN " Đang đổi biểu cảm..."},
    };
    if (!tool || !tool[0]) return LV_SYMBOL_SETTINGS " Đang xử lý...";
    for (const auto& t : TEXTS) {
        if (std::strcmp(tool, t[0]) == 0) return t[1];
    }
    if (std::strstr(tool, "reminder")) return LV_SYMBOL_BELL " Đang xem lời nhắc...";
    if (std::strstr(tool, "music") || std::strstr(tool, "song") || std::strstr(tool, "playing")) return LV_SYMBOL_AUDIO " Đang chỉnh nhạc...";
    return LV_SYMBOL_SETTINGS " Đang chạy công cụ...";
}

void idle_text(char* out, size_t len) {
    XiaozhiDeviceInfo info = {};
    xiaozhi_get_device_info(&info);
    if (!info.connected && info.activation_code[0]) {
        std::snprintf(out, len, "Mã kích hoạt: %s\nMAC: %s", info.activation_code, info.device_mac);
    } else if (ui_lcd_get_focus_state(nullptr)) {
        std::snprintf(out, len, "Chế độ Họp • Giữ tay để nói");
    } else if (xiaozhi_is_hands_free_live()) {
        std::snprintf(out, len, xiaozhi_get_name_required() ? "Gọi \"Trung ơi\" rồi nói" : "Cứ nói • Mình đang nghe nè");
    } else if (!xiaozhi_is_wake_word_active()) {
        std::snprintf(out, len, "Chạm màn hình để nói");
    } else {
        char name[48] = "";
        xiaozhi_get_active_wake_label(name, sizeof(name));
        std::snprintf(out, len, "Gọi \"%s\" hoặc chạm để nói", name[0] ? name : "Hi ESP");
    }
}

const char* state_text() {
    switch (s_state) {
        case XiaozhiState::Connecting: return "Đang kết nối";
        case XiaozhiState::Listening:  return xiaozhi_is_closing_turn() ? "Đang chốt câu" : s_heard ? "Đã nhận giọng" : "Đang nghe";
        case XiaozhiState::Thinking:   return s_tool_active ? "Đang thao tác" : "Đang suy nghĩ";
        case XiaozhiState::Speaking:   return "Đang trả lời";
        case XiaozhiState::FollowUp:   return "Chờ hỏi tiếp";
        case XiaozhiState::Error:      return "Mất kết nối";
        default:                       return s_status;
    }
}

// The label keeps a shortened text, so what it was asked to show is remembered here.
void set_text(const char* text) {
    static char s_shown[192] = "";
    if (std::strcmp(s_shown, text) == 0) return;
    std::snprintf(s_shown, sizeof(s_shown), "%s", text);
    lv_point_t size;
    lv_txt_get_size(&size, s_shown, &vn_font_16, 0, 0, UI_LCD_W - 16, LV_TEXT_FLAG_NONE);
    const bool two = size.y > LINE_H + 2;
    lv_obj_set_size(s_lbl_text, UI_LCD_W - 16, two ? 2 * LINE_H + 1 : LINE_H);
    lv_obj_set_y(s_lbl_text, two ? TEXT_Y : TEXT_Y + LINE_H / 2);
    lv_label_set_text(s_lbl_text, s_shown);
}

void refresh_texts(int64_t t) {
    const bool active = is_active(s_state);
    ui_set_text(s_lbl_status, state_text());
    const uint32_t quiet = is_light(s_back) ? 0x334155 : GREY;
    ui_set_text_color(s_lbl_status, active ? (is_light(s_back) ? mix(state_color(), 0, 90) : state_color()) : quiet);
    show(s_lbl_clock, s_cfg.show_top_bar || active);
    show(s_lbl_status, s_cfg.show_top_bar || active);

    static const char* const NONE[3] = {"", "", ""};
    static const char* const LISTEN[3] = {LV_SYMBOL_CLOSE " Hủy", LV_SYMBOL_OK " Gửi ngay", ""};
    static const char* const SPEAK[3] = {LV_SYMBOL_VOLUME_MID " -", LV_SYMBOL_STOP " Ngắt lời", LV_SYMBOL_VOLUME_MAX " +"};
    static const char* const BUSY[3] = {LV_SYMBOL_CLOSE " Hủy", "", ""};
    static const char* const BROKEN[3] = {LV_SYMBOL_WIFI " QR", LV_SYMBOL_REFRESH " Nối lại", ""};
    const char* const* keys = s_state == XiaozhiState::Listening  ? LISTEN
                              : s_state == XiaozhiState::FollowUp ? LISTEN
                              : s_state == XiaozhiState::Speaking ? SPEAK
                              : s_state == XiaozhiState::Error    ? BROKEN
                              : active                            ? BUSY
                                                                  : NONE;
    for (int i = 0; i < 3; ++i) {
        ui_set_text(lv_obj_get_child(s_keys[i], 0), keys[i]);
        show(s_keys[i], keys[i][0] != 0);
    }
    show(s_dots, !active);

    const bool tool = s_tool[0] && (s_tool_active || t < s_tool_until);
    if (tool) {
        set_text(s_tool);
        lv_obj_set_style_text_color(s_lbl_text, lv_color_hex(is_light(s_back) ? 0x92400E : 0xFDE68A), 0);
    } else {
        s_tool[0] = 0;
        lv_obj_set_style_text_color(s_lbl_text, lv_color_hex(is_light(s_back) ? 0x0F172A : 0xE2E8F0), 0);
    }
    show(s_lbl_text, active || tool || s_cfg.show_subtitle || s_text_until);
}

char s_text[192] = "";  // what the conversation says, behind the name of a tool

void show_conversation() {
    if (s_tool[0]) return;
    set_text(s_text);
}

// ---- Touch ----
bool s_swiped = false, s_moved = false, s_talking = false;
int64_t s_pressed_at = 0, s_tapped_at = 0;
lv_point_t s_pressed = {};
lv_timer_t* s_single_tap = nullptr;

void forget_tap() {
    if (s_single_tap) lv_timer_del(s_single_tap);
    s_single_tap = nullptr;
    s_tapped_at = 0;
}
void on_single_tap(lv_timer_t*) {
    s_single_tap = nullptr;  // it deletes itself
    s_tapped_at = 0;
    xiaozhi_toggle_chat();
}
void look_at(const lv_point_t& p) {
    if (!s_cfg.gaze_enabled) return;
    s_aim_x = std::clamp((p.x - UI_LCD_W / 2) * 0.12f, -16.0f, 16.0f);
    s_aim_y = std::clamp((p.y - EYES_Y) * 0.1f, -9.0f, 9.0f);
}
void stop_talking() {
    if (s_talking) xiaozhi_on_touch_release();
    s_talking = false;
}

void on_touch(lv_event_t* e) {
    const lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t* touch = lv_indev_get_act();
    const int64_t t = now_ms();
    if (code == LV_EVENT_PRESSED) {
        ui_lcd_note_user_touch();
        ambient_audio_notify_activity();
        if (s_why == Why::Sound) set_mood(XiaozhiEmotion::Neutral, Why::None, 0);
        s_touched = true;
        s_swiped = s_moved = s_talking = false;
        s_pressed_at = t;
        if (touch) lv_indev_get_point(touch, &s_pressed);
        look_at(s_pressed);
    } else if (code == LV_EVENT_PRESSING) {
        if (!s_touched || s_swiped || !touch) return;
        lv_point_t p;
        lv_indev_get_point(touch, &p);
        look_at(p);
        if (LV_ABS(p.x - s_pressed.x) > 14 || LV_ABS(p.y - s_pressed.y) > 14) s_moved = true;
    } else if (code == LV_EVENT_GESTURE) {
        s_swiped = true;
        s_touched = false;
        forget_tap();
        stop_talking();
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        const bool tapped = s_touched && !s_swiped && !s_moved && !s_talking && t - s_pressed_at < TALK_HOLD_MS;
        s_touched = false;
        s_next_look = t + 600;
        s_aim_x = s_aim_y = 0;
        stop_talking();
        if (!tapped) return;
        const bool on_eyes = s_pressed.y < FACE_Y + FACE_H;
        if (s_state != XiaozhiState::Idle || !on_eyes) {
            forget_tap();
            xiaozhi_toggle_chat();
        } else if (s_tapped_at && t - s_tapped_at <= DOUBLE_TAP_MS) {  // a poke in the eye
            forget_tap();
            static constexpr XiaozhiEmotion PLAY[] = {XiaozhiEmotion::Laughing, XiaozhiEmotion::Loving, XiaozhiEmotion::Surprised, XiaozhiEmotion::Winking, XiaozhiEmotion::Cool};
            set_mood(PLAY[esp_random() % 5], Why::Asked, 2600);
        } else {
            forget_tap();
            s_tapped_at = t;
            s_single_tap = lv_timer_create(on_single_tap, DOUBLE_TAP_MS + 20, nullptr);
            lv_timer_set_repeat_count(s_single_tap, 1);
        }
    }
}

void change_volume(int by) {
    uint8_t volume = 0;
    ui_lcd_get_display_audio(nullptr, &volume);
    volume = static_cast<uint8_t>(std::clamp(volume + by, 5, 100));
    board_audio_set_volume(volume);
    ui_lcd_request_save_volume(volume);
}

void on_key(lv_event_t* e) {
    ui_lcd_note_user_touch();
    screen_eyes_take_button(static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e))));
}

void on_status(lv_event_t*) {
    ui_lcd_note_user_touch();
    if (!is_active(s_state)) ui_lcd_trigger_context_qr();
}

void on_timer(lv_timer_t* timer) {
    const int64_t t = now_ms();
    if (lv_scr_act() != s_root) {
        s_touched = false;
        return;
    }
    if (s_touched && !s_swiped && !s_moved && !s_talking && t - s_pressed_at >= TALK_HOLD_MS) {
        forget_tap();
        s_talking = true;
        xiaozhi_on_touch_press();
    }
    update_mood(t);
    if (ui_lcd_is_covered()) return;
    if (s_state == XiaozhiState::Speaking && s_question[0] && t - s_speaking_since > 3500) s_question[0] = 0;
    update_face(t);
    static uint32_t s_turn = 0;
    if (++s_turn % 4) return;
    refresh_texts(t);
    show_conversation();
    bool edge = false;
    uint32_t color = 0;
    lv_opa_t opa = LV_OPA_COVER;
    ui_lcd_compute_ambient_edge(s_state, s_cfg.listen_color, s_cfg.think_color, &edge, &color, &opa);
    s_edge.apply(edge, color, opa);
}

}  // namespace

lv_obj_t* screen_eyes_create(void) {
    door_get_default_eyes_config(&s_cfg);
    s_root = screen(BACK);
    navigate_by_swipes(s_root);
    lv_obj_add_event_cb(s_root, on_touch, LV_EVENT_ALL, nullptr);

    s_face = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_face);
    lv_obj_set_pos(s_face, FACE_X, FACE_Y);
    lv_obj_set_size(s_face, FACE_W, FACE_H);
    lv_obj_clear_flag(s_face, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_face, draw_face, LV_EVENT_DRAW_MAIN, nullptr);

    s_lbl_clock = label(s_root, &vn_font_16, GREY, "--:--");
    lv_obj_set_pos(s_lbl_clock, 8, 3);
    s_lbl_status = label(s_root, &vn_font_16, GREY, "");
    lv_obj_align(s_lbl_status, LV_ALIGN_TOP_RIGHT, -8, 3);
    lv_obj_add_flag(s_lbl_status, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(s_lbl_status, 8);
    lv_obj_add_event_cb(s_lbl_status, on_status, LV_EVENT_CLICKED, nullptr);

    s_lbl_text = label_in(s_root, 8, TEXT_Y, UI_LCD_W - 16, 2 * LINE_H + 1, &vn_font_16, 0xE2E8F0);
    for (int i = 0; i < 3; ++i) {  // each above its circle
        s_keys[i] = button(s_root, i * 107 + 2, KEYS_Y, 102, 23, CARD, &vn_font_16, "", on_key, reinterpret_cast<void*>(static_cast<intptr_t>(i)), 8);
        lv_obj_set_ext_click_area(s_keys[i], 4);
        lv_obj_add_flag(s_keys[i], LV_OBJ_FLAG_HIDDEN);
    }
    s_dots = ui_make_page_dots(s_root, 0, 0x34D399, 0x475569);
    s_edge.create(s_root);
    lv_timer_create(on_timer, 50, nullptr);
    ui_buttons_start();
    return s_root;
}

const lv_img_dsc_t* screen_eyes_stage_backdrop(void) { return nullptr; }

bool screen_eyes_take_button(int which) {
    if (lv_scr_act() != s_root || !is_active(s_state)) return false;
    if (which == 1) {
        if (s_state == XiaozhiState::Error) xiaozhi_trigger_reconnect();
        else if (s_state != XiaozhiState::Connecting) xiaozhi_toggle_chat();
    } else if (s_state == XiaozhiState::Speaking) {
        change_volume(which == 0 ? -10 : 10);
    } else if (which == 0) {
        if (s_state == XiaozhiState::Error) ui_lcd_trigger_context_qr();
        else xiaozhi_cancel_turn();
    }
    return true;
}

void screen_eyes_set_state(XiaozhiState state, const char* subtitle) {
    if (!s_root) return;
    const XiaozhiState before = s_state;
    s_state = state;
    const int64_t t = now_ms();
    if (state == XiaozhiState::Speaking && before != state) s_speaking_since = t;
    const bool ordinary = !subtitle || !subtitle[0] || std::strncmp(subtitle, "Sẵn sàng", std::strlen("Sẵn sàng")) == 0;
    if (!ordinary) {
        std::snprintf(s_text, sizeof(s_text), "%s", subtitle);
        s_text_until = state == XiaozhiState::Idle ? t + 6000 : 0;
    } else {
        s_text_until = 0;
        switch (state) {
            case XiaozhiState::Connecting: std::snprintf(s_text, sizeof(s_text), "Đang kết nối trợ lý AI..."); break;
            case XiaozhiState::Listening:  std::snprintf(s_text, sizeof(s_text), "Mình đang nghe bạn nói..."); break;
            case XiaozhiState::Thinking:   std::snprintf(s_text, sizeof(s_text), "Đang suy nghĩ câu trả lời..."); break;
            case XiaozhiState::Speaking:   std::snprintf(s_text, sizeof(s_text), "%s%s", s_question[0] ? "Bạn: " : "", s_question); break;
            case XiaozhiState::FollowUp:   std::snprintf(s_text, sizeof(s_text), "Bạn có thể nói tiếp ngay bây giờ"); break;
            case XiaozhiState::Error:      std::snprintf(s_text, sizeof(s_text), "Mất kết nối trợ lý AI"); break;
            default:                       idle_text(s_text, sizeof(s_text)); break;
        }
    }
    if (state == XiaozhiState::Thinking && !ordinary) std::snprintf(s_question, sizeof(s_question), "%s", subtitle);
    if (state == XiaozhiState::Idle || state == XiaozhiState::Listening) s_question[0] = 0;
    refresh_texts(t);
    show_conversation();
}

void screen_eyes_set_tool_activity(const char* tool, bool active) {
    if (!s_root) return;
    s_tool_active = active;
    if (active) std::snprintf(s_tool, sizeof(s_tool), "%s", tool_text(tool));
    s_tool_until = now_ms() + (active ? 2400 : 1800);
    refresh_texts(now_ms());
}

void screen_eyes_set_emotion(XiaozhiEmotion emotion) {
    if (now_ms() < s_pinned_until) return;
    set_mood(emotion, Why::Asked, emotion == XiaozhiEmotion::Neutral ? 0 : 8000);
}

void screen_eyes_test_emotion(XiaozhiEmotion emotion, uint32_t duration_ms) {
    const int64_t ms = std::clamp<uint32_t>(duration_ms, 500, 30000);
    set_mood(emotion, Why::Asked, emotion == XiaozhiEmotion::Neutral ? 0 : ms);
    s_pinned_until = emotion == XiaozhiEmotion::Neutral ? 0 : now_ms() + ms;
}

void screen_eyes_apply_config(const EyesConfig* cfg) {
    if (!cfg || !s_root) return;
    s_cfg = *cfg;
    if (door_get_eyes_ambient_config(&s_ambient) != ESP_OK) door_get_default_eyes_ambient_config(&s_ambient);
    ambient_audio_set_sensitivity(s_ambient.ambient_sensitivity);
    // From style 5 on the panel paints a picture behind the face. Its color is of no use without the picture.
    s_back = s_cfg.style > MECHA ? BACK : s_cfg.bg_color;
    lv_obj_set_style_bg_color(s_root, lv_color_hex(s_back), 0);
    lv_obj_set_style_text_color(s_lbl_clock, lv_color_hex(is_light(s_back) ? 0x334155 : GREY), 0);
    for (lv_obj_t* key : s_keys) lv_obj_set_style_bg_color(key, lv_color_hex(is_light(s_back) ? 0x475569 : CARD), 0);
    refresh_texts(now_ms());
    lv_obj_invalidate(s_face);
}

void screen_eyes_update_status(const DoorStatus* status, const BatteryStatus* battery) {
    if (!s_root) return;
    if (status) {
        const char* time = std::strchr(status->rtc_iso, 'T');
        char text[8] = "--:--";
        if (time && std::strlen(time + 1) >= 5) std::snprintf(text, sizeof(text), "%.5s", time + 1);
        ui_set_text(s_lbl_clock, text);
        static char s_battery[16] = "";
        if (battery) battery_text(s_battery, sizeof(s_battery), battery);
        const XiaozhiLink link = xiaozhi_get_link();
        std::snprintf(s_status, sizeof(s_status), "%s  %s  AI%s  %s",
                      status->sta_connected ? LV_SYMBOL_WIFI : LV_SYMBOL_WARNING " Wi-Fi",
                      status->hub_online ? "NUC" : "NUC " LV_SYMBOL_CLOSE,
                      link == XiaozhiLink::Online ? "" : link == XiaozhiLink::Connecting ? "..." : " " LV_SYMBOL_CLOSE, s_battery);
    }
    const int64_t t = now_ms();
    if (s_state == XiaozhiState::Idle && t >= s_text_until) {
        s_text_until = 0;
        idle_text(s_text, sizeof(s_text));
    }
}

void screen_eyes_on_door_event(DoorUiEvent evt, const char* actor, const char* detail) {
    if (!s_root) return;
    if (evt == DoorUiEvent::UnlockOk || evt == DoorUiEvent::FaceMatched) screen_eyes_set_emotion(XiaozhiEmotion::Happy);
    else if (evt == DoorUiEvent::DoorbellRung) screen_eyes_set_emotion(XiaozhiEmotion::Surprised);
    else screen_eyes_set_emotion(XiaozhiEmotion::Angry);
    if (s_state != XiaozhiState::Idle || !(actor || detail)) return;
    std::snprintf(s_text, sizeof(s_text), "%s: %s", actor ? actor : "", detail ? detail : "");
    s_text_until = now_ms() + 6000;
}
