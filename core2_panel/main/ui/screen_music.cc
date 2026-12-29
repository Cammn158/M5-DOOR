#include "screen_music.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "board_hal.h"
#include "ui_kit.h"

namespace {

using namespace kit;

constexpr int BARS = 15, BAR_W = 9, BAR_GAP = 7, WAVE_H = 50;
constexpr uint32_t MINT = 0x34D399, SKY = 0x38BDF8, DIM = 0x64748B;

lv_obj_t* s_root = nullptr;
lv_obj_t* s_lbl_state = nullptr;
lv_obj_t* s_wave = nullptr;
lv_obj_t* s_lbl_title = nullptr;
lv_obj_t* s_lbl_note = nullptr;
lv_obj_t* s_bar = nullptr;
lv_obj_t* s_lbl_at = nullptr;
lv_obj_t* s_lbl_length = nullptr;
lv_obj_t* s_pause = nullptr;

AssistMusic s_state = AssistMusic::Off;
uint32_t s_color = SKY;
float s_level = 0, s_phase = 0;

void draw_wave(lv_event_t* e) {
    lv_area_t area;
    lv_obj_get_coords(lv_event_get_target(e), &area);
    const float half = WAVE_H / 2.0f;
    const auto middle = static_cast<lv_coord_t>(area.y1 + WAVE_H / 2);
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.radius = LV_RADIUS_CIRCLE;
    for (int i = 0; i < BARS; ++i) {
        const float pos = static_cast<float>(i - BARS / 2) / (BARS / 2.0f);  // -1 .. 1
        const float wobble = 0.6f + 0.4f * std::sin(s_phase * (1.0f + 0.13f * (i % 4)) + i * 1.7f);
        const auto h = static_cast<lv_coord_t>(std::max(3.0f, (half - 1) * s_level * (1.0f - 0.75f * pos * pos) * wobble));
        const auto x = static_cast<lv_coord_t>(area.x1 + i * (BAR_W + BAR_GAP));
        const lv_area_t bar = {x, static_cast<lv_coord_t>(middle - h), static_cast<lv_coord_t>(x + BAR_W - 1), static_cast<lv_coord_t>(middle + h)};
        d.bg_color = lv_color_mix(lv_color_hex(s_color), lv_color_hex(BACK), static_cast<uint8_t>(255 - 130 * std::fabs(pos)));
        lv_draw_rect(lv_event_get_draw_ctx(e), &d, &bar);
    }
}

void on_timer(lv_timer_t*) {
    if (lv_scr_act() != s_root || ui_lcd_is_covered()) return;
    float target = 0;
    if (s_state == AssistMusic::Playing) target = std::max(0.08f, std::min(1.0f, board_audio_get_playback_level() / 55.0f));
    if (s_state == AssistMusic::Searching) target = 0.24f + 0.12f * std::sin(s_phase * 0.5f);
    if (target == 0 && s_level < 0.01f) return;  // paused: nothing moves
    s_phase += 0.4f;
    if (s_phase > 6283.0f) s_phase = 0;
    s_level += (target - s_level) * (target > s_level ? 0.6f : 0.3f);
    lv_obj_invalidate(s_wave);
}

void on_button(lv_event_t* e) {
    ui_lcd_note_user_touch();
    reinterpret_cast<void (*)()>(lv_event_get_user_data(e))();
}

void set_time(lv_obj_t* label, unsigned seconds, bool known) {
    char text[12] = "--:--";
    if (known) std::snprintf(text, sizeof(text), "%u:%02u", seconds / 60, seconds % 60);
    ui_set_text(label, text);
}

// These labels shorten their text themselves, so compare with what was asked for.
template <size_t N>
void set_long(lv_obj_t* label, char (&shown)[N], const char* text) {
    if (std::strncmp(shown, text, N - 1) == 0) return;
    std::snprintf(shown, N, "%s", text);
    lv_label_set_text(label, shown);
}

}  // namespace

