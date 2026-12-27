#include "ui_assistant.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

#include "esp_log.h"
#include "lvgl.h"
#include "taiji_board.h"

LV_FONT_DECLARE(vn_18);
LV_FONT_DECLARE(vn_22);
LV_FONT_DECLARE(vn_30);

namespace {

constexpr uint32_t CLR_BLUE = 0x1F6BFF;
constexpr uint32_t CLR_SKY = 0x4DB5FF;
constexpr uint32_t CLR_AMBER = 0xFBBF24;
constexpr uint32_t CLR_RED = 0xF87171;
constexpr uint32_t CLR_SUBTLE = 0xB8C4D9;

constexpr int BARS = 19;
constexpr int BAR_W = 6;
constexpr int BAR_GAP = 5;
constexpr int WAVE_W = BARS * (BAR_W + BAR_GAP);
constexpr uint32_t FRAME_MS = 33;

struct StateStyle {
    const char* name;
    const char* title;
    uint32_t color;
    bool live;   // waveform follows the audio level sent by the Pi
    bool talk;   // talk screen instead of the greeting screen
};

constexpr StateStyle STATES[] = {
    {"idle", "", CLR_BLUE, false, false},
    {"connecting", "Đang kết nối...", CLR_AMBER, false, true},
    {"listening", "Đang nghe...", CLR_SKY, true, true},
    {"thinking", "Đang suy nghĩ...", CLR_BLUE, false, true},
    {"speaking", "Đang trả lời", CLR_SKY, true, true},
    {"activate", "Nhập mã trên trang xiaozhi", CLR_AMBER, false, true},
    {"error", "Có lỗi", CLR_RED, false, true},
};

void (*s_on_tap)(void) = nullptr;
const StateStyle* s_state = &STATES[0];
lv_obj_t* s_ring[3] = {};
lv_obj_t* s_home = nullptr;
lv_obj_t* s_talk = nullptr;
lv_obj_t* s_home_sub = nullptr;
lv_obj_t* s_title = nullptr;
lv_obj_t* s_text = nullptr;
lv_obj_t* s_home_wave = nullptr;
lv_obj_t* s_talk_wave = nullptr;
std::atomic<int> s_level{0};
float s_smooth = 0.0f;
float s_phase = 0.0f;

lv_obj_t* plain_obj(lv_obj_t* parent, lv_coord_t w, lv_coord_t h) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, w, h);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

lv_obj_t* label(lv_obj_t* parent, const lv_font_t* font, uint32_t color, lv_coord_t w, lv_coord_t y) {
    lv_obj_t* l = lv_label_create(parent);
    lv_obj_set_width(l, w);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text_static(l, "");
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, y);
    return l;
}

void wave_draw_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target(e);
    lv_draw_ctx_t* ctx = lv_event_get_draw_ctx(e);
    lv_area_t box;
    lv_obj_get_coords(obj, &box);
    const float half = lv_area_get_height(&box) / 2.0f;
    const lv_coord_t mid = box.y1 + static_cast<lv_coord_t>(half);

    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.radius = LV_RADIUS_CIRCLE;
    for (int i = 0; i < BARS; ++i) {
        const float pos = static_cast<float>(i - BARS / 2) / (BARS / 2.0f);  // -1 .. 1
        const float envelope = 1.0f - 0.8f * pos * pos;
        const float wobble = 0.62f + 0.38f * sinf(s_phase * (1.0f + 0.13f * (i % 4)) + i * 1.7f);
        const float h = std::max(3.0f, half * s_smooth * envelope * wobble);
        lv_area_t bar;
        bar.x1 = box.x1 + i * (BAR_W + BAR_GAP) + BAR_GAP / 2;
        bar.x2 = bar.x1 + BAR_W - 1;
        bar.y1 = mid - static_cast<lv_coord_t>(h);
        bar.y2 = mid + static_cast<lv_coord_t>(h);
        dsc.bg_color = lv_color_mix(lv_color_hex(CLR_SKY), lv_color_hex(CLR_BLUE),
                                    static_cast<uint8_t>(255 * (1.0f - fabsf(pos))));
        if (s_state->color == CLR_AMBER || s_state->color == CLR_RED) {
            dsc.bg_color = lv_color_hex(s_state->color);
        }
        lv_draw_rect(ctx, &dsc, &bar);
    }
}

