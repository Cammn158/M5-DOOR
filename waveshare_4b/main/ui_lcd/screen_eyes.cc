#include "screen_eyes.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "esp_random.h"
#include "esp_timer.h"
#include "ui_lcd_bridge.h"
#include "vn_font_16.h"

namespace {

constexpr uint32_t kColorBg = 0x030712;
constexpr uint32_t kColorCyan = 0x38BDF8;
constexpr uint32_t kColorListen = 0x22D3EE;
constexpr uint32_t kColorGreen = 0x22C55E;
constexpr uint32_t kColorAmber = 0xF59E0B;
constexpr uint32_t kColorRed = 0xEF4444;
constexpr uint32_t kColorPink = 0xF472B6;
constexpr uint32_t kColorPurple = 0xA78BFA;

constexpr int kEyeW = 122;
constexpr int kEyeH = 148;
constexpr int kLeftCenterX = 152;
constexpr int kRightCenterX = 328;
constexpr int kEyeCenterY = 224;

lv_obj_t* s_root = nullptr;
lv_obj_t* s_halo = nullptr;
lv_obj_t* s_eye_l = nullptr;
lv_obj_t* s_eye_r = nullptr;
lv_obj_t* s_shine_l = nullptr;
lv_obj_t* s_shine_r = nullptr;
lv_obj_t* s_lid_top_l = nullptr;
lv_obj_t* s_lid_top_r = nullptr;
lv_obj_t* s_lid_bot_l = nullptr;
lv_obj_t* s_lid_bot_r = nullptr;
lv_obj_t* s_voice_bar = nullptr;
lv_obj_t* s_lbl_clock = nullptr;
lv_obj_t* s_lbl_badge = nullptr;
lv_obj_t* s_lbl_sub = nullptr;
lv_obj_t* s_lbl_hint = nullptr;
lv_obj_t* s_btn_abort = nullptr;
lv_timer_t* s_anim_timer = nullptr;

XiaozhiState s_xz_state = XiaozhiState::Idle;
XiaozhiEmotion s_emotion = XiaozhiEmotion::Neutral;
int64_t s_emotion_until_ms = 0;

// Smooth animation state
float s_gaze_x = 0.0f;
float s_gaze_y = 0.0f;
float s_target_gaze_x = 0.0f;
float s_target_gaze_y = 0.0f;
int64_t s_next_blink_ms = 0;
int64_t s_blink_start_ms = 0;
int64_t s_next_gaze_ms = 0;
uint32_t s_frame_cnt = 0;

int64_t now_ms() { return esp_timer_get_time() / 1000LL; }

uint32_t rand_range(uint32_t lo, uint32_t hi) {
    if (hi <= lo) return lo;
    return lo + (esp_random() % (hi - lo + 1));
}

void on_screen_tap(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    // Tap anywhere on eyes screen -> open 480x480 Control Dashboard
    ui_lcd_show_dashboard();
}

void on_abort_tap(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    lv_event_stop_bubbling(e);
    xiaozhi_toggle_chat();
}

uint32_t pick_eye_color(XiaozhiState st, XiaozhiEmotion emo) {
    if (emo == XiaozhiEmotion::Happy || emo == XiaozhiEmotion::Laughing) return kColorGreen;
    if (emo == XiaozhiEmotion::Loving) return kColorPink;
    if (emo == XiaozhiEmotion::Angry) return kColorRed;
    if (emo == XiaozhiEmotion::Sad || emo == XiaozhiEmotion::Sleepy) return kColorPurple;
    if (emo == XiaozhiEmotion::Surprised) return kColorAmber;
    if (st == XiaozhiState::Listening) return kColorListen;
    if (st == XiaozhiState::Thinking) return kColorPurple;
    if (st == XiaozhiState::Speaking) return kColorCyan;
    if (st == XiaozhiState::Error) return kColorRed;
    return kColorCyan;
}

void anim_tick_cb(lv_timer_t* /*t*/) {
    if (!s_root || lv_scr_act() != s_root) return;
    const int64_t t_ms = now_ms();
    ++s_frame_cnt;

    if (s_emotion != XiaozhiEmotion::Neutral && s_emotion_until_ms > 0 && t_ms >= s_emotion_until_ms) {
        s_emotion = XiaozhiEmotion::Neutral;
        s_emotion_until_ms = 0;
    }

    // 1. Random blinking (every 3.0 - 6.0s when idle/speaking)
    float blink_close = 0.0f;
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

    // 2. Natural gaze target
    if (s_xz_state == XiaozhiState::Thinking) {
        s_target_gaze_x = 18.0f * std::sinf(static_cast<float>(s_frame_cnt) * 0.08f);
        s_target_gaze_y = -22.0f;
    } else if (s_xz_state == XiaozhiState::Listening || s_xz_state == XiaozhiState::Speaking) {
        s_target_gaze_x = 0.0f;
        s_target_gaze_y = 0.0f;
    } else if (t_ms >= s_next_gaze_ms) {
        s_next_gaze_ms = t_ms + rand_range(2500, 5500);
        int r = static_cast<int>(rand_range(0, 4));
        if (r == 0) {
            s_target_gaze_x = -22.0f; s_target_gaze_y = -4.0f;
        } else if (r == 1) {
            s_target_gaze_x = 22.0f; s_target_gaze_y = -4.0f;
        } else if (r == 2) {
            s_target_gaze_x = 0.0f; s_target_gaze_y = -10.0f;
        } else {
            s_target_gaze_x = 0.0f; s_target_gaze_y = 0.0f;
        }
    }
    s_gaze_x += (s_target_gaze_x - s_gaze_x) * 0.18f;
    s_gaze_y += (s_target_gaze_y - s_gaze_y) * 0.18f;

    // 3. Audio amplitude reactivity during Speaking
    uint8_t amp = (s_xz_state == XiaozhiState::Speaking) ? board_audio_get_playback_level() : 0;
    int amp_boost = (amp * 20) / 100;

    // 4. Compute eye geometry based on state & emotion
    int h_l = kEyeH;
    int h_r = kEyeH;
    int w_l = kEyeW;
    int w_r = kEyeW;
    int top_lid_l = 0;
    int top_lid_r = 0;
    int bot_lid_l = 0;
    int bot_lid_r = 0;

    if (s_xz_state == XiaozhiState::Listening) {
        w_l = w_r = kEyeW + 10;
        h_l = h_r = kEyeH + 14;
    } else if (s_xz_state == XiaozhiState::Speaking) {
        h_l = h_r = kEyeH - 6 + amp_boost;
        bot_lid_l = bot_lid_r = 26 + (amp / 4);
    }

    switch (s_emotion) {
        case XiaozhiEmotion::Happy:
        case XiaozhiEmotion::Laughing:
            bot_lid_l = bot_lid_r = 68;
            break;
        case XiaozhiEmotion::Loving:
            w_l = w_r = kEyeW + 8;
            bot_lid_l = bot_lid_r = 45;
            break;
        case XiaozhiEmotion::Winking:
            h_r = 18;
            bot_lid_l = 35;
            break;
        case XiaozhiEmotion::Surprised:
            w_l = w_r = kEyeW + 14;
            h_l = h_r = kEyeH + 22;
            break;
        case XiaozhiEmotion::Sleepy:
            top_lid_l = top_lid_r = 78;
            break;
        case XiaozhiEmotion::Sad:
            top_lid_l = top_lid_r = 54;
            break;
        case XiaozhiEmotion::Angry:
            top_lid_l = top_lid_r = 62;
            break;
        case XiaozhiEmotion::Confused:
            top_lid_l = 42;
            h_r = kEyeH + 10;
            break;
        case XiaozhiEmotion::Cool:
            top_lid_l = top_lid_r = 58;
            bot_lid_l = bot_lid_r = 32;
            break;
        default:
            break;
    }

    // Apply blink scaling
    if (blink_close > 0.01f) {
        h_l = std::max(12, static_cast<int>(h_l * (1.0f - blink_close * 0.92f)));
        h_r = std::max(12, static_cast<int>(h_r * (1.0f - blink_close * 0.92f)));
    }

    uint32_t eye_hex = pick_eye_color(s_xz_state, s_emotion);
    lv_color_t eye_col = lv_color_hex(eye_hex);

    int gx = static_cast<int>(s_gaze_x);
    int gy = static_cast<int>(s_gaze_y);

    lv_obj_set_size(s_eye_l, w_l, h_l);
    lv_obj_set_pos(s_eye_l, kLeftCenterX - w_l / 2 + gx, kEyeCenterY - h_l / 2 + gy);
    lv_obj_set_style_bg_color(s_eye_l, eye_col, 0);

    lv_obj_set_size(s_eye_r, w_r, h_r);
    lv_obj_set_pos(s_eye_r, kRightCenterX - w_r / 2 + gx, kEyeCenterY - h_r / 2 + gy);
    lv_obj_set_style_bg_color(s_eye_r, eye_col, 0);

    // Specular highlight visibility
    bool show_shine = (h_l > 48 && top_lid_l < 65);
    if (show_shine) {
        lv_obj_clear_flag(s_shine_l, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_shine_r, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(s_shine_l, w_l / 5, h_l / 6);
        lv_obj_set_pos(s_shine_r, w_r / 5, h_r / 6);
    } else {
        lv_obj_add_flag(s_shine_l, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_shine_r, LV_OBJ_FLAG_HIDDEN);
    }

    // Eyelid shutters (hide completely when height == 0 so rounded edges never leave artifacts)
    auto apply_lid = [](lv_obj_t* lid, int w, int h, int x, int y) {
        if (h <= 0) {
            lv_obj_add_flag(lid, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_clear_flag(lid, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_size(lid, w, h);
            lv_obj_set_pos(lid, x, y);
        }
    };
    apply_lid(s_lid_top_l, w_l + 4, top_lid_l, -2, -2);
    apply_lid(s_lid_top_r, w_r + 4, top_lid_r, -2, -2);
    apply_lid(s_lid_bot_l, w_l + 4, bot_lid_l, -2, h_l - bot_lid_l + 2);
    apply_lid(s_lid_bot_r, w_r + 4, bot_lid_r, -2, h_r - bot_lid_r + 2);

    // Listening pulse halo
    if (s_xz_state == XiaozhiState::Listening) {
        int pulse = static_cast<int>(12.0f * (0.5f + 0.5f * std::sinf(static_cast<float>(s_frame_cnt) * 0.22f)));
        int hw = 368 + pulse * 2;
        int hh = 210 + pulse * 2;
        lv_obj_clear_flag(s_halo, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(s_halo, hw, hh);
        lv_obj_set_pos(s_halo, 240 - hw / 2, kEyeCenterY - hh / 2);
        lv_obj_set_style_border_color(s_halo, lv_color_hex(kColorListen), 0);
        lv_obj_set_style_border_opa(s_halo, static_cast<lv_opa_t>(100 + pulse * 10), 0);
    } else {
        lv_obj_add_flag(s_halo, LV_OBJ_FLAG_HIDDEN);
    }

    // Speaking voice amplitude bar under eyes
    if (s_xz_state == XiaozhiState::Speaking) {
        int bw = 44 + (amp * 190) / 100;
        int bh = 8 + (amp * 12) / 100;
        lv_obj_clear_flag(s_voice_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(s_voice_bar, bw, bh);
        lv_obj_set_pos(s_voice_bar, 240 - bw / 2, 332 - bh / 2);
        lv_obj_set_style_bg_color(s_voice_bar, eye_col, 0);
        lv_obj_clear_flag(s_btn_abort, LV_OBJ_FLAG_HIDDEN);
    } else if (s_xz_state == XiaozhiState::Thinking) {
        int bw = 54 + static_cast<int>(26.0f * std::sinf(static_cast<float>(s_frame_cnt) * 0.25f));
        lv_obj_clear_flag(s_voice_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(s_voice_bar, bw, 8);
        lv_obj_set_pos(s_voice_bar, 240 - bw / 2, 328);
        lv_obj_set_style_bg_color(s_voice_bar, lv_color_hex(kColorPurple), 0);
        lv_obj_add_flag(s_btn_abort, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_voice_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_abort, LV_OBJ_FLAG_HIDDEN);
    }
}

lv_obj_t* make_eye(lv_obj_t* parent, lv_obj_t** out_shine, lv_obj_t** out_top, lv_obj_t** out_bot) {
    lv_obj_t* eye = lv_obj_create(parent);
    lv_obj_set_size(eye, kEyeW, kEyeH);
    lv_obj_set_style_bg_color(eye, lv_color_hex(kColorCyan), 0);
    lv_obj_set_style_bg_opa(eye, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(eye, 38, 0);
    lv_obj_set_style_border_width(eye, 0, 0);
    lv_obj_set_style_pad_all(eye, 0, 0);
    lv_obj_clear_flag(eye, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* shine = lv_obj_create(eye);
    lv_obj_set_size(shine, 26, 26);
    lv_obj_set_style_radius(shine, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(shine, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(shine, LV_OPA_70, 0);
    lv_obj_set_style_border_width(shine, 0, 0);
    lv_obj_clear_flag(shine, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    *out_shine = shine;

    lv_obj_t* lid_t = lv_obj_create(eye);
    lv_obj_set_size(lid_t, kEyeW + 4, 0);
    lv_obj_set_style_bg_color(lid_t, lv_color_hex(kColorBg), 0);
    lv_obj_set_style_bg_opa(lid_t, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(lid_t, 12, 0);
    lv_obj_set_style_border_width(lid_t, 0, 0);
    lv_obj_clear_flag(lid_t, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(lid_t, LV_OBJ_FLAG_HIDDEN);
    *out_top = lid_t;

    lv_obj_t* lid_b = lv_obj_create(eye);
    lv_obj_set_size(lid_b, kEyeW + 4, 0);
    lv_obj_set_style_bg_color(lid_b, lv_color_hex(kColorBg), 0);
    lv_obj_set_style_bg_opa(lid_b, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(lid_b, 42, 0);
    lv_obj_set_style_border_width(lid_b, 0, 0);
    lv_obj_clear_flag(lid_b, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(lid_b, LV_OBJ_FLAG_HIDDEN);
    *out_bot = lid_b;

    return eye;
}

}  // namespace

lv_obj_t* screen_eyes_create(void) {
    s_root = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(kColorBg), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_text_font(s_root, &vn_font_16, 0);
    lv_obj_set_style_text_color(s_root, lv_color_hex(0xE2E8F0), 0);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_root, on_screen_tap, LV_EVENT_CLICKED, nullptr);

    // Subtle top bar (clock + connection pill)
    s_lbl_clock = lv_label_create(s_root);
    lv_label_set_text(s_lbl_clock, "--:--");
    lv_obj_set_style_text_color(s_lbl_clock, lv_color_hex(0x64748B), 0);
    lv_obj_align(s_lbl_clock, LV_ALIGN_TOP_LEFT, 18, 14);

    s_lbl_badge = lv_label_create(s_root);
    lv_label_set_text(s_lbl_badge, "NUC • AI");
    lv_obj_set_style_text_color(s_lbl_badge, lv_color_hex(0x64748B), 0);
    lv_obj_align(s_lbl_badge, LV_ALIGN_TOP_RIGHT, -18, 14);

    // Listening pulse ring behind eyes
    s_halo = lv_obj_create(s_root);
    lv_obj_set_style_bg_opa(s_halo, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_halo, 4, 0);
    lv_obj_set_style_border_color(s_halo, lv_color_hex(kColorListen), 0);
    lv_obj_set_style_radius(s_halo, 64, 0);
    lv_obj_clear_flag(s_halo, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_halo, LV_OBJ_FLAG_HIDDEN);

    // Left & Right Expressive Eyes (explicit centered initial positions before first timer tick)
    s_eye_l = make_eye(s_root, &s_shine_l, &s_lid_top_l, &s_lid_bot_l);
    lv_obj_set_pos(s_eye_l, kLeftCenterX - kEyeW / 2, kEyeCenterY - kEyeH / 2);
    lv_obj_set_pos(s_shine_l, kEyeW / 5, kEyeH / 6);
    s_eye_r = make_eye(s_root, &s_shine_r, &s_lid_top_r, &s_lid_bot_r);
    lv_obj_set_pos(s_eye_r, kRightCenterX - kEyeW / 2, kEyeCenterY - kEyeH / 2);
    lv_obj_set_pos(s_shine_r, kEyeW / 5, kEyeH / 6);

    // Speaking / Thinking voice bar
    s_voice_bar = lv_obj_create(s_root);
    lv_obj_set_size(s_voice_bar, 60, 10);
    lv_obj_set_style_radius(s_voice_bar, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_voice_bar, lv_color_hex(kColorCyan), 0);
    lv_obj_set_style_bg_opa(s_voice_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_voice_bar, 0, 0);
    lv_obj_clear_flag(s_voice_bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_voice_bar, LV_OBJ_FLAG_HIDDEN);

    // Bottom 1-line subtitle (STT/TTS)
    s_lbl_sub = lv_label_create(s_root);
    lv_label_set_text(s_lbl_sub, "Sẵn sàng • Gọi \"Hi ESP\" hoặc chạm màn hình");
    lv_label_set_long_mode(s_lbl_sub, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(s_lbl_sub, 436);
    lv_obj_set_style_text_align(s_lbl_sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_lbl_sub, lv_color_hex(0xCBD5E1), 0);
    lv_obj_align(s_lbl_sub, LV_ALIGN_BOTTOM_MID, 0, -56);

    // Subtle bottom hint
    s_lbl_hint = lv_label_create(s_root);
    lv_label_set_text(s_lbl_hint, "Chạm màn hình để mở bảng điều khiển cửa");
    lv_obj_set_style_text_color(s_lbl_hint, lv_color_hex(0x475569), 0);
    lv_obj_align(s_lbl_hint, LV_ALIGN_BOTTOM_MID, 0, -18);

    // Floating barge-in button while AI is speaking
    s_btn_abort = lv_btn_create(s_root);
    lv_obj_set_size(s_btn_abort, 150, 38);
    lv_obj_set_style_radius(s_btn_abort, 19, 0);
    lv_obj_set_style_bg_color(s_btn_abort, lv_color_hex(0xDC2626), 0);
    lv_obj_align(s_btn_abort, LV_ALIGN_BOTTOM_MID, 0, -10);
    lv_obj_add_event_cb(s_btn_abort, on_abort_tap, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* lbl_ab = lv_label_create(s_btn_abort);
    lv_label_set_text(lbl_ab, "Ngắt lời AI");
    lv_obj_center(lbl_ab);
    lv_obj_add_flag(s_btn_abort, LV_OBJ_FLAG_HIDDEN);

    // Smooth 30 FPS animation timer
    s_anim_timer = lv_timer_create(anim_tick_cb, 33, nullptr);
    return s_root;
}

void screen_eyes_set_state(XiaozhiState state, const char* subtitle) {
    s_xz_state = state;
    if (!s_lbl_sub) return;
    if (subtitle && subtitle[0] != '\0') {
        lv_label_set_text(s_lbl_sub, subtitle);
    } else {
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
                lv_label_set_text(s_lbl_sub, "Sẵn sàng • Gọi \"Hi ESP\" hoặc chạm màn hình");
                break;
        }
    }
}

void screen_eyes_set_emotion(XiaozhiEmotion emotion) {
    s_emotion = emotion;
    s_emotion_until_ms = (emotion == XiaozhiEmotion::Neutral) ? 0 : (now_ms() + 8000);
}

void screen_eyes_update_status(const DoorStatus* status, const BatteryStatus* batt) {
    if (!s_lbl_clock || !s_lbl_badge) return;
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
        lv_label_set_text(s_lbl_sub, buf);
    }
}
