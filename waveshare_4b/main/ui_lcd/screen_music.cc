#include "screen_music.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "board_hal.h"
#include "ui_lcd_internal.h"
#include "vn_font_16.h"

LV_FONT_DECLARE(vn_30);

namespace {

constexpr int BARS = 17;
constexpr lv_coord_t BAR_W = 12;
constexpr lv_coord_t BAR_GAP = 10;
constexpr lv_coord_t WAVE_H = 112;
constexpr uint32_t BACK = 0x020617;
constexpr uint32_t GREEN = 0x34D399;
constexpr uint32_t BLUE = 0x38BDF8;
constexpr uint32_t AMBER = 0xF59E0B;
constexpr uint32_t GREY = 0x64748B;

lv_obj_t* s_root = nullptr;
lv_obj_t* s_lbl_state = nullptr;
lv_obj_t* s_wave = nullptr;
lv_obj_t* s_lbl_title = nullptr;
lv_obj_t* s_lbl_note = nullptr;
lv_obj_t* s_bar = nullptr;
lv_obj_t* s_lbl_at = nullptr;
lv_obj_t* s_lbl_length = nullptr;
lv_obj_t* s_lbl_pause = nullptr;
lv_font_t s_title_font;  // vn_30, with the small font for the characters it does not have

AssistMusic s_state = AssistMusic::Off;
uint32_t s_color = BLUE;
float s_level = 0.0f;
float s_phase = 0.0f;

void draw_wave(lv_event_t* e) {
    lv_area_t box;
    lv_obj_get_coords(lv_event_get_target(e), &box);
    const float half = WAVE_H / 2.0f;
    const lv_coord_t middle = box.y1 + static_cast<lv_coord_t>(half);
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.radius = LV_RADIUS_CIRCLE;
    for (int i = 0; i < BARS; ++i) {
        const float pos = static_cast<float>(i - BARS / 2) / (BARS / 2.0f);  // -1 .. 1
        const float envelope = 1.0f - 0.75f * pos * pos;
        const float wobble = 0.6f + 0.4f * std::sin(s_phase * (1.0f + 0.13f * (i % 4)) + i * 1.7f);
        const auto h = static_cast<lv_coord_t>(std::max(4.0f, (half - 1) * s_level * envelope * wobble));
        lv_area_t bar;
        bar.x1 = box.x1 + i * (BAR_W + BAR_GAP);
        bar.x2 = bar.x1 + BAR_W - 1;
        bar.y1 = middle - h;
        bar.y2 = middle + h;
        dsc.bg_color = lv_color_hex(s_color);
        dsc.bg_opa = static_cast<lv_opa_t>(255 - 130 * std::fabs(pos));
        lv_draw_rect(lv_event_get_draw_ctx(e), &dsc, &bar);
    }
}

void frame(lv_timer_t*) {
    if (lv_scr_act() != s_root) return;
    float target = 0.0f;
    if (s_state == AssistMusic::Playing) target = std::max(0.08f, std::min(1.0f, board_audio_get_playback_level() / 55.0f));
    if (s_state == AssistMusic::Searching) target = 0.24f + 0.12f * std::sin(s_phase * 0.5f);
    if (target == 0.0f && s_level < 0.01f) return;  // paused: nothing moves
    s_phase += 0.3f;
    if (s_phase > 6283.0f) s_phase = 0.0f;
    s_level += (target - s_level) * (target > s_level ? 0.55f : 0.2f);
    lv_obj_invalidate(s_wave);
}

void on_root(lv_event_t* e) {
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        ui_lcd_note_user_touch();
    } else if (code == LV_EVENT_GESTURE) {
        ui_lcd_note_user_touch();
        lv_indev_t* indev = lv_indev_get_act();
        if (!indev) return;
        const lv_dir_t dir = lv_indev_get_gesture_dir(indev);
        lv_indev_wait_release(indev);
        if (dir == LV_DIR_LEFT) ui_lcd_nav_next();
        else if (dir == LV_DIR_RIGHT) ui_lcd_nav_prev();
        else if (dir == LV_DIR_TOP) ui_lcd_open_drawer();
    }
}

void on_button(lv_event_t* e) {
    ui_lcd_note_user_touch();
    reinterpret_cast<void (*)()>(lv_event_get_user_data(e))();
}

lv_obj_t* make_button(lv_coord_t x, uint32_t color, const char* text, void (*action)()) {
    lv_obj_t* button = lv_btn_create(s_root);
    lv_obj_set_pos(button, x, 388);
    lv_obj_set_size(button, 134, 60);
    lv_obj_set_style_bg_color(button, lv_color_hex(color), 0);
    lv_obj_set_style_radius(button, 16, 0);
    lv_obj_set_style_shadow_width(button, 0, 0);
    lv_obj_add_event_cb(button, on_button, LV_EVENT_CLICKED, reinterpret_cast<void*>(action));
    lv_obj_t* label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    return label;
}

lv_obj_t* make_label(lv_coord_t y, lv_coord_t w, uint32_t color) {
    lv_obj_t* label = lv_label_create(s_root);
    lv_label_set_text(label, "");
    lv_obj_set_width(label, w);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, y);
    return label;
}