lv_obj_t* make_wave(lv_obj_t* parent, lv_coord_t h, lv_coord_t y) {
    lv_obj_t* w = plain_obj(parent, WAVE_W, h);
    lv_obj_align(w, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_add_event_cb(w, wave_draw_cb, LV_EVENT_DRAW_MAIN, nullptr);
    return w;
}

void frame_cb(lv_timer_t*) {
    s_phase += 0.28f;
    if (s_phase > 6283.0f) s_phase = 0.0f;
    // Live states follow the audio; the others breathe gently so the screen never looks frozen.
    float target = s_state->live ? std::max(0.08f, s_level.load() / 100.0f)
                                 : 0.22f + 0.10f * sinf(s_phase * 0.25f);
    s_smooth += (target - s_smooth) * (target > s_smooth ? 0.55f : 0.18f);
    lv_obj_invalidate(s_state->talk ? s_talk_wave : s_home_wave);
}

void tap_cb(lv_event_t*) {
    if (s_on_tap) s_on_tap();
}

// Company logo goes here: replace the contents of this function with an lv_img once it is available.
void make_logo(lv_obj_t* parent) {
    lv_obj_t* disc = plain_obj(parent, 84, 84);
    lv_obj_align(disc, LV_ALIGN_TOP_MID, 0, 58);
    lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(disc, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(disc, lv_color_hex(CLR_BLUE), 0);

    lv_obj_t* capsule = plain_obj(disc, 18, 32);
    lv_obj_align(capsule, LV_ALIGN_TOP_MID, 0, 16);
    lv_obj_set_style_radius(capsule, 9, 0);
    lv_obj_set_style_bg_opa(capsule, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(capsule, lv_color_white(), 0);

    lv_obj_t* cradle = lv_arc_create(disc);
    lv_obj_remove_style_all(cradle);
    lv_obj_set_size(cradle, 34, 34);
    lv_obj_align(cradle, LV_ALIGN_TOP_MID, 0, 23);
    lv_arc_set_bg_angles(cradle, 0, 180);
    lv_obj_set_style_arc_width(cradle, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_color(cradle, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(cradle, true, LV_PART_MAIN);
    lv_obj_clear_flag(cradle, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* stem = plain_obj(disc, 4, 10);
    lv_obj_align(stem, LV_ALIGN_TOP_MID, 0, 57);
    lv_obj_set_style_bg_opa(stem, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(stem, lv_color_white(), 0);
}

void show_hidden(lv_obj_t* obj, bool visible) {
    if (visible) {
        lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

}  // namespace

esp_err_t ui_assistant_init(void (*on_tap)(void)) {
    s_on_tap = on_tap;
    if (!taiji_ui_lock(500)) return ESP_ERR_TIMEOUT;

    lv_obj_t* scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(scr, tap_cb, LV_EVENT_CLICKED, nullptr);

    // Glow along the bezel: three nested rings are far cheaper to redraw than an LVGL shadow.
    constexpr lv_opa_t RING_OPA[3] = {LV_OPA_COVER, LV_OPA_40, LV_OPA_20};
    for (int i = 0; i < 3; ++i) {
        s_ring[i] = plain_obj(scr, 358 - i * 6, 358 - i * 6);
        lv_obj_center(s_ring[i]);
        lv_obj_set_style_radius(s_ring[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(s_ring[i], 3, 0);
        lv_obj_set_style_border_opa(s_ring[i], RING_OPA[i], 0);
        lv_obj_set_style_border_color(s_ring[i], lv_color_hex(CLR_BLUE), 0);
    }

    s_home = plain_obj(scr, 300, 340);
    lv_obj_center(s_home);
    make_logo(s_home);
    lv_label_set_text_static(label(s_home, &vn_30, 0xFFFFFF, 280, 150), "Xin chào!");
    s_home_sub = label(s_home, &vn_18, CLR_SUBTLE, 270, 196);
    lv_label_set_text_static(s_home_sub, "Đang chờ Raspberry Pi...");
    s_home_wave = make_wave(s_home, 44, 246);

    s_talk = plain_obj(scr, 300, 340);
    lv_obj_center(s_talk);
    s_title = label(s_talk, &vn_18, CLR_SKY, 250, 44);
    s_talk_wave = make_wave(s_talk, 110, 80);
    s_text = label(s_talk, &vn_22, 0xFFFFFF, 264, 200);
    lv_obj_set_height(s_text, 3 * lv_font_get_line_height(&vn_22));
    lv_label_set_long_mode(s_text, LV_LABEL_LONG_DOT);
    show_hidden(s_talk, false);

    lv_timer_create(frame_cb, FRAME_MS, nullptr);
    taiji_ui_unlock();
    return ESP_OK;
}

void ui_assistant_set_state(const char* name) {
    const StateStyle* next = nullptr;
    for (const auto& st : STATES) {
        if (std::strcmp(st.name, name) == 0) next = &st;
    }
    if (!next) {
        ESP_LOGW("ui", "Unknown state '%s'", name);
        return;
    }
    if (!taiji_ui_lock(300)) return;
    s_state = next;
    s_level.store(0);
    for (lv_obj_t* ring : s_ring) lv_obj_set_style_border_color(ring, lv_color_hex(next->color), 0);
    lv_label_set_text_static(s_title, next->title);
    lv_obj_set_style_text_color(s_title, lv_color_hex(next->color), 0);
    lv_obj_set_style_text_font(s_text, std::strcmp(name, "activate") == 0 ? &vn_30 : &vn_22, 0);
    lv_label_set_text(s_text, "");
    show_hidden(s_home, !next->talk);
    show_hidden(s_talk, next->talk);
    taiji_ui_unlock();
}

void ui_assistant_set_text(const char* utf8) {
    if (!taiji_ui_lock(300)) return;
    lv_label_set_text(s_text, utf8);
    taiji_ui_unlock();
}

void ui_assistant_set_level(int percent) {
    s_level.store(std::clamp(percent, 0, 100));
}

void ui_assistant_set_host_online(bool online) {
    if (!online) ui_assistant_set_state("idle");
    if (!taiji_ui_lock(300)) return;
    lv_label_set_text_static(s_home_sub, online ? "Tôi có thể giúp gì cho bạn?" : "Đang chờ Raspberry Pi...");
    taiji_ui_unlock();
}