lv_obj_t* screen_music_create(void) {
    s_root = screen(BACK);
    navigate_by_swipes(s_root);
    s_lbl_state = label_in(s_root, 8, 5, 304, 21, &vn_font_16, MINT);
    s_wave = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_wave);
    lv_obj_set_size(s_wave, BARS * (BAR_W + BAR_GAP) - BAR_GAP, WAVE_H);
    lv_obj_align(s_wave, LV_ALIGN_TOP_MID, 0, 29);
    lv_obj_clear_flag(s_wave, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_wave, draw_wave, LV_EVENT_DRAW_MAIN, nullptr);
    s_lbl_title = label_in(s_root, 10, 81, 300, 64, &kit_font_22, WHITE);  // two lines
    s_lbl_note = label_in(s_root, 10, 146, 300, 21, &vn_font_16, GREY);
    s_bar = bar(s_root, 300, 5, MINT);
    lv_obj_set_pos(s_bar, 10, 170);
    s_lbl_at = label_in(s_root, 10, 176, 80, 21, &vn_font_16, GREY, LV_TEXT_ALIGN_LEFT);
    s_lbl_length = label_in(s_root, 230, 176, 80, 21, &vn_font_16, GREY, LV_TEXT_ALIGN_RIGHT);
    s_pause = button(s_root, 6, 199, 100, 36, LINE, &vn_font_16, "", on_button, reinterpret_cast<void*>(assist_music_toggle_pause));
    button(s_root, 110, 199, 100, 36, 0x0F766E, &vn_font_16, LV_SYMBOL_NEXT " Bài tiếp", on_button, reinterpret_cast<void*>(assist_music_next));
    button(s_root, 214, 199, 100, 36, 0xB91C1C, &vn_font_16, LV_SYMBOL_STOP " Tắt", on_button, reinterpret_cast<void*>(assist_music_stop));
    lv_timer_create(on_timer, 80, nullptr);
    return s_root;
}

void screen_music_update(const AssistView* view) {
    if (!s_root) return;
    s_state = view->music;
    const char* state = "";
    const char* title = view->title;
    switch (view->music) {
        case AssistMusic::Searching: state = LV_SYMBOL_REFRESH " ĐANG TÌM TRÊN YOUTUBE"; s_color = SKY; break;
        case AssistMusic::Playing:   state = LV_SYMBOL_AUDIO " ĐANG PHÁT"; s_color = MINT; break;
        case AssistMusic::Paused:    state = LV_SYMBOL_PAUSE " TẠM DỪNG"; s_color = DIM; break;
        default:
            state = view->problem[0] ? LV_SYMBOL_WARNING " CHƯA PHÁT ĐƯỢC" : LV_SYMBOL_AUDIO " ĐÃ TẮT NHẠC";
            title = view->problem;
            s_color = view->problem[0] ? AMBER : DIM;
            break;
    }
    ui_set_text(s_lbl_state, state);
    ui_set_text_color(s_lbl_state, s_color);
    static char s_title[sizeof(view->title)], s_note[160];
    set_long(s_lbl_title, s_title, title);

    char note[160] = "";
    if (view->music != AssistMusic::Off && view->problem[0]) std::snprintf(note, sizeof(note), "%s", view->problem);
    else if (view->waiting > 0) std::snprintf(note, sizeof(note), "Còn %u bài trong hàng chờ", static_cast<unsigned>(view->waiting));
    else if (view->music == AssistMusic::Playing) std::snprintf(note, sizeof(note), "Chạm vòng tròn giữa rồi nói \"tắt nhạc\"");
    set_long(s_lbl_note, s_note, note);

    const bool known = view->duration_s > 0;
    lv_bar_set_range(s_bar, 0, known ? view->duration_s : 1);
    lv_bar_set_value(s_bar, known ? std::min(view->position_s, view->duration_s) : 0, LV_ANIM_OFF);
    set_time(s_lbl_at, view->position_s, view->music != AssistMusic::Off);
    set_time(s_lbl_length, view->duration_s, known);
    ui_set_text(text_of(s_pause), view->paused_by_user ? LV_SYMBOL_PLAY " Tiếp" : LV_SYMBOL_PAUSE " Dừng");
}

bool screen_music_take_button(int) { return false; }  // previous, talk, next, as everywhere