void set_time(lv_obj_t* label, unsigned seconds, bool known) {
    char text[12] = "--:--";
    if (known) std::snprintf(text, sizeof(text), "%u:%02u", seconds / 60, seconds % 60);
    ui_set_text(label, text);
}

}  // namespace

lv_obj_t* screen_music_create(void) {
    s_root = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(BACK), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_text_font(s_root, &vn_font_16, 0);
    lv_obj_set_style_text_color(s_root, lv_color_hex(0xF8FAFC), 0);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_root, on_root, LV_EVENT_ALL, nullptr);

    s_lbl_state = make_label(26, 440, GREEN);

    s_wave = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_wave);
    lv_obj_set_size(s_wave, BARS * (BAR_W + BAR_GAP) - BAR_GAP, WAVE_H);
    lv_obj_align(s_wave, LV_ALIGN_TOP_MID, 0, 62);
    lv_obj_clear_flag(s_wave, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_wave, draw_wave, LV_EVENT_DRAW_MAIN, nullptr);

    s_title_font = vn_30;
    s_title_font.fallback = &vn_font_16;
    s_lbl_title = make_label(192, 444, 0xF8FAFC);
    lv_obj_set_height(s_lbl_title, 90);  // two lines
    lv_label_set_long_mode(s_lbl_title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_lbl_title, &s_title_font, 0);

    s_lbl_note = make_label(290, 440, 0x94A3B8);
    lv_obj_set_height(s_lbl_note, 22);
    lv_label_set_long_mode(s_lbl_note, LV_LABEL_LONG_DOT);

    s_bar = lv_bar_create(s_root);
    lv_obj_set_size(s_bar, 422, 6);
    lv_obj_align(s_bar, LV_ALIGN_TOP_MID, 0, 328);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(0x1E293B), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(GREEN), LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_bar, 3, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bar, 3, LV_PART_INDICATOR);

    s_lbl_at = make_label(342, 422, 0x94A3B8);
    lv_obj_set_style_text_align(s_lbl_at, LV_TEXT_ALIGN_LEFT, 0);
    s_lbl_length = make_label(342, 422, 0x94A3B8);
    lv_obj_set_style_text_align(s_lbl_length, LV_TEXT_ALIGN_RIGHT, 0);

    s_lbl_pause = make_button(29, 0x334155, LV_SYMBOL_PAUSE " Tạm dừng", assist_music_toggle_pause);
    make_button(173, 0x0F766E, LV_SYMBOL_NEXT " Bài tiếp", assist_music_next);
    make_button(317, 0xB91C1C, LV_SYMBOL_STOP " Tắt nhạc", assist_music_stop);

    lv_timer_create(frame, 70, nullptr);
    return s_root;
}

void screen_music_update(const AssistView* view) {
    if (!s_root) return;
    s_state = view->music;
    const char* state = "";
    const char* title = view->title;
    switch (view->music) {
        case AssistMusic::Searching:
            state = LV_SYMBOL_REFRESH " ĐANG TÌM TRÊN YOUTUBE";
            s_color = BLUE;
            break;
        case AssistMusic::Playing:
            state = LV_SYMBOL_AUDIO " ĐANG PHÁT";
            s_color = GREEN;
            break;
        case AssistMusic::Paused:
            state = LV_SYMBOL_PAUSE " TẠM DỪNG";
            s_color = GREY;
            break;
        default:
            state = view->problem[0] ? LV_SYMBOL_WARNING " CHƯA PHÁT ĐƯỢC" : LV_SYMBOL_AUDIO " ĐÃ TẮT NHẠC";
            title = view->problem;
            s_color = view->problem[0] ? AMBER : GREY;
            break;
    }
    ui_set_text(s_lbl_state, state);
    ui_set_text_color(s_lbl_state, s_color);
    ui_set_text(s_lbl_title, title);

    char note[160] = "";
    if (view->music != AssistMusic::Off && view->problem[0]) std::snprintf(note, sizeof(note), "%s", view->problem);
    else if (view->waiting > 0) std::snprintf(note, sizeof(note), "Còn %u bài trong hàng chờ", static_cast<unsigned>(view->waiting));
    else if (view->music != AssistMusic::Off) std::snprintf(note, sizeof(note), "Nói \"bài tiếp\", \"tắt nhạc\" hoặc chạm nút bên dưới");
    ui_set_text(s_lbl_note, note);

    const bool known = view->duration_s > 0;
    lv_bar_set_range(s_bar, 0, known ? view->duration_s : 1);
    lv_bar_set_value(s_bar, known ? std::min(view->position_s, view->duration_s) : 0, LV_ANIM_OFF);
    set_time(s_lbl_at, view->position_s, view->music != AssistMusic::Off);
    set_time(s_lbl_length, view->duration_s, known);
    ui_set_text(s_lbl_pause, view->paused_by_user ? LV_SYMBOL_PLAY " Phát tiếp" : LV_SYMBOL_PAUSE " Tạm dừng");
}
