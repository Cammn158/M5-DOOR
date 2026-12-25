#include "screen_eyes.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "esp_random.h"
#include "esp_timer.h"
#include "ui_lcd_bridge.h"
#include "ui_lcd_internal.h"
#include "vn_font_16.h"

namespace {

constexpr uint32_t kEmotionGreen = 0x22C55E;
constexpr uint32_t kEmotionPink = 0xF472B6;
constexpr uint32_t kEmotionRed = 0xEF4444;
constexpr uint32_t kEmotionPurple = 0xA78BFA;
constexpr uint32_t kEmotionAmber = 0xF59E0B;

constexpr uint8_t kStyleVector = 0;
constexpr uint8_t kStyleKawaii = 1;
constexpr uint8_t kStyleCyberNeon = 2;
constexpr uint8_t kStyleMinimal = 3;
constexpr uint8_t kStyleMecha = 4;

constexpr int kEyeCenterY = 214;
constexpr int kEqBarCount = 5;
constexpr int kEqBarW = 12;
constexpr int kEqBarGap = 10;
constexpr int kEqCenterY = 344;
constexpr int kEqTotalW = kEqBarCount * kEqBarW + (kEqBarCount - 1) * kEqBarGap;  // 100 px
constexpr int kEqStartX = 240 - kEqTotalW / 2;                                    // 190
constexpr int64_t kPttHoldMs = 400;
constexpr int64_t kDoubleTapWindowMs = 350;
constexpr int kDragCancelPx = 26;

struct ObjGeomCache {
    int16_t x = -32767;
    int16_t y = -32767;
    int16_t w = -1;
    int16_t h = -1;
};

struct EyeParts {
    lv_obj_t* body = nullptr;
    lv_obj_t* pupil = nullptr;
    lv_obj_t* shine1 = nullptr;
    lv_obj_t* shine2 = nullptr;
    lv_obj_t* lid_top = nullptr;
    lv_obj_t* lid_bot = nullptr;
    lv_obj_t* blush = nullptr;
    ObjGeomCache body_g;
    ObjGeomCache pupil_g;
    ObjGeomCache shine1_g;
    ObjGeomCache shine2_g;
    ObjGeomCache lid_top_g;
    ObjGeomCache lid_bot_g;
    ObjGeomCache blush_g;
    int last_radius = -1;
};

EyesConfig make_default_config() {
    EyesConfig cfg = {};
    cfg.style = kStyleVector;
    cfg.bg_color = 0x030712;
    cfg.idle_color = 0x38BDF8;
    cfg.listen_color = 0x22D3EE;
    cfg.speak_color = 0x38BDF8;
    cfg.think_color = 0xA78BFA;
    cfg.eye_w = 122;
    cfg.eye_h = 148;
    cfg.eye_radius = 38;
    cfg.eye_gap = 54;
    cfg.glow_level = 35;
    cfg.blink_enabled = true;
    cfg.gaze_enabled = true;
    cfg.show_top_bar = true;
    cfg.show_subtitle = true;
    cfg.show_voice_fx = true;
    cfg.idle_return_sec = 15;
    return cfg;
}

lv_obj_t* s_root = nullptr;
lv_obj_t* s_halo = nullptr;
EyeParts s_eye_l;
EyeParts s_eye_r;
lv_obj_t* s_eq_bars[kEqBarCount] = {};
ObjGeomCache s_eq_g[kEqBarCount];
uint32_t s_eq_color[kEqBarCount] = {0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU};
lv_opa_t s_eq_opa[kEqBarCount] = {LV_OPA_COVER, LV_OPA_COVER, LV_OPA_COVER, LV_OPA_COVER, LV_OPA_COVER};
AmbientEdge s_edge;

lv_obj_t* s_lbl_clock = nullptr;
lv_obj_t* s_lbl_badge = nullptr;
lv_obj_t* s_lbl_sub = nullptr;
lv_obj_t* s_lbl_hint = nullptr;
lv_obj_t* s_btn_abort = nullptr;
lv_obj_t* s_lbl_abort = nullptr;
lv_timer_t* s_anim_timer = nullptr;
lv_timer_t* s_single_tap_timer = nullptr;

EyesConfig s_cfg = make_default_config();
XiaozhiState s_xz_state = XiaozhiState::Idle;
XiaozhiState s_prev_xz_state = XiaozhiState::Idle;
XiaozhiEmotion s_emotion = XiaozhiEmotion::Neutral;
int64_t s_emotion_until_ms = 0;

bool s_style_dirty = true;
uint32_t s_applied_eye_hex = 0xFFFFFFFFU;
uint8_t s_applied_style = 0xFFU;
uint8_t s_applied_glow = 0xFFU;
uint32_t s_applied_bg_hex = 0xFFFFFFFFU;

ObjGeomCache s_halo_g;
uint32_t s_halo_color = 0xFFFFFFFFU;
lv_opa_t s_halo_opa = 0;

bool s_has_custom_sub = false;
char s_last_idle_sub[128] = {};
bool s_last_act_pending = false;
char s_last_act_code[16] = {};

bool s_now_playing = false;
char s_now_playing_title[160] = {};

int64_t s_idle_since_ms = 0;
uint8_t s_last_hint_idx = 0xFFU;

// Touch / Gesture / PTT / Double-tap state
bool s_touch_down = false;
bool s_touch_swiped = false;
bool s_touch_moved = false;
bool s_ptt_started = false;
int64_t s_press_ms = 0;
lv_coord_t s_press_x = 0;
lv_coord_t s_press_y = 0;
int64_t s_last_eye_tap_ms = 0;

float s_gaze_x = 0.0f;
float s_gaze_y = 0.0f;
float s_target_gaze_x = 0.0f;
float s_target_gaze_y = 0.0f;
int64_t s_next_blink_ms = 0;
int64_t s_blink_start_ms = 0;
int64_t s_next_gaze_ms = 0;
uint8_t s_think_step = 0;
uint32_t s_frame_cnt = 0;

int64_t now_ms() { return esp_timer_get_time() / 1000LL; }

uint32_t rand_range(uint32_t lo, uint32_t hi) {
    if (hi <= lo) return lo;
    return lo + (esp_random() % (hi - lo + 1));
}

void set_visible(lv_obj_t* obj, bool visible) {
    if (!obj) return;
    bool is_hidden = lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN);
    if (visible && is_hidden) {
        lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else if (!visible && !is_hidden) {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

void set_geom(lv_obj_t* obj, ObjGeomCache& cache, int x, int y, int w, int h) {
    if (!obj) return;
    if (cache.w != w || cache.h != h) {
        lv_obj_set_size(obj, w, h);
        cache.w = static_cast<int16_t>(w);
        cache.h = static_cast<int16_t>(h);
    }
    if (cache.x != x || cache.y != y) {
        lv_obj_set_pos(obj, x, y);
        cache.x = static_cast<int16_t>(x);
        cache.y = static_cast<int16_t>(y);
    }
}

void set_pos_cached(lv_obj_t* obj, ObjGeomCache& cache, int x, int y) {
    if (!obj) return;
    if (cache.x != x || cache.y != y) {
        lv_obj_set_pos(obj, x, y);
        cache.x = static_cast<int16_t>(x);
        cache.y = static_cast<int16_t>(y);
    }
}

bool has_pending_activation(XiaozhiDeviceInfo* out_info) {
    XiaozhiDeviceInfo info = {};
    xiaozhi_get_device_info(&info);
    if (out_info) *out_info = info;
    return !info.connected && info.activation_code[0] != '\0';
}

void format_idle_subtitle(char* buf, size_t len) {
    XiaozhiDeviceInfo info = {};
    if (has_pending_activation(&info)) {
        const char* mac = info.device_mac[0] ? info.device_mac : "--";
        std::snprintf(buf, len, "Mã kích hoạt: %s • MAC: %s", info.activation_code, mac);
        return;
    }
    char wake[48] = {};
    xiaozhi_get_active_wake_label(wake, sizeof(wake));
    const char* label = (wake[0] != '\0') ? wake : "Hi ESP";
    std::snprintf(buf, len, "Sẵn sàng • Gọi \"%s\" hoặc chạm màn hình", label);
}

bool is_light_bg(uint32_t bg_hex) {
    uint32_t r = (bg_hex >> 16) & 0xFFU;
    uint32_t g = (bg_hex >> 8) & 0xFFU;
    uint32_t b = bg_hex & 0xFFU;
    return ((r * 299U + g * 587U + b * 114U) / 1000U) > 140U;
}

void apply_chrome_contrast(uint32_t bg_hex) {
    const bool light = is_light_bg(bg_hex);
    if (s_lbl_clock) lv_obj_set_style_text_color(s_lbl_clock, lv_color_hex(light ? 0x334155 : 0x64748B), 0);
    if (s_lbl_badge) lv_obj_set_style_text_color(s_lbl_badge, lv_color_hex(light ? 0x334155 : 0x64748B), 0);
    if (s_lbl_hint)  lv_obj_set_style_text_color(s_lbl_hint,  lv_color_hex(light ? 0x475569 : 0x475569), 0);
    if (s_lbl_sub) {
        uint32_t sub_col = s_now_playing ? (light ? 0x047857U : 0x34D399U)
                                         : (light ? 0x0F172AU : 0xCBD5E1U);
        lv_obj_set_style_text_color(s_lbl_sub, lv_color_hex(sub_col), 0);
    }
}

void sync_chrome_visibility() {
    set_visible(s_lbl_clock, s_cfg.show_top_bar);
    set_visible(s_lbl_badge, s_cfg.show_top_bar);

    const bool speaking = (s_xz_state == XiaozhiState::Speaking);
    set_visible(s_lbl_sub, s_cfg.show_subtitle);
    set_visible(s_btn_abort, speaking);
    set_visible(s_lbl_hint, s_cfg.show_subtitle && !speaking);
}

bool detect_now_playing_text(const char* subtitle, char* out_title, size_t out_len) {
    if (!subtitle || !subtitle[0] || !out_title || out_len == 0) return false;
    static constexpr const char* kPrefixes[] = {
        "Bây giờ là bài",
        "bây giờ là bài",
        "Sắp phát bài",
        "sắp phát bài",
        "Now playing",
    };
    for (const char* pfx : kPrefixes) {
        const char* pos = std::strstr(subtitle, pfx);
        if (pos) {
            const char* rest = pos + std::strlen(pfx);
            while (*rest == ' ' || *rest == ':' || *rest == '-' || *rest == ',') ++rest;
            const char* title_src = (*rest != '\0') ? rest : subtitle;
            std::snprintf(out_title, out_len, LV_SYMBOL_AUDIO " %s", title_src);
            return true;
        }
    }
    return false;
}

void update_contextual_hint(int64_t t_ms) {
    if (!s_lbl_hint || s_xz_state != XiaozhiState::Idle) return;
    if (s_idle_since_ms == 0) s_idle_since_ms = t_ms;
    int64_t idle_elapsed = t_ms - s_idle_since_ms;
    if (idle_elapsed < 15000LL) {
        if (s_last_hint_idx != 0xFEU) {
            s_last_hint_idx = 0xFEU;
            lv_label_set_text(s_lbl_hint, "Vuốt ngang: Đồng hồ & Cửa • Vuốt lên: Nhanh");
        }
        return;
    }
    uint8_t idx = static_cast<uint8_t>(((idle_elapsed - 15000LL) / 20000LL) % 4LL);
    if (idx == s_last_hint_idx) return;
    s_last_hint_idx = idx;
    switch (idx) {
        case 0:
            lv_label_set_text(s_lbl_hint, "Vuốt lên: Âm lượng & Độ sáng");
            break;
        case 1:
            lv_label_set_text(s_lbl_hint, "Giữ tay để nói khi phòng ồn");
            break;
        case 2:
            lv_label_set_text(s_lbl_hint, "Vuốt ngang: Đồng hồ & Cửa Lab");
            break;
        default: {
            char wake[48] = {};
            xiaozhi_get_active_wake_label(wake, sizeof(wake));
            const char* label = (wake[0] != '\0') ? wake : "Hi ESP";
            char buf[96];
            std::snprintf(buf, sizeof(buf), "Gọi \"%s\" để hỏi giờ mở cửa", label);
            lv_label_set_text(s_lbl_hint, buf);
            break;
        }
    }
}

void cancel_single_tap_timer() {
    if (s_single_tap_timer) {
        lv_timer_del(s_single_tap_timer);
        s_single_tap_timer = nullptr;
    }
}

void single_tap_timer_cb(lv_timer_t* /*t*/) {
    cancel_single_tap_timer();
    s_last_eye_tap_ms = 0;
    xiaozhi_toggle_chat();
}

void trigger_playful_eye_reaction() {
    static constexpr XiaozhiEmotion kPlayful[3] = {
        XiaozhiEmotion::Happy,
        XiaozhiEmotion::Winking,
        XiaozhiEmotion::Laughing,
    };
    XiaozhiEmotion pick = kPlayful[esp_random() % 3U];
    screen_eyes_test_emotion(pick, 2200);
    board_audio_play_tone(1046, 45);
}

bool point_in_eye_zone(lv_coord_t x, lv_coord_t y) {
    return (x >= 36 && x <= 444 && y >= 84 && y <= 324);
}

void on_root_event(lv_event_t* e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        ui_lcd_note_user_touch();
        s_touch_down = true;
        s_touch_swiped = false;
        s_touch_moved = false;
        s_ptt_started = false;
        s_press_ms = now_ms();
        lv_point_t pt = {};
        if (lv_indev_t* indev = lv_indev_get_act()) {
            lv_indev_get_point(indev, &pt);
            s_press_x = pt.x;
            s_press_y = pt.y;
        }
    } else if (code == LV_EVENT_PRESSING) {
        if (!s_touch_down || s_touch_swiped) return;
        lv_point_t pt = {};
        if (lv_indev_t* indev = lv_indev_get_act()) {
            lv_indev_get_point(indev, &pt);
            int dx = static_cast<int>(pt.x) - static_cast<int>(s_press_x);
            int dy = static_cast<int>(pt.y) - static_cast<int>(s_press_y);
            if (dx < 0) dx = -dx;
            if (dy < 0) dy = -dy;
            if (dx > kDragCancelPx || dy > kDragCancelPx) {
                s_touch_moved = true;
            }
        }
        if (!s_touch_moved && !s_ptt_started && (now_ms() - s_press_ms) >= kPttHoldMs) {
            cancel_single_tap_timer();
            s_last_eye_tap_ms = 0;
            s_ptt_started = true;
            xiaozhi_on_touch_press();
        }
    } else if (code == LV_EVENT_GESTURE) {
        ui_lcd_note_user_touch();
        s_touch_swiped = true;
        s_touch_down = false;
        cancel_single_tap_timer();
        if (s_ptt_started) {
            s_ptt_started = false;
            xiaozhi_on_touch_release();
        }
        lv_indev_t* indev = lv_indev_get_act();
        lv_dir_t dir = indev ? lv_indev_get_gesture_dir(indev) : static_cast<lv_dir_t>(LV_DIR_NONE);
        if (indev) lv_indev_wait_release(indev);
        if (dir == LV_DIR_LEFT) {
            ui_lcd_nav_next();
        } else if (dir == LV_DIR_RIGHT) {
            ui_lcd_nav_prev();
        } else if (dir == LV_DIR_TOP) {
            ui_lcd_open_drawer();
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        const bool was_down = s_touch_down;
        s_touch_down = false;
        if (s_ptt_started) {
            s_ptt_started = false;
            xiaozhi_on_touch_release();
            return;
        }
        if (!was_down || s_touch_swiped || s_touch_moved) return;
        const int64_t t_ms = now_ms();
        if ((t_ms - s_press_ms) < kPttHoldMs) {
            if (s_xz_state == XiaozhiState::Idle && point_in_eye_zone(s_press_x, s_press_y)) {
                if (s_last_eye_tap_ms > 0 && (t_ms - s_last_eye_tap_ms) <= kDoubleTapWindowMs) {
                    cancel_single_tap_timer();
                    s_last_eye_tap_ms = 0;
                    trigger_playful_eye_reaction();
                } else {
                    s_last_eye_tap_ms = t_ms;
                    cancel_single_tap_timer();
                    s_single_tap_timer = lv_timer_create(single_tap_timer_cb,
                                                         static_cast<uint32_t>(kDoubleTapWindowMs + 20),
                                                         nullptr);
                    lv_timer_set_repeat_count(s_single_tap_timer, 1);
                }
            } else {
                cancel_single_tap_timer();
                s_last_eye_tap_ms = 0;
                xiaozhi_toggle_chat();
            }
        }
    }
}

void on_badge_tap(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    lv_event_stop_bubbling(e);
    ui_lcd_note_user_touch();
    ui_lcd_trigger_context_qr();
}

void on_abort_tap(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    lv_event_stop_bubbling(e);
    ui_lcd_note_user_touch();
    xiaozhi_toggle_chat();
}

uint32_t dim_hex_for_night(uint32_t hex) {
    uint32_t r = ((hex >> 16) & 0xFFU) * 52U / 100U;
    uint32_t g = ((hex >> 8) & 0xFFU) * 52U / 100U;
    uint32_t b = (hex & 0xFFU) * 58U / 100U;
    return (r << 16) | (g << 8) | b;
}

uint32_t pick_eye_color(XiaozhiState st, XiaozhiEmotion emo) {
    if (emo == XiaozhiEmotion::Happy || emo == XiaozhiEmotion::Laughing) return kEmotionGreen;
    if (emo == XiaozhiEmotion::Loving) return kEmotionPink;
    if (emo == XiaozhiEmotion::Angry) return kEmotionRed;
    if (emo == XiaozhiEmotion::Sad || emo == XiaozhiEmotion::Sleepy) return kEmotionPurple;
    if (emo == XiaozhiEmotion::Surprised) return kEmotionAmber;
    if (st == XiaozhiState::Listening) return s_cfg.listen_color;
    if (st == XiaozhiState::Thinking) return s_cfg.think_color;
    if (st == XiaozhiState::Speaking) return s_cfg.speak_color;
    if (st == XiaozhiState::Error) return kEmotionRed;
    if (ui_lcd_is_night_mode()) return dim_hex_for_night(s_cfg.idle_color);
    return s_cfg.idle_color;
}

int style_border_width(uint8_t style) {
    if (style == kStyleCyberNeon) return 11;
    if (style == kStyleMecha) return 4;
    return 0;
}

void apply_eye_theme(EyeParts& eye, uint8_t style, uint32_t eye_hex, uint32_t bg_hex, uint8_t glow) {
    lv_color_t eye_col = lv_color_hex(eye_hex);
    lv_color_t bg_col = lv_color_hex(bg_hex);

    lv_obj_set_style_bg_color(eye.lid_top, bg_col, 0);
    lv_obj_set_style_bg_color(eye.lid_bot, bg_col, 0);

    int border_w = style_border_width(style);
    lv_obj_set_style_border_width(eye.body, border_w, 0);
    lv_obj_set_style_border_color(eye.body, eye_col, 0);
    lv_obj_set_style_border_opa(eye.body, LV_OPA_COVER, 0);

    // Use O(1) outline glow instead of CPU-heavy LVGL software shadow blur
    int outline_w = 0;
    lv_opa_t outline_opa = LV_OPA_TRANSP;
    if (glow > 0) {
        if (style == kStyleCyberNeon) {
            outline_w = std::min(5, std::max(2, (static_cast<int>(glow) * 5) / 100));
            outline_opa = static_cast<lv_opa_t>((static_cast<int>(glow) * 140) / 100);
        } else if (style == kStyleMinimal) {
            outline_w = std::min(3, (static_cast<int>(glow) * 3) / 100);
            outline_opa = static_cast<lv_opa_t>((static_cast<int>(glow) * 80) / 100);
        } else {
            outline_w = std::min(4, std::max(2, (static_cast<int>(glow) * 4) / 100));
            outline_opa = static_cast<lv_opa_t>((static_cast<int>(glow) * 110) / 100);
        }
        if (outline_w == 0) {
            outline_opa = LV_OPA_TRANSP;
        }
    }
    lv_obj_set_style_shadow_width(eye.body, 0, 0);
    lv_obj_set_style_outline_width(eye.body, outline_w, 0);
    lv_obj_set_style_outline_color(eye.body, eye_col, 0);
    lv_obj_set_style_outline_opa(eye.body, outline_opa, 0);
    lv_obj_set_style_outline_pad(eye.body, 2, 0);

    switch (style) {
        case kStyleKawaii:
            lv_obj_set_style_bg_color(eye.body, eye_col, 0);
            lv_obj_set_style_bg_opa(eye.body, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(eye.pupil, lv_color_hex(0x0F172A), 0);
            lv_obj_set_style_bg_opa(eye.pupil, LV_OPA_80, 0);
            lv_obj_set_style_radius(eye.pupil, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(eye.shine1, lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_bg_opa(eye.shine1, LV_OPA_90, 0);
            lv_obj_set_style_radius(eye.shine1, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(eye.shine2, lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_bg_opa(eye.shine2, LV_OPA_80, 0);
            lv_obj_set_style_radius(eye.shine2, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_radius(eye.lid_top, 14, 0);
            lv_obj_set_style_radius(eye.lid_bot, 46, 0);
            break;

        case kStyleCyberNeon:
            lv_obj_set_style_bg_color(eye.body, bg_col, 0);
            lv_obj_set_style_bg_opa(eye.body, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(eye.pupil, eye_col, 0);
            lv_obj_set_style_bg_opa(eye.pupil, LV_OPA_80, 0);
            lv_obj_set_style_radius(eye.pupil, 5, 0);
            lv_obj_set_style_bg_color(eye.shine1, lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_bg_opa(eye.shine1, LV_OPA_60, 0);
            lv_obj_set_style_radius(eye.shine1, 3, 0);
            lv_obj_set_style_radius(eye.lid_top, 6, 0);
            lv_obj_set_style_radius(eye.lid_bot, 18, 0);
            break;

        case kStyleMinimal:
            lv_obj_set_style_bg_color(eye.body, eye_col, 0);
            lv_obj_set_style_bg_opa(eye.body, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(eye.shine1, lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_bg_opa(eye.shine1, LV_OPA_40, 0);
            lv_obj_set_style_radius(eye.shine1, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_radius(eye.lid_top, 14, 0);
            lv_obj_set_style_radius(eye.lid_bot, 42, 0);
            break;

        case kStyleMecha:
            lv_obj_set_style_bg_color(eye.body, lv_color_mix(eye_col, bg_col, 95), 0);
            lv_obj_set_style_bg_opa(eye.body, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(eye.pupil, lv_color_mix(lv_color_white(), eye_col, 150), 0);
            lv_obj_set_style_bg_opa(eye.pupil, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(eye.pupil, 3, 0);
            lv_obj_set_style_bg_color(eye.shine1, lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_bg_opa(eye.shine1, LV_OPA_70, 0);
            lv_obj_set_style_radius(eye.shine1, 2, 0);
            lv_obj_set_style_bg_color(eye.shine2, eye_col, 0);
            lv_obj_set_style_bg_opa(eye.shine2, LV_OPA_90, 0);
            lv_obj_set_style_radius(eye.shine2, 1, 0);
            lv_obj_set_style_radius(eye.lid_top, 2, 0);
            lv_obj_set_style_radius(eye.lid_bot, 2, 0);
            break;

        case kStyleVector:
        default:
            lv_obj_set_style_bg_color(eye.body, eye_col, 0);
            lv_obj_set_style_bg_opa(eye.body, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(eye.shine1, lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_bg_opa(eye.shine1, LV_OPA_70, 0);
            lv_obj_set_style_radius(eye.shine1, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(eye.shine2, lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_bg_opa(eye.shine2, LV_OPA_50, 0);
            lv_obj_set_style_radius(eye.shine2, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_radius(eye.lid_top, 12, 0);
            lv_obj_set_style_radius(eye.lid_bot, 42, 0);
            break;
    }
}

void layout_single_eye(EyeParts& eye, bool is_left, int cx, int cy, int w, int h,
                       int top_lid, int bot_lid, int gx, int gy, uint8_t amp, bool show_blush) {
    const uint8_t style = s_cfg.style;
    const int border_w = style_border_width(style);
    const int min_dim = std::min(w, h);

    int radius = std::min(static_cast<int>(s_cfg.eye_radius), min_dim / 2);
    if (style == kStyleMinimal) {
        radius = min_dim / 2;
    } else if (style == kStyleMecha) {
        radius = std::clamp(static_cast<int>(s_cfg.eye_radius), 2, 10);
    } else if (style == kStyleKawaii) {
        radius = std::min(std::max(static_cast<int>(s_cfg.eye_radius), (min_dim * 42) / 100), min_dim / 2);
    }

    int body_gx = (style == kStyleKawaii) ? (gx / 2) : gx;
    int body_gy = (style == kStyleKawaii) ? (gy / 2) : gy;
    int ex = std::clamp(cx - w / 2 + body_gx, 6, 474 - w);
    int ey = std::clamp(cy - h / 2 + body_gy, 42, 376 - h);

    set_geom(eye.body, eye.body_g, ex, ey, w, h);
    if (radius != eye.last_radius) {
        lv_obj_set_style_radius(eye.body, radius, 0);
        eye.last_radius = radius;
    }

    const int inner_w = std::max(0, w - 2 * border_w);
    const int inner_h = std::max(0, h - 2 * border_w);
    const bool open_enough = (h > 44 && top_lid < (h * 55) / 100);

    if (style == kStyleKawaii) {
        if (h > 36 && inner_w > 24) {
            int pw = std::max(24, (inner_w * 54) / 100);
            int ph = std::max(24, (inner_h * 56) / 100);
            int max_dx = std::max(0, (inner_w - pw) / 2 - 4);
            int max_dy = std::max(0, (inner_h - ph) / 2 - 4);
            int px_ofs = std::clamp((gx * 55) / 100, -max_dx, max_dx);
            int py_ofs = std::clamp((gy * 55) / 100, -max_dy, max_dy);
            int px = (inner_w - pw) / 2 + px_ofs;
            int py = (inner_h - ph) / 2 + py_ofs;
            set_visible(eye.pupil, true);
            set_geom(eye.pupil, eye.pupil_g, px, py, pw, ph);

            if (open_enough) {
                int s1 = std::clamp(min_dim / 4, 14, 32);
                int s2 = std::clamp(s1 * 45 / 100, 7, 14);
                set_visible(eye.shine1, true);
                set_geom(eye.shine1, eye.shine1_g,
                         px + std::max(2, pw / 8), py + std::max(2, ph / 8), s1, s1);
                set_visible(eye.shine2, true);
                set_geom(eye.shine2, eye.shine2_g,
                         px + pw - s2 - std::max(3, pw / 7),
                         py + ph - s2 - std::max(3, ph / 7), s2, s2);
            } else {
                set_visible(eye.shine1, false);
                set_visible(eye.shine2, false);
            }
        } else {
            set_visible(eye.pupil, false);
            set_visible(eye.shine1, false);
            set_visible(eye.shine2, false);
        }

        if (show_blush) {
            int bx = is_left ? std::max(8, ex - 6) : std::min(480 - 46, ex + w - 32);
            int by = std::min(368, ey + h + 6);
            set_visible(eye.blush, true);
            set_pos_cached(eye.blush, eye.blush_g, bx, by);
        } else {
            set_visible(eye.blush, false);
        }
    } else if (style == kStyleCyberNeon) {
        set_visible(eye.blush, false);
        set_visible(eye.shine2, false);
        if (inner_w > 22 && inner_h > 20) {
            int bar_w = std::max(18, inner_w - 16);
            int bar_h = std::clamp(10 + static_cast<int>(amp) / 14, 8, std::max(8, inner_h / 3));
            int scan_y = (s_xz_state == XiaozhiState::Thinking)
                             ? (static_cast<int>(static_cast<float>(inner_h / 5) *
                                                 std::sinf(static_cast<float>(s_frame_cnt) * 0.24f)) / 4) * 4
                             : 0;
            int by = std::clamp((inner_h - bar_h) / 2 + scan_y, 2, std::max(2, inner_h - bar_h - 2));
            set_visible(eye.pupil, true);
            set_geom(eye.pupil, eye.pupil_g, (inner_w - bar_w) / 2, by, bar_w, bar_h);

            if (open_enough && inner_h > 36) {
                int s1_w = std::clamp(inner_w / 3, 14, 40);
                set_visible(eye.shine1, true);
                set_geom(eye.shine1, eye.shine1_g, 8, 6, s1_w, 4);
            } else {
                set_visible(eye.shine1, false);
            }
        } else {
            set_visible(eye.pupil, false);
            set_visible(eye.shine1, false);
        }
    } else if (style == kStyleMinimal) {
        set_visible(eye.pupil, false);
        set_visible(eye.shine2, false);
        set_visible(eye.blush, false);
        if (open_enough) {
            int s1 = std::clamp(min_dim / 6, 10, 22);
            set_visible(eye.shine1, true);
            set_geom(eye.shine1, eye.shine1_g, w / 4, h / 5, s1, s1);
        } else {
            set_visible(eye.shine1, false);
        }
    } else if (style == kStyleMecha) {
        set_visible(eye.blush, false);
        if (inner_w > 20 && inner_h > 14) {
            int slit_w = std::max(16, inner_w - 14);
            int slit_h = std::clamp(std::max(10, inner_h / 4) + static_cast<int>(amp) / 10,
                                    8, std::max(8, inner_h - 10));
            set_visible(eye.pupil, true);
            set_geom(eye.pupil, eye.pupil_g,
                     (inner_w - slit_w) / 2, (inner_h - slit_h) / 2, slit_w, slit_h);

            if (open_enough && inner_h > 36) {
                int s1_w = std::clamp(inner_w / 3, 16, 44);
                set_visible(eye.shine1, true);
                set_geom(eye.shine1, eye.shine1_g, 8, 6, s1_w, 4);
                set_visible(eye.shine2, true);
                set_geom(eye.shine2, eye.shine2_g, inner_w - 18, inner_h - 10, 10, 4);
            } else {
                set_visible(eye.shine1, false);
                set_visible(eye.shine2, false);
            }
        } else {
            set_visible(eye.pupil, false);
            set_visible(eye.shine1, false);
            set_visible(eye.shine2, false);
        }
    } else {
        // Style 0: Vector / Robot
        set_visible(eye.pupil, false);
        set_visible(eye.blush, false);
        if (open_enough) {
            int s1 = std::clamp(min_dim / 5, 14, 28);
            int s2 = std::clamp((s1 * 42) / 100, 7, 12);
            int sx = w / 5;
            int sy = h / 6;
            set_visible(eye.shine1, true);
            set_geom(eye.shine1, eye.shine1_g, sx, sy, s1, s1);
            set_visible(eye.shine2, true);
            set_geom(eye.shine2, eye.shine2_g, sx + s1 - 2, sy + s1 + 4, s2, s2);
        } else {
            set_visible(eye.shine1, false);
            set_visible(eye.shine2, false);
        }
    }

    // Eyelids sit on s_root above eye.body so they shutter cleanly across borders
    if (top_lid <= 0) {
        set_visible(eye.lid_top, false);
    } else {
        set_visible(eye.lid_top, true);
        set_geom(eye.lid_top, eye.lid_top_g, ex - 3, ey - 3, w + 6, top_lid + 4);
    }

    if (bot_lid <= 0) {
        set_visible(eye.lid_bot, false);
    } else {
        set_visible(eye.lid_bot, true);
        set_geom(eye.lid_bot, eye.lid_bot_g, ex - 3, ey + h - bot_lid - 1, w + 6, bot_lid + 4);
    }
}

void anim_tick_cb(lv_timer_t* /*t*/) {
    if (!s_root || lv_scr_act() != s_root) return;
    const int64_t t_ms = now_ms();
    ++s_frame_cnt;

    // Backup PTT hold check in case LV_EVENT_PRESSING pauses when finger is completely still
    if (s_touch_down && !s_touch_swiped && !s_touch_moved && !s_ptt_started &&
        (t_ms - s_press_ms) >= kPttHoldMs) {
        cancel_single_tap_timer();
        s_last_eye_tap_ms = 0;
        s_ptt_started = true;
        xiaozhi_on_touch_press();
    }

    if (s_emotion != XiaozhiEmotion::Neutral && s_emotion_until_ms > 0 && t_ms >= s_emotion_until_ms) {
        s_emotion = XiaozhiEmotion::Neutral;
        s_emotion_until_ms = 0;
    }

    // 1. Random blinking (honors blink_enabled)
    float blink_close = 0.0f;
    if (!s_cfg.blink_enabled) {
        s_blink_start_ms = 0;
        s_next_blink_ms = 0;
    } else {
        if (s_next_blink_ms == 0) {
            s_next_blink_ms = t_ms + rand_range(2800, 5500);
        }
        if (t_ms >= s_next_blink_ms && s_blink_start_ms == 0) {
            s_blink_start_ms = t_ms;
        }
        if (s_blink_start_ms > 0) {
            int64_t dt = t_ms - s_blink_start_ms;
            if (dt < 90) {
                blink_close = static_cast<float>(dt) / 90.0f;
            } else if (dt < 190) {
                blink_close = 1.0f - static_cast<float>(dt - 90) / 100.0f;
            } else {
                s_blink_start_ms = 0;
                s_next_blink_ms = t_ms + rand_range(3000, 6200);
                blink_close = 0.0f;
            }
        }
    }

    // 2. Natural gaze (honors gaze_enabled)
    const bool state_changed = (s_xz_state != s_prev_xz_state);
    if (!s_cfg.gaze_enabled) {
        s_target_gaze_x = 0.0f;
        s_target_gaze_y = 0.0f;
        s_gaze_x = 0.0f;
        s_gaze_y = 0.0f;
    } else if (s_xz_state == XiaozhiState::Thinking) {
        if (state_changed || t_ms >= s_next_gaze_ms) {
            static constexpr float kThinkX[4] = {-12.0f, 0.0f, 12.0f, 0.0f};
            s_think_step = state_changed ? 0 : static_cast<uint8_t>((s_think_step + 1) % 4);
            s_target_gaze_x = kThinkX[s_think_step];
            s_target_gaze_y = -16.0f;
            s_gaze_x = s_target_gaze_x;
            s_gaze_y = s_target_gaze_y;
            s_next_gaze_ms = t_ms + 1200;
        }
    } else if (s_xz_state == XiaozhiState::Listening || s_xz_state == XiaozhiState::Speaking) {
        s_target_gaze_x = 0.0f;
        s_target_gaze_y = 0.0f;
        s_gaze_x += (s_target_gaze_x - s_gaze_x) * 0.25f;
        s_gaze_y += (s_target_gaze_y - s_gaze_y) * 0.25f;
    } else {
        if (state_changed) {
            s_next_gaze_ms = t_ms + rand_range(2500, 5500);
        } else if (t_ms >= s_next_gaze_ms) {
            s_next_gaze_ms = t_ms + rand_range(2500, 5500);
            int r = static_cast<int>(rand_range(0, 4));
            if (r == 0) {
                s_target_gaze_x = -20.0f;
                s_target_gaze_y = -4.0f;
            } else if (r == 1) {
                s_target_gaze_x = 20.0f;
                s_target_gaze_y = -4.0f;
            } else if (r == 2) {
                s_target_gaze_x = 0.0f;
                s_target_gaze_y = -10.0f;
            } else {
                s_target_gaze_x = 0.0f;
                s_target_gaze_y = 0.0f;
            }
        }
        s_gaze_x += (s_target_gaze_x - s_gaze_x) * 0.25f;
        s_gaze_y += (s_target_gaze_y - s_gaze_y) * 0.25f;
    }
    s_prev_xz_state = s_xz_state;

    // 3. Audio amplitude reactivity during Speaking (quantized for eyes to avoid per-frame full redraw)
    uint8_t amp = (s_xz_state == XiaozhiState::Speaking) ? board_audio_get_playback_level() : 0;
    int eye_amp = (static_cast<int>(amp) / 25) * 25;
    int amp_boost = (eye_amp * 16) / 100;

    // 4. Base geometry from EyesConfig
    const int base_w = static_cast<int>(s_cfg.eye_w);
    const int base_h = static_cast<int>(s_cfg.eye_h);
    const int gap = static_cast<int>(s_cfg.eye_gap);
    const int left_cx = 240 - gap / 2 - base_w / 2;
    const int right_cx = 240 + gap / 2 + base_w / 2;

    int w_l = base_w;
    int w_r = base_w;
    int h_l = base_h;
    int h_r = base_h;
    int top_lid_l = 0;
    int top_lid_r = 0;
    int bot_lid_l = 0;
    int bot_lid_r = 0;

    // Minimal Calm subtle idle breathing pulse
    if (s_cfg.style == kStyleMinimal && s_xz_state == XiaozhiState::Idle &&
        s_emotion == XiaozhiEmotion::Neutral) {
        int breath = static_cast<int>(4.0f * std::sinf(static_cast<float>(s_frame_cnt) * 0.06f));
        h_l = std::clamp(h_l + breath, 64, 198);
        h_r = h_l;
    }

    if (s_xz_state == XiaozhiState::Listening) {
        w_l = w_r = std::min(182, base_w + 10);
        h_l = h_r = std::min(200, base_h + 12);
    } else if (s_xz_state == XiaozhiState::Speaking) {
        h_l = h_r = std::clamp(base_h - 6 + amp_boost, 60, 202);
        bot_lid_l = bot_lid_r = (h_l * 18) / 100 + (eye_amp / 6);
    }

    switch (s_emotion) {
        case XiaozhiEmotion::Happy:
        case XiaozhiEmotion::Laughing:
            bot_lid_l = bot_lid_r = (h_l * 45) / 100;
            break;
        case XiaozhiEmotion::Loving:
            w_l = w_r = std::min(182, w_l + 8);
            bot_lid_l = bot_lid_r = (h_l * 30) / 100;
            break;
        case XiaozhiEmotion::Winking:
            h_r = std::max(14, base_h / 8);
            bot_lid_l = (h_l * 24) / 100;
            break;
        case XiaozhiEmotion::Surprised:
            w_l = w_r = std::min(184, w_l + 12);
            h_l = h_r = std::min(204, h_l + 18);
            break;
        case XiaozhiEmotion::Sleepy:
            top_lid_l = top_lid_r = (h_l * 52) / 100;
            break;
        case XiaozhiEmotion::Sad:
            top_lid_l = top_lid_r = (h_l * 36) / 100;
            break;
        case XiaozhiEmotion::Angry:
            top_lid_l = top_lid_r = (h_l * 42) / 100;
            break;
        case XiaozhiEmotion::Confused:
            top_lid_l = (h_l * 28) / 100;
            h_r = std::min(202, h_r + 10);
            break;
        case XiaozhiEmotion::Cool:
            top_lid_l = top_lid_r = (h_l * 38) / 100;
            bot_lid_l = bot_lid_r = (h_l * 22) / 100;
            break;
        default:
            if (ui_lcd_is_night_mode() && s_xz_state == XiaozhiState::Idle) {
                top_lid_l = top_lid_r = (h_l * 26) / 100;
            }
            break;
    }

    if (blink_close > 0.01f) {
        h_l = std::max(12, static_cast<int>(static_cast<float>(h_l) * (1.0f - blink_close * 0.92f)));
        h_r = std::max(12, static_cast<int>(static_cast<float>(h_r) * (1.0f - blink_close * 0.92f)));
        if (h_l < 30) {
            top_lid_l = bot_lid_l = 0;
        }
        if (h_r < 30) {
            top_lid_r = bot_lid_r = 0;
        }
    }

    const uint32_t eye_hex = pick_eye_color(s_xz_state, s_emotion);
    if (s_style_dirty || s_cfg.bg_color != s_applied_bg_hex) {
        lv_obj_set_style_bg_color(s_root, lv_color_hex(s_cfg.bg_color), 0);
        apply_chrome_contrast(s_cfg.bg_color);
    }
    if (s_style_dirty || eye_hex != s_applied_eye_hex || s_cfg.style != s_applied_style ||
        s_cfg.glow_level != s_applied_glow || s_cfg.bg_color != s_applied_bg_hex) {
        apply_eye_theme(s_eye_l, s_cfg.style, eye_hex, s_cfg.bg_color, s_cfg.glow_level);
        apply_eye_theme(s_eye_r, s_cfg.style, eye_hex, s_cfg.bg_color, s_cfg.glow_level);
        s_applied_eye_hex = eye_hex;
        s_applied_style = s_cfg.style;
        s_applied_glow = s_cfg.glow_level;
        s_applied_bg_hex = s_cfg.bg_color;
        s_style_dirty = false;
    }

    const bool show_blush = (s_cfg.style == kStyleKawaii) &&
                            (s_emotion == XiaozhiEmotion::Happy ||
                             s_emotion == XiaozhiEmotion::Laughing ||
                             s_emotion == XiaozhiEmotion::Loving);
    const int gx = static_cast<int>(s_gaze_x);
    const int gy = static_cast<int>(s_gaze_y);

    layout_single_eye(s_eye_l, true, left_cx, kEyeCenterY, w_l, h_l,
                      top_lid_l, bot_lid_l, gx, gy, static_cast<uint8_t>(eye_amp), show_blush);
    layout_single_eye(s_eye_r, false, right_cx, kEyeCenterY, w_r, h_r,
                      top_lid_r, bot_lid_r, gx, gy, static_cast<uint8_t>(eye_amp), show_blush);

    if (s_cfg.show_voice_fx && s_xz_state == XiaozhiState::Listening) {
        int span_w = (right_cx - left_cx) + base_w + 64;
        int hw = std::clamp(span_w, 260, 456);
        int hh = std::clamp(base_h + 68, 150, 256);
        set_visible(s_halo, true);
        set_geom(s_halo, s_halo_g, 240 - hw / 2, kEyeCenterY - hh / 2, hw, hh);
        if (s_halo_color != s_cfg.listen_color) {
            lv_obj_set_style_border_color(s_halo, lv_color_hex(s_cfg.listen_color), 0);
            s_halo_color = s_cfg.listen_color;
        }
        if (s_halo_opa != LV_OPA_70) {
            lv_obj_set_style_border_opa(s_halo, LV_OPA_70, 0);
            s_halo_opa = LV_OPA_70;
        }
    } else {
        set_visible(s_halo, false);
    }

    // 5-Bar Equalizer (100x32px max dirty rect, zero shadow blur)
    const bool show_eq = s_cfg.show_voice_fx &&
                         (s_xz_state == XiaozhiState::Speaking ||
                          s_xz_state == XiaozhiState::Listening ||
                          s_xz_state == XiaozhiState::Thinking);
    if (show_eq) {
        static constexpr float kSpeakPhase[kEqBarCount] = {0.0f, 0.9f, 1.8f, 2.7f, 3.6f};
        static constexpr float kSpeakWeight[kEqBarCount] = {0.65f, 0.92f, 1.0f, 0.90f, 0.68f};
        const float t_f = static_cast<float>(s_frame_cnt);
        const int chase_idx = static_cast<int>((s_frame_cnt / 2U) % static_cast<uint32_t>(kEqBarCount));

        for (int i = 0; i < kEqBarCount; ++i) {
            if (!s_eq_bars[i]) continue;
            int bh = 8;
            uint32_t col = eye_hex;
            lv_opa_t opa = LV_OPA_COVER;

            if (s_xz_state == XiaozhiState::Speaking) {
                float wave = 0.55f + 0.45f * std::sinf(t_f * 0.55f + kSpeakPhase[i]);
                float scaled = (static_cast<float>(amp) * kSpeakWeight[i] * wave) / 100.0f;
                bh = std::clamp(6 + static_cast<int>(scaled * 26.0f), 6, 32);
                col = s_now_playing ? 0x34D399U : eye_hex;
            } else if (s_xz_state == XiaozhiState::Listening) {
                float s = 0.5f + 0.5f * std::sinf(t_f * 0.34f + static_cast<float>(i) * 0.85f);
                bh = std::clamp(8 + static_cast<int>(s * 18.0f), 8, 26);
                col = s_cfg.listen_color;
            } else {
                // Thinking: 3-bar chase
                int dist = (i - chase_idx + kEqBarCount) % kEqBarCount;
                if (dist == 0) {
                    bh = 22;
                    opa = LV_OPA_COVER;
                } else if (dist == 1 || dist == kEqBarCount - 1) {
                    bh = 14;
                    opa = LV_OPA_70;
                } else {
                    bh = 8;
                    opa = LV_OPA_30;
                }
                col = s_cfg.think_color;
            }
            bh = (bh + 1) & ~1;
            int bx = kEqStartX + i * (kEqBarW + kEqBarGap);
            int by = kEqCenterY - bh / 2;
            set_visible(s_eq_bars[i], true);
            set_geom(s_eq_bars[i], s_eq_g[i], bx, by, kEqBarW, bh);
            if (s_eq_color[i] != col) {
                lv_obj_set_style_bg_color(s_eq_bars[i], lv_color_hex(col), 0);
                s_eq_color[i] = col;
            }
            if (s_eq_opa[i] != opa) {
                lv_obj_set_style_bg_opa(s_eq_bars[i], opa, 0);
                s_eq_opa[i] = opa;
            }
        }
    } else {
        for (int i = 0; i < kEqBarCount; ++i) {
            set_visible(s_eq_bars[i], false);
        }
    }

    // Ambient 3px Edge Frame
    bool show_edge = false;
    uint32_t edge_col = 0x38BDF8;
    lv_opa_t edge_opa = LV_OPA_COVER;
    ui_lcd_compute_ambient_edge(s_xz_state, s_cfg.listen_color, s_cfg.think_color,
                                &show_edge, &edge_col, &edge_opa);
    s_edge.apply(show_edge, edge_col, edge_opa);

    update_contextual_hint(t_ms);
    sync_chrome_visibility();
}

void create_eye_parts(lv_obj_t* parent, EyeParts& out) {
    out.body = lv_obj_create(parent);
    lv_obj_set_size(out.body, s_cfg.eye_w, s_cfg.eye_h);
    lv_obj_set_style_bg_color(out.body, lv_color_hex(s_cfg.idle_color), 0);
    lv_obj_set_style_bg_opa(out.body, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(out.body, s_cfg.eye_radius, 0);
    lv_obj_set_style_border_width(out.body, 0, 0);
    lv_obj_set_style_pad_all(out.body, 0, 0);
    lv_obj_set_style_shadow_width(out.body, 0, 0);
    lv_obj_clear_flag(out.body, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    out.pupil = lv_obj_create(out.body);
    lv_obj_set_size(out.pupil, 40, 40);
    lv_obj_set_style_border_width(out.pupil, 0, 0);
    lv_obj_set_style_pad_all(out.pupil, 0, 0);
    lv_obj_clear_flag(out.pupil, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(out.pupil, LV_OBJ_FLAG_HIDDEN);

    out.shine1 = lv_obj_create(out.body);
    lv_obj_set_size(out.shine1, 24, 24);
    lv_obj_set_style_radius(out.shine1, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(out.shine1, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(out.shine1, LV_OPA_70, 0);
    lv_obj_set_style_border_width(out.shine1, 0, 0);
    lv_obj_clear_flag(out.shine1, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    out.shine2 = lv_obj_create(out.body);
    lv_obj_set_size(out.shine2, 10, 10);
    lv_obj_set_style_radius(out.shine2, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(out.shine2, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(out.shine2, LV_OPA_50, 0);
    lv_obj_set_style_border_width(out.shine2, 0, 0);
    lv_obj_clear_flag(out.shine2, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    out.lid_top = lv_obj_create(parent);
    lv_obj_set_size(out.lid_top, s_cfg.eye_w + 6, 0);
    lv_obj_set_style_bg_color(out.lid_top, lv_color_hex(s_cfg.bg_color), 0);
    lv_obj_set_style_bg_opa(out.lid_top, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(out.lid_top, 12, 0);
    lv_obj_set_style_border_width(out.lid_top, 0, 0);
    lv_obj_clear_flag(out.lid_top, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(out.lid_top, LV_OBJ_FLAG_HIDDEN);

    out.lid_bot = lv_obj_create(parent);
    lv_obj_set_size(out.lid_bot, s_cfg.eye_w + 6, 0);
    lv_obj_set_style_bg_color(out.lid_bot, lv_color_hex(s_cfg.bg_color), 0);
    lv_obj_set_style_bg_opa(out.lid_bot, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(out.lid_bot, 42, 0);
    lv_obj_set_style_border_width(out.lid_bot, 0, 0);
    lv_obj_clear_flag(out.lid_bot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(out.lid_bot, LV_OBJ_FLAG_HIDDEN);

    out.blush = lv_obj_create(parent);
    lv_obj_set_size(out.blush, 38, 14);
    lv_obj_set_style_radius(out.blush, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(out.blush, lv_color_hex(0xFB7185), 0);
    lv_obj_set_style_bg_opa(out.blush, LV_OPA_60, 0);
    lv_obj_set_style_border_width(out.blush, 0, 0);
    lv_obj_clear_flag(out.blush, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(out.blush, LV_OBJ_FLAG_HIDDEN);
}

}  // namespace

lv_obj_t* screen_eyes_create(void) {
    s_root = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(s_cfg.bg_color), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_text_font(s_root, &vn_font_16, 0);
    lv_obj_set_style_text_color(s_root, lv_color_hex(0xE2E8F0), 0);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_root, on_root_event, LV_EVENT_ALL, nullptr);

    // Ambient 3px edge strips
    s_edge.create(s_root);

    // Top bar (non-overlapping clock left + clickable QR badge right)
    s_lbl_clock = lv_label_create(s_root);
    lv_label_set_text(s_lbl_clock, "--:--");
    lv_obj_set_size(s_lbl_clock, 80, 22);
    lv_label_set_long_mode(s_lbl_clock, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(s_lbl_clock, lv_color_hex(0x64748B), 0);
    lv_obj_align(s_lbl_clock, LV_ALIGN_TOP_LEFT, 16, 12);

    s_lbl_badge = lv_label_create(s_root);
    lv_label_set_text(s_lbl_badge, "NUC • AI");
    lv_obj_set_size(s_lbl_badge, 340, 26);
    lv_label_set_long_mode(s_lbl_badge, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(s_lbl_badge, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(s_lbl_badge, lv_color_hex(0x64748B), 0);
    lv_obj_align(s_lbl_badge, LV_ALIGN_TOP_RIGHT, -16, 12);
    lv_obj_add_flag(s_lbl_badge, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_lbl_badge, on_badge_tap, LV_EVENT_CLICKED, nullptr);

    // Listening pulse ring behind eyes
    s_halo_g = {};
    s_halo_color = 0xFFFFFFFFU;
    s_halo_opa = 0;
    s_halo = lv_obj_create(s_root);
    lv_obj_set_style_bg_opa(s_halo, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_halo, 4, 0);
    lv_obj_set_style_border_color(s_halo, lv_color_hex(s_cfg.listen_color), 0);
    lv_obj_set_style_radius(s_halo, 64, 0);
    lv_obj_clear_flag(s_halo, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_halo, LV_OBJ_FLAG_HIDDEN);

    // Expressive Left & Right Eyes
    s_eye_l = {};
    s_eye_r = {};
    create_eye_parts(s_root, s_eye_l);
    create_eye_parts(s_root, s_eye_r);
    s_style_dirty = true;
    apply_eye_theme(s_eye_l, s_cfg.style, s_cfg.idle_color, s_cfg.bg_color, s_cfg.glow_level);
    apply_eye_theme(s_eye_r, s_cfg.style, s_cfg.idle_color, s_cfg.bg_color, s_cfg.glow_level);
    int left_cx = 240 - static_cast<int>(s_cfg.eye_gap) / 2 - static_cast<int>(s_cfg.eye_w) / 2;
    int right_cx = 240 + static_cast<int>(s_cfg.eye_gap) / 2 + static_cast<int>(s_cfg.eye_w) / 2;
    layout_single_eye(s_eye_l, true, left_cx, kEyeCenterY, s_cfg.eye_w, s_cfg.eye_h, 0, 0, 0, 0, 0, false);
    layout_single_eye(s_eye_r, false, right_cx, kEyeCenterY, s_cfg.eye_w, s_cfg.eye_h, 0, 0, 0, 0, 0, false);

    // 5-Bar Equalizer
    for (int i = 0; i < kEqBarCount; ++i) {
        s_eq_g[i] = {};
        s_eq_color[i] = 0xFFFFFFFFU;
        s_eq_opa[i] = LV_OPA_COVER;
        s_eq_bars[i] = lv_obj_create(s_root);
        lv_obj_set_size(s_eq_bars[i], kEqBarW, 10);
        lv_obj_set_pos(s_eq_bars[i], kEqStartX + i * (kEqBarW + kEqBarGap), kEqCenterY - 5);
        lv_obj_set_style_radius(s_eq_bars[i], 6, 0);
        lv_obj_set_style_bg_color(s_eq_bars[i], lv_color_hex(s_cfg.speak_color), 0);
        lv_obj_set_style_bg_opa(s_eq_bars[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_eq_bars[i], 0, 0);
        lv_obj_set_style_pad_all(s_eq_bars[i], 0, 0);
        lv_obj_set_style_shadow_width(s_eq_bars[i], 0, 0);
        lv_obj_clear_flag(s_eq_bars[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(s_eq_bars[i], LV_OBJ_FLAG_HIDDEN);
    }

    // Bottom 1-line subtitle (STT/TTS)
    XiaozhiDeviceInfo init_info = {};
    s_last_act_pending = has_pending_activation(&init_info);
    if (s_last_act_pending) {
        std::snprintf(s_last_act_code, sizeof(s_last_act_code), "%s", init_info.activation_code);
    } else {
        s_last_act_code[0] = '\0';
    }
    format_idle_subtitle(s_last_idle_sub, sizeof(s_last_idle_sub));
    s_lbl_sub = lv_label_create(s_root);
    lv_label_set_text(s_lbl_sub, s_last_idle_sub);
    lv_label_set_long_mode(s_lbl_sub, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_size(s_lbl_sub, 440, 24);
    lv_obj_set_style_text_align(s_lbl_sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_lbl_sub, lv_color_hex(0xCBD5E1), 0);
    lv_obj_align(s_lbl_sub, LV_ALIGN_BOTTOM_MID, 0, -56);

    // Bottom hint (rotates contextual hints when Idle > 15s; hidden when s_btn_abort is visible)
    s_idle_since_ms = now_ms();
    s_last_hint_idx = 0xFFU;
    s_lbl_hint = lv_label_create(s_root);
    lv_label_set_text(s_lbl_hint, "Vuốt ngang: Đồng hồ & Cửa • Vuốt lên: Nhanh");
    lv_obj_set_size(s_lbl_hint, 440, 22);
    lv_label_set_long_mode(s_lbl_hint, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(s_lbl_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_lbl_hint, lv_color_hex(0x475569), 0);
    lv_obj_align(s_lbl_hint, LV_ALIGN_BOTTOM_MID, 0, -18);

    // Floating barge-in / Stop Music button while AI is speaking
    s_btn_abort = lv_btn_create(s_root);
    lv_obj_set_size(s_btn_abort, 160, 38);
    lv_obj_set_style_radius(s_btn_abort, 19, 0);
    lv_obj_set_style_pad_all(s_btn_abort, 0, 0);
    lv_obj_set_style_shadow_width(s_btn_abort, 0, 0);
    lv_obj_set_style_bg_color(s_btn_abort, lv_color_hex(0xDC2626), 0);
    lv_obj_align(s_btn_abort, LV_ALIGN_BOTTOM_MID, 0, -10);
    lv_obj_add_event_cb(s_btn_abort, on_abort_tap, LV_EVENT_CLICKED, nullptr);
    s_lbl_abort = lv_label_create(s_btn_abort);
    lv_label_set_text(s_lbl_abort, "Ngắt lời AI");
    lv_obj_center(s_lbl_abort);
    lv_obj_add_flag(s_btn_abort, LV_OBJ_FLAG_HIDDEN);

    sync_chrome_visibility();

    s_anim_timer = lv_timer_create(anim_tick_cb, 70, nullptr);
    return s_root;
}

void screen_eyes_apply_config(const EyesConfig* cfg) {
    if (!cfg) return;
    EyesConfig sanitized = *cfg;
    sanitized.style = (sanitized.style <= kStyleMecha) ? sanitized.style : kStyleVector;
    sanitized.bg_color &= 0x00FFFFFFU;
    sanitized.idle_color &= 0x00FFFFFFU;
    sanitized.listen_color &= 0x00FFFFFFU;
    sanitized.speak_color &= 0x00FFFFFFU;
    sanitized.think_color &= 0x00FFFFFFU;
    sanitized.eye_w = std::clamp<uint16_t>(sanitized.eye_w, 70, 170);
    sanitized.eye_h = std::clamp<uint16_t>(sanitized.eye_h, 70, 190);
    sanitized.eye_radius = std::clamp<uint8_t>(sanitized.eye_radius, 4, 85);
    sanitized.eye_gap = std::clamp<uint8_t>(sanitized.eye_gap, 20, 120);
    sanitized.glow_level = std::clamp<uint8_t>(sanitized.glow_level, 0, 100);
    s_cfg = sanitized;
    s_style_dirty = true;

    if (!s_root) return;
    lv_obj_set_style_bg_color(s_root, lv_color_hex(s_cfg.bg_color), 0);
    apply_chrome_contrast(s_cfg.bg_color);
    if (!s_cfg.gaze_enabled) {
        s_target_gaze_x = 0.0f;
        s_target_gaze_y = 0.0f;
    }
    if (!s_cfg.blink_enabled) {
        s_blink_start_ms = 0;
        s_next_blink_ms = 0;
    }
    sync_chrome_visibility();

    // Immediately apply theme + geometry even if currently on dashboard screen
    uint32_t eye_hex = pick_eye_color(s_xz_state, s_emotion);
    apply_eye_theme(s_eye_l, s_cfg.style, eye_hex, s_cfg.bg_color, s_cfg.glow_level);
    apply_eye_theme(s_eye_r, s_cfg.style, eye_hex, s_cfg.bg_color, s_cfg.glow_level);
    s_applied_eye_hex = eye_hex;
    s_applied_style = s_cfg.style;
    s_applied_glow = s_cfg.glow_level;
    s_applied_bg_hex = s_cfg.bg_color;
    s_style_dirty = false;

    int left_cx = 240 - static_cast<int>(s_cfg.eye_gap) / 2 - static_cast<int>(s_cfg.eye_w) / 2;
    int right_cx = 240 + static_cast<int>(s_cfg.eye_gap) / 2 + static_cast<int>(s_cfg.eye_w) / 2;
    layout_single_eye(s_eye_l, true, left_cx, kEyeCenterY, s_cfg.eye_w, s_cfg.eye_h, 0, 0, 0, 0, 0, false);
    layout_single_eye(s_eye_r, false, right_cx, kEyeCenterY, s_cfg.eye_w, s_cfg.eye_h, 0, 0, 0, 0, 0, false);
}

void screen_eyes_set_state(XiaozhiState state, const char* subtitle) {
    const XiaozhiState prev = s_xz_state;
    s_xz_state = state;
    if (state == XiaozhiState::Idle && prev != XiaozhiState::Idle) {
        s_idle_since_ms = now_ms();
        s_last_hint_idx = 0xFFU;
    }
    if (!s_lbl_sub) return;

    if (state != XiaozhiState::Speaking) {
        if (s_now_playing) {
            s_now_playing = false;
            s_now_playing_title[0] = '\0';
            apply_chrome_contrast(s_cfg.bg_color);
            if (s_lbl_abort) lv_label_set_text(s_lbl_abort, "Ngắt lời AI");
        }
    } else if (subtitle && subtitle[0] != '\0') {
        char np_buf[160] = {};
        if (detect_now_playing_text(subtitle, np_buf, sizeof(np_buf))) {
            s_now_playing = true;
            std::snprintf(s_now_playing_title, sizeof(s_now_playing_title), "%s", np_buf);
            apply_chrome_contrast(s_cfg.bg_color);
            if (s_lbl_abort) lv_label_set_text(s_lbl_abort, "Dừng nhạc");
            s_has_custom_sub = true;
            lv_label_set_text(s_lbl_sub, s_now_playing_title);
            sync_chrome_visibility();
            return;
        }
    }

    sync_chrome_visibility();

    if (state == XiaozhiState::Speaking && s_now_playing && s_now_playing_title[0] != '\0') {
        // Preserve Now Playing bar while music keeps streaming
        lv_label_set_text(s_lbl_sub, s_now_playing_title);
        return;
    }

    if (subtitle && subtitle[0] != '\0') {
        s_has_custom_sub = true;
        lv_label_set_text(s_lbl_sub, subtitle);
    } else {
        s_has_custom_sub = false;
        switch (state) {
            case XiaozhiState::Listening:
                lv_label_set_text(s_lbl_sub, "Đang nghe bạn nói...");
                break;
            case XiaozhiState::Thinking:
                lv_label_set_text(s_lbl_sub, "Đang suy nghĩ...");
                break;
            case XiaozhiState::Speaking:
                lv_label_set_text(s_lbl_sub, "Đang trả lời...");
                break;
            case XiaozhiState::Error:
                lv_label_set_text(s_lbl_sub, "Mất kết nối Xiaozhi AI");
                break;
            default:
                format_idle_subtitle(s_last_idle_sub, sizeof(s_last_idle_sub));
                lv_label_set_text(s_lbl_sub, s_last_idle_sub);
                break;
        }
    }
}

void screen_eyes_set_emotion(XiaozhiEmotion emotion) {
    s_emotion = emotion;
    s_emotion_until_ms = (emotion == XiaozhiEmotion::Neutral) ? 0 : (now_ms() + 8000);
}

void screen_eyes_test_emotion(XiaozhiEmotion emotion, uint32_t duration_ms) {
    s_emotion = emotion;
    if (emotion == XiaozhiEmotion::Neutral) {
        s_emotion_until_ms = 0;
    } else {
        uint32_t dur = std::clamp<uint32_t>(duration_ms, 500U, 30000U);
        s_emotion_until_ms = now_ms() + static_cast<int64_t>(dur);
    }
}

void screen_eyes_update_status(const DoorStatus* status, const BatteryStatus* batt) {
    if (!s_lbl_clock || !s_lbl_badge) return;

    if (s_xz_state == XiaozhiState::Idle && s_lbl_sub) {
        XiaozhiDeviceInfo info = {};
        const bool act_pending = has_pending_activation(&info);
        const bool act_changed = (act_pending != s_last_act_pending) ||
                                 (act_pending && std::strcmp(info.activation_code, s_last_act_code) != 0);
        if (act_changed) {
            s_has_custom_sub = false;
            s_last_act_pending = act_pending;
            if (act_pending) {
                std::snprintf(s_last_act_code, sizeof(s_last_act_code), "%s", info.activation_code);
            } else {
                s_last_act_code[0] = '\0';
            }
        }
        if (!s_has_custom_sub) {
            char fresh_idle[128];
            format_idle_subtitle(fresh_idle, sizeof(fresh_idle));
            if (std::strcmp(fresh_idle, s_last_idle_sub) != 0) {
                std::snprintf(s_last_idle_sub, sizeof(s_last_idle_sub), "%s", fresh_idle);
                lv_label_set_text(s_lbl_sub, s_last_idle_sub);
            }
        }
    }

    if (status) {
        const char* t = std::strchr(status->rtc_iso, 'T');
        if (t && std::strlen(t + 1) >= 5) {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%.5s", t + 1);
            lv_label_set_text(s_lbl_clock, buf);
        }
        char pill[64];
        std::snprintf(pill, sizeof(pill), "%s %s %s %u%%",
                      status->hub_online ? "NUC" : "NO-NUC",
                      status->xiaozhi_connected ? "• AI" : "• --",
                      status->wake_word_active ? "• WW" : "",
                      batt ? static_cast<unsigned>(batt->percent) : 100U);
        lv_label_set_text(s_lbl_badge, pill);
    }
}

void screen_eyes_on_door_event(DoorUiEvent evt, const char* actor, const char* detail) {
    if (evt == DoorUiEvent::UnlockOk || evt == DoorUiEvent::FaceMatched) {
        screen_eyes_set_emotion(XiaozhiEmotion::Happy);
    } else if (evt == DoorUiEvent::UnlockDenied || evt == DoorUiEvent::FaceDenied) {
        screen_eyes_set_emotion(XiaozhiEmotion::Angry);
    } else if (evt == DoorUiEvent::DoorbellRung) {
        screen_eyes_set_emotion(XiaozhiEmotion::Surprised);
    }
    if (s_lbl_sub && (actor || detail)) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "%s: %s", actor ? actor : "", detail ? detail : "");
        s_has_custom_sub = true;
        lv_label_set_text(s_lbl_sub, buf);
    }
}
