#include "screen_eyes.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "ui_lcd_bridge.h"
#include "ui_lcd_internal.h"
#include "vn_font_16.h"
#include "wxrdie_3d_assets.h"
#include "wxrdie_backdrop.h"
#include "xiaozhi/ambient_audio_observer.h"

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
constexpr uint8_t kStyleWxrdie = 5;
constexpr uint8_t kStyleWxrdie3 = 6;
constexpr uint8_t kStyleMax = kStyleWxrdie3;

inline bool is_wxrdie_style(uint8_t style) {
    return style == kStyleWxrdie || style == kStyleWxrdie3;
}

constexpr int kEyeCenterY = 214;
constexpr int kWxrdieEyeCenterY = 178;
constexpr int kWxrdieNoseCenterY = 255;
constexpr int kWxrdieMouthCenterY = 332;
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
    lv_obj_t* img_sclera = nullptr;
    lv_obj_t* img_iris = nullptr;
    lv_obj_t* img_prop = nullptr;
    lv_obj_t* iris = nullptr;
    lv_obj_t* pupil = nullptr;
    lv_obj_t* shine1 = nullptr;
    lv_obj_t* shine2 = nullptr;
    lv_obj_t* fx_lbl = nullptr;
    lv_obj_t* heart_l = nullptr;
    lv_obj_t* heart_r = nullptr;
    lv_obj_t* heart_m = nullptr;
    lv_obj_t* heart_b = nullptr;
    lv_obj_t* lid_top = nullptr;
    lv_obj_t* lid_bot = nullptr;
    lv_obj_t* lid_pic = nullptr;  // clay eyelid inside lid_top
    lv_obj_t* blush = nullptr;
    lv_obj_t* tear = nullptr;
    ObjGeomCache body_g;
    ObjGeomCache img_sclera_g;
    ObjGeomCache img_iris_g;
    ObjGeomCache img_prop_g;
    ObjGeomCache iris_g;
    ObjGeomCache pupil_g;
    ObjGeomCache shine1_g;
    ObjGeomCache shine2_g;
    ObjGeomCache heart_l_g;
    ObjGeomCache heart_r_g;
    ObjGeomCache heart_m_g;
    ObjGeomCache heart_b_g;
    ObjGeomCache lid_top_g;
    ObjGeomCache lid_bot_g;
    ObjGeomCache blush_g;
    ObjGeomCache tear_g;
    int last_radius = -1;
    const void* last_iris_src = nullptr;
    const void* last_prop_src = nullptr;
};

constexpr int kWxrdieTopTeeth = 5;
constexpr int kWxrdieBotTeeth = 4;
constexpr int kWideMouth = 160;

struct WxrdieMouth {
    lv_obj_t* cavity = nullptr;
    lv_obj_t* tongue = nullptr;
    lv_obj_t* teeth_top[kWxrdieTopTeeth] = {};
    lv_obj_t* teeth_bot[kWxrdieBotTeeth] = {};
    ObjGeomCache cavity_g;
    ObjGeomCache tongue_g;
    ObjGeomCache top_g[kWxrdieTopTeeth];
    ObjGeomCache bot_g[kWxrdieBotTeeth];
    int last_radius = -1;
    uint32_t last_border_hex = 0xFFFFFFFFU;
    uint32_t last_tooth_hex = 0xFFFFFFFFU;
};

EyesConfig make_default_config() {
    EyesConfig cfg = {};
    cfg.style = kStyleWxrdie;
    cfg.bg_color = 0xFFE3CC;
    cfg.idle_color = 0x10B981;
    cfg.listen_color = 0x34D399;
    cfg.speak_color = 0x22C55E;
    cfg.think_color = 0xA3E635;
    cfg.eye_w = 144;
    cfg.eye_h = 152;
    cfg.eye_radius = 72;
    cfg.eye_gap = 36;
    cfg.glow_level = 25;
    cfg.blink_enabled = true;
    cfg.gaze_enabled = true;
    cfg.show_top_bar = true;
    cfg.show_subtitle = true;
    cfg.show_voice_fx = true;
    cfg.idle_return_sec = 30;
    return cfg;
}

wxrdie3d::Assets s_3d;
lv_obj_t* s_root = nullptr;
lv_obj_t* s_nose_3d_img = nullptr;
ObjGeomCache s_nose_3d_g;
const void* s_last_nose_src = nullptr;
lv_obj_t* s_cheek_l = nullptr;
lv_obj_t* s_cheek_r = nullptr;
lv_obj_t* s_hair_img = nullptr;
lv_obj_t* s_pacifier_img = nullptr;
ObjGeomCache s_pacifier_g;
lv_obj_t* s_sub_pill = nullptr;
lv_obj_t* s_halo = nullptr;
lv_obj_t* s_nose = nullptr;
ObjGeomCache s_nose_g;
uint32_t s_nose_bg_hex = 0xFFFFFFFFU;
EyeParts s_eye_l;
EyeParts s_eye_m;
EyeParts s_eye_r;
WxrdieMouth s_mouth;

bool s_wink_left_eye = false;
uint8_t s_mouth_poke_cycle = 0;
lv_obj_t* s_eq_bars[kEqBarCount] = {};
ObjGeomCache s_eq_g[kEqBarCount];
uint32_t s_eq_color[kEqBarCount] = {0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU};
lv_opa_t s_eq_opa[kEqBarCount] = {LV_OPA_COVER, LV_OPA_COVER, LV_OPA_COVER, LV_OPA_COVER, LV_OPA_COVER};
AmbientEdge s_edge;

lv_obj_t* s_lbl_clock = nullptr;
lv_obj_t* s_lbl_badge = nullptr;
lv_obj_t* s_state_pill = nullptr;
lv_obj_t* s_state_dot = nullptr;
lv_obj_t* s_lbl_state = nullptr;
lv_obj_t* s_ctx_chip = nullptr;
lv_obj_t* s_lbl_ctx = nullptr;
lv_obj_t* s_lbl_sub = nullptr;
lv_obj_t* s_lbl_hint = nullptr;
lv_obj_t* s_dock = nullptr;
lv_obj_t* s_btn_dock_left = nullptr;
lv_obj_t* s_lbl_dock_left = nullptr;
lv_obj_t* s_btn_dock_main = nullptr;
lv_obj_t* s_lbl_dock_main = nullptr;
lv_obj_t* s_btn_dock_right = nullptr;
lv_obj_t* s_lbl_dock_right = nullptr;
lv_obj_t* s_prog_bg = nullptr;
lv_obj_t* s_prog_fill = nullptr;
ObjGeomCache s_prog_fill_g;
uint32_t s_prog_fill_col = 0xFFFFFFFFU;
lv_timer_t* s_anim_timer = nullptr;
lv_timer_t* s_single_tap_timer = nullptr;

enum class EmotionSource : uint8_t {
    None = 0,
    IdleMood = 1,
    AmbientAudio = 2,
    HardOverride = 3,
};

EyesConfig s_cfg = make_default_config();
EyesAmbientConfig s_amb_cfg = {true, true, 55};
XiaozhiState s_xz_state = XiaozhiState::Idle;
XiaozhiState s_prev_xz_state = XiaozhiState::Idle;
XiaozhiEmotion s_emotion = XiaozhiEmotion::Neutral;
EmotionSource s_emotion_src = EmotionSource::None;
int64_t s_emotion_until_ms = 0;

int64_t s_next_mood_ms = 0;
int64_t s_amb_spike_cd_ms = 0;
int64_t s_amb_speech_cd_ms = 0;
int64_t s_amb_loud_cd_ms = 0;
bool s_amb_sleep_active = false;
bool s_amb_loud_alt = false;
uint8_t s_amb_beat_energy = 0;

bool s_style_dirty = true;
uint32_t s_applied_eye_hex = 0xFFFFFFFFU;
uint8_t s_applied_style = 0xFFU;
uint8_t s_applied_glow = 0xFFU;
uint32_t s_applied_bg_hex = 0xFFFFFFFFU;
XiaozhiEmotion s_applied_emotion = XiaozhiEmotion::Neutral;

ObjGeomCache s_halo_g;
uint32_t s_halo_color = 0xFFFFFFFFU;
lv_opa_t s_halo_opa = 0;

bool s_has_custom_sub = false;
int64_t s_custom_sub_until_ms = 0;  // idle messages give way to the normal hint after a while
lv_obj_t* s_page_dots = nullptr;
char s_last_idle_sub[128] = {};
bool s_last_act_pending = false;
char s_last_act_code[16] = {};

bool s_now_playing = false;
char s_now_playing_title[160] = {};

// AI conversation context & live audio smoothing
char s_last_stt_text[128] = {};
char s_tool_label[72] = {};
bool s_tool_active = false;
int64_t s_tool_hold_until_ms = 0;
int64_t s_explicit_emotion_until_ms = 0;
float s_live_mic_level = 0.0f;
bool s_live_vad_speech = false;
float s_smooth_speak_amp = 0.0f;
uint8_t s_cached_vol_pct = 80;
XiaozhiState s_dock_applied_state = XiaozhiState::Idle;
bool s_dock_applied_np = false;
bool s_dock_applied_vad = false;
bool s_sub_card_expanded = false;
uint32_t s_sub_pill_border_hex = 0xFFFFFFFFU;
uint32_t s_sub_lbl_color_hex = 0xFFFFFFFFU;
uint32_t s_pill_last_dot_hex = 0xFFFFFFFFU;
const char* s_pill_last_txt = nullptr;
uint8_t s_ctx_last_mode = 0xFFU;
char s_ctx_last_text[144] = {};

int64_t s_idle_since_ms = 0;
int64_t s_speak_since_ms = 0;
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

// Smooth 30fps interpolation state for buttery emotion & speech transitions
struct SmoothAnimState {
    bool initialized = false;
    float wl = 138.0f, wr = 138.0f;
    float hl = 152.0f, hr = 152.0f;
    float tl_l = 0.0f, tl_r = 0.0f;
    float bl_l = 0.0f, bl_r = 0.0f;
    float iris_pct = 68.0f;
    float pupil_pct = 56.0f;
    float mw = 196.0f, mh = 52.0f;
    float mx = 0.0f, my = static_cast<float>(kWxrdieMouthCenterY);
    float bg_r = 242.0f, bg_g = 198.0f, bg_b = 160.0f;
};
SmoothAnimState s_anim;

inline float lerpf(float cur, float target, float alpha) {
    float diff = target - cur;
    if (std::fabs(diff) < 0.35f) return target;
    return cur + diff * alpha;
}

void set_visible(lv_obj_t* obj, bool visible);

uint32_t pack_rgb(float r, float g, float b) {
    uint32_t ri = static_cast<uint32_t>(std::clamp(static_cast<int>(r + 0.5f), 0, 255));
    uint32_t gi = static_cast<uint32_t>(std::clamp(static_cast<int>(g + 0.5f), 0, 255));
    uint32_t bi = static_cast<uint32_t>(std::clamp(static_cast<int>(b + 0.5f), 0, 255));
    return (ri << 16) | (gi << 8) | bi;
}

// ---- WXRDIE backdrops -------------------------------------------------------------------------
using wxrdie3d::Backdrop;
constexpr size_t kBackdropCount = static_cast<size_t>(Backdrop::Count);
constexpr size_t kPsramReserve = 700U * 1024U;  // left for audio, TLS and the web server

lv_img_dsc_t s_backdrop_dsc[kBackdropCount] = {};
lv_img_dsc_t s_cheek_dsc[kBackdropCount][2] = {};  // left, right
std::atomic<bool> s_backdrop_ready[kBackdropCount] = {};
std::atomic<uint32_t> s_backdrop_skin{0};
std::atomic<uint32_t> s_backdrop_gen{0};  // grows when pictures were repainted in place
uint32_t s_backdrop_shown_gen = 0;
TaskHandle_t s_backdrop_task = nullptr;
lv_obj_t* s_backdrop_img = nullptr;
lv_obj_t* s_cheek_top[2] = {};
lv_img_dsc_t s_lid_dsc[2] = {};   // skin color, devil
lv_img_dsc_t s_lips_dsc[2] = {};  // smile, frown
lv_obj_t* s_lips_img = nullptr;
ObjGeomCache s_lips_g;
int s_cheek_raise[2] = {};

// The small pictures that belong to every backdrop.
bool paint_face_parts() {
    using namespace wxrdie3d;
    for (int i = 0; i < 2; ++i) {
        if (!s_lid_dsc[i].data && !alloc_psram_img(s_lid_dsc[i], kLidW, kLidH, true)) return false;
        bake_lid(const_cast<uint8_t*>(s_lid_dsc[i].data), i ? Backdrop::Devil : Backdrop::Normal, s_backdrop_skin.load());
        if (s_lips_dsc[i].data) continue;
        if (!alloc_psram_img(s_lips_dsc[i], kLipsW, kLipsH, true)) return false;
        bake_lips(const_cast<uint8_t*>(s_lips_dsc[i].data), i == 0);
    }
    return true;
}

bool paint_backdrop(size_t i) {
    if (i == 0 && !paint_face_parts()) return false;
    using namespace wxrdie3d;
    lv_img_dsc_t& dsc = s_backdrop_dsc[i];
    const bool head = static_cast<Backdrop>(i) != Backdrop::Stage;
    if (!dsc.data) {
        const size_t bytes = kBackdropBytes + (head ? 2 * kCheekBytes : 0);
        if (i != 0 && heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < kPsramReserve + bytes) return false;
        auto* mem = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!mem) return false;
        dsc.header.cf = kMirrorCf;
        dsc.header.w = dsc.header.h = kBackdropSize;
        dsc.data_size = kBackdropBytes;
        dsc.data = mem;
        for (int side = 0; side < 2 && head; ++side) {
            lv_img_dsc_t& c = s_cheek_dsc[i][side];
            c.header.cf = LV_IMG_CF_TRUE_COLOR_ALPHA;
            c.header.w = kCheekW;
            c.header.h = kCheekH;
            c.data_size = kCheekBytes;
            c.data = mem + kBackdropBytes + side * kCheekBytes;
        }
    }
    const uint32_t skin = s_backdrop_skin.load();
    bake_backdrop(reinterpret_cast<lv_color_t*>(const_cast<uint8_t*>(dsc.data)), static_cast<Backdrop>(i), skin,
                  [] { vTaskDelay(1); });
    if (head) {
        bake_cheeks(const_cast<uint8_t*>(s_cheek_dsc[i][0].data), const_cast<uint8_t*>(s_cheek_dsc[i][1].data),
                    static_cast<Backdrop>(i), skin);
    }
    s_backdrop_ready[i].store(true);
    return true;
}

// Paints the pictures that are not needed at boot, and all of them again when the skin color changes.
void backdrop_task_fn(void* /*arg*/) {
    int64_t t0 = esp_timer_get_time();
    uint32_t painted_skin = s_backdrop_skin.load();
    if (!paint_backdrop(0)) {  // no memory: the plain gradient stays
        ESP_LOGW("eyes", "No memory for the backdrop");
        while (true) ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
    ESP_LOGI("eyes", "First backdrop in %lldms", static_cast<long long>((esp_timer_get_time() - t0) / 1000LL));
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(12000));  // let Wi-Fi and speech recognition start first
    while (true) {
        t0 = esp_timer_get_time();
        const uint32_t skin = s_backdrop_skin.load();
        size_t n = 0;
        for (size_t i = (skin == painted_skin) ? 1 : 0; i < kBackdropCount; ++i) {
            if (paint_backdrop(i)) ++n;
        }
        painted_skin = skin;
        s_backdrop_gen.fetch_add(1);
        ESP_LOGI("eyes", "Painted %u backdrops in %lldms, psram_free=%u", static_cast<unsigned>(n),
                 static_cast<long long>((esp_timer_get_time() - t0) / 1000LL),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
        while (s_backdrop_skin.load() == painted_skin) ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
}

void request_backdrops(uint32_t skin_hex) {
    const bool changed = s_backdrop_skin.exchange(skin_hex) != skin_hex;
    if (!s_backdrop_task) {
        xTaskCreatePinnedToCoreWithCaps(backdrop_task_fn, "ui_backdrop", 4096, nullptr, 1, &s_backdrop_task, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    } else if (changed) {
        xTaskNotifyGive(s_backdrop_task);
    }
}

bool backdrop_on() {
    return is_wxrdie_style(s_cfg.style) && s_3d.ready && s_backdrop_ready[0].load();
}

// How far a smile pushes the cheeks up into the eyes.
void raise_cheeks(int left, int right) {
    const int want[2] = {left & ~1, right & ~1};
    for (int side = 0; side < 2; ++side) {
        if (!s_cheek_top[side] || want[side] == s_cheek_raise[side]) continue;
        s_cheek_raise[side] = want[side];
        lv_obj_set_y(s_cheek_top[side], wxrdie3d::kCheekY - want[side]);
    }
}

void sync_backdrop() {
    if (!s_backdrop_img) return;
    const bool on = backdrop_on();
    set_visible(s_backdrop_img, on);
    for (lv_obj_t* c : s_cheek_top) set_visible(c, on);
    if (!on) return;
    Backdrop want = Backdrop::Normal;
    if (s_emotion == XiaozhiEmotion::Angry) want = Backdrop::Devil;
    else if (s_emotion == XiaozhiEmotion::Loving) want = Backdrop::Love;
    else if (s_emotion == XiaozhiEmotion::Sad) want = Backdrop::Sad;
    else if (s_emotion == XiaozhiEmotion::Sleepy) want = Backdrop::Night;
    else if (s_emotion == XiaozhiEmotion::Happy || s_emotion == XiaozhiEmotion::Laughing) want = Backdrop::Sky;
    size_t i = static_cast<size_t>(want);
    if (!s_backdrop_ready[i].load()) i = 0;
    const uint32_t gen = s_backdrop_gen.load();
    const bool changed = lv_img_get_src(s_backdrop_img) != &s_backdrop_dsc[i] || gen != s_backdrop_shown_gen;
    if (lv_img_get_src(s_backdrop_img) != &s_backdrop_dsc[i]) {
        lv_img_set_src(s_backdrop_img, &s_backdrop_dsc[i]);
        for (int side = 0; side < 2; ++side) {
            if (s_cheek_top[side]) lv_img_set_src(s_cheek_top[side], &s_cheek_dsc[i][side]);
        }
    } else if (gen != s_backdrop_shown_gen) {
        lv_obj_invalidate(s_backdrop_img);
    }
    if (changed) s_style_dirty = true;  // the eyelids take their color from the picture
    s_backdrop_shown_gen = gen;
}

uint32_t target_face_bg_hex(uint8_t style, uint32_t cfg_bg, XiaozhiEmotion emo) {
    if (!is_wxrdie_style(style)) return cfg_bg;
    if (emo == XiaozhiEmotion::Angry) return 0xEA4C3B;   // Luminous coral-ruby devil skin
    if (emo == XiaozhiEmotion::Loving) return 0xFFD6DC;  // Luminous rosy porcelain skin
    if (emo == XiaozhiEmotion::Sad) return 0xE2D9D5;     // Soft misty porcelain skin
    return cfg_bg;
}

uint32_t darken_hex(uint32_t hex, uint32_t pct) {
    uint32_t r = ((hex >> 16) & 0xFFU) * pct / 100U;
    uint32_t g = ((hex >> 8) & 0xFFU) * pct / 100U;
    uint32_t b = (hex & 0xFFU) * pct / 100U;
    return (r << 16) | (g << 8) | b;
}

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
    if (ui_lcd_get_focus_state(nullptr)) {
        std::snprintf(buf, len, "Chế độ Họp • Giữ tay để nói");
        return;
    }
    if (xiaozhi_is_hands_free_live()) {
        std::snprintf(buf, len, xiaozhi_get_name_required() ? "Gọi \"Trung ơi\" rồi nói • Mình đang nghe"
                                                            : "Cứ nói • Mình đang nghe nè");
        return;
    }
    if (!xiaozhi_is_wake_word_active()) {
        std::snprintf(buf, len, "Sẵn sàng • Chạm màn hình để nói");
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
    s_sub_lbl_color_hex = 0xFFFFFFFFU;
    const bool wx3d = is_wxrdie_style(s_cfg.style) && s_3d.ready;
    const bool light = is_light_bg(bg_hex);
    if (wx3d) {
        // Top HUD sits cleanly on the dark 3D vinyl dreadlocks crown; bottom text sits inside translucent dark pill
        if (s_lbl_clock) lv_obj_set_style_text_color(s_lbl_clock, lv_color_hex(0xF8FAFC), 0);
        if (s_lbl_badge) lv_obj_set_style_text_color(s_lbl_badge, lv_color_hex(0xA7F3D0), 0);
        if (s_lbl_hint)  lv_obj_set_style_text_color(s_lbl_hint, lv_color_hex(backdrop_on() ? 0xB6D9C2 : 0x7C4A32), 0);
        if (s_lbl_sub) {
            lv_obj_set_style_text_color(s_lbl_sub, lv_color_hex(s_now_playing ? 0x6EE7B7U : 0xFFFBEBU), 0);
        }
        return;
    }
    if (s_lbl_clock) lv_obj_set_style_text_color(s_lbl_clock, lv_color_hex(light ? 0x334155 : 0x64748B), 0);
    if (s_lbl_badge) lv_obj_set_style_text_color(s_lbl_badge, lv_color_hex(light ? 0x334155 : 0x64748B), 0);
    if (s_lbl_hint)  lv_obj_set_style_text_color(s_lbl_hint,  lv_color_hex(light ? 0x475569 : 0x475569), 0);
    if (s_lbl_sub) {
        uint32_t sub_col = s_now_playing ? (light ? 0x047857U : 0x34D399U)
                                         : (light ? 0x0F172AU : 0xCBD5E1U);
        lv_obj_set_style_text_color(s_lbl_sub, lv_color_hex(sub_col), 0);
    }
}

bool is_ai_active_state(XiaozhiState st) {
    return st == XiaozhiState::Connecting || st == XiaozhiState::Listening ||
           st == XiaozhiState::Thinking || st == XiaozhiState::Speaking ||
           st == XiaozhiState::FollowUp || st == XiaozhiState::Error;
}

const char* format_mcp_tool_label(const char* tool_name) {
    if (!tool_name || !tool_name[0]) return LV_SYMBOL_SETTINGS " Đang xử lý lệnh...";
    if (std::strcmp(tool_name, "lab.get_weather") == 0) return LV_SYMBOL_REFRESH " Đang xem thời tiết Bách khoa Q10...";
    if (std::strcmp(tool_name, "lab.unlock_door") == 0) return LV_SYMBOL_OK " Đang mở khóa cửa Lab...";
    if (std::strcmp(tool_name, "lab.lock_door") == 0) return LV_SYMBOL_WARNING " Đang khóa cửa Lab...";
    if (std::strcmp(tool_name, "lab.set_door_latch") == 0) return LV_SYMBOL_OK " Đang chỉnh chế độ chốt mở cửa...";
    if (std::strcmp(tool_name, "lab.get_door_schedule") == 0) return LV_SYMBOL_LIST " Đang kiểm tra lịch mở cửa...";
    if (std::strcmp(tool_name, "lab.get_system_status") == 0) return LV_SYMBOL_SETTINGS " Đang kiểm tra trạng thái Lab...";
    if (std::strcmp(tool_name, "lab.get_recent_logs") == 0) return LV_SYMBOL_LIST " Đang xem nhật ký ra vào...";
    if (std::strcmp(tool_name, "lab.ring_doorbell") == 0) return LV_SYMBOL_BELL " Đang bấm chuông gọi trong Lab...";
    if (std::strcmp(tool_name, "lab.list_devices") == 0) return LV_SYMBOL_LIST " Đang xem các thiết bị...";
    if (std::strcmp(tool_name, "lab.control_device") == 0) return LV_SYMBOL_WIFI " Đang điều khiển thiết bị...";
    if (std::strcmp(tool_name, "panel.set_audio_display") == 0 ||
        std::strcmp(tool_name, "panel.adjust_audio_display") == 0) return LV_SYMBOL_VOLUME_MAX " Đang chỉnh loa / độ sáng...";
    if (std::strcmp(tool_name, "panel.switch_screen") == 0) return LV_SYMBOL_EYE_OPEN " Đang chuyển màn hình...";
    if (std::strcmp(tool_name, "panel.set_focus_mode") == 0) return LV_SYMBOL_MUTE " Đang chỉnh chế độ Tập trung...";
    if (std::strcmp(tool_name, "panel.set_eyes_expression") == 0) return LV_SYMBOL_EYE_OPEN " Đang đổi biểu cảm mắt...";
    if (std::strcmp(tool_name, "lab.get_news") == 0) return LV_SYMBOL_LIST " Đang đọc tin tức...";
    if (std::strstr(tool_name, "reminder") != nullptr) return LV_SYMBOL_BELL " Đang xem lời nhắc...";
    if (std::strncmp(tool_name, "panel.play_music", 16) == 0 || std::strcmp(tool_name, "panel.queue_song") == 0 ||
        std::strcmp(tool_name, "panel.music_control") == 0 || std::strcmp(tool_name, "panel.now_playing") == 0) {
        return LV_SYMBOL_AUDIO " Đang chỉnh nhạc...";
    }
    return LV_SYMBOL_SETTINGS " Đang chạy công cụ Lab...";
}

void update_state_pill() {
    if (!s_state_pill || !s_state_dot || !s_lbl_state) return;
    const bool show = is_ai_active_state(s_xz_state);
    set_visible(s_state_pill, show);
    if (!show) return;

    uint32_t dot_hex = s_cfg.listen_color;
    const char* txt = "Đang nghe";
    if (s_xz_state == XiaozhiState::Connecting) {
        dot_hex = 0xF59E0B;
        txt = "Đang kết nối";
    } else if (s_xz_state == XiaozhiState::Listening) {
        const bool closing = !s_ptt_started && xiaozhi_is_closing_turn();
        dot_hex = closing ? 0x38BDF8 : (s_live_vad_speech ? 0x22C55E : s_cfg.listen_color);
        txt = s_ptt_started ? "Đang giữ nói"
                            : (closing ? "Đang chốt câu..." : (s_live_vad_speech ? "Đã nhận giọng" : "Đang nghe"));
    } else if (s_xz_state == XiaozhiState::Thinking) {
        dot_hex = s_cfg.think_color;
        txt = s_tool_active ? "Đang thao tác" : "Đang suy nghĩ";
    } else if (s_xz_state == XiaozhiState::Speaking) {
        dot_hex = s_now_playing ? 0x10B981 : s_cfg.speak_color;
        txt = s_now_playing ? "Đang phát nhạc" : "Đang trả lời";
    } else if (s_xz_state == XiaozhiState::FollowUp) {
        dot_hex = 0x38BDF8;
        txt = "Chờ hỏi tiếp";
    } else if (s_xz_state == XiaozhiState::Error) {
        dot_hex = 0xEF4444;
        txt = "Mất kết nối";
    }
    if (dot_hex != s_pill_last_dot_hex) {
        s_pill_last_dot_hex = dot_hex;
        lv_obj_set_style_bg_color(s_state_dot, lv_color_hex(dot_hex), 0);
    }
    if (s_pill_last_txt == nullptr || std::strcmp(s_pill_last_txt, txt) != 0) {
        s_pill_last_txt = txt;
        lv_label_set_text(s_lbl_state, txt);
    }
}

void update_context_chip(int64_t t_ms) {
    if (!s_ctx_chip || !s_lbl_ctx) return;
    const bool show_tool = (s_tool_active || (s_tool_hold_until_ms > 0 && t_ms < s_tool_hold_until_ms)) &&
                           s_tool_label[0] != '\0';
    uint8_t mode = 0;
    char buf[144] = {};
    uint32_t bg_hex = 0x0F172A;
    uint32_t bd_hex = 0x38BDF8;
    uint32_t tx_hex = 0xBAE6FD;

    if (show_tool) {
        mode = 1;
        bg_hex = 0x1E293B;
        bd_hex = 0xF59E0B;
        tx_hex = 0xFDE68A;
        std::snprintf(buf, sizeof(buf), "%s", s_tool_label);
    } else {
        if (s_tool_hold_until_ms > 0 && t_ms >= s_tool_hold_until_ms) {
            s_tool_hold_until_ms = 0;
            s_tool_label[0] = '\0';
        }
        // Only at the start of the answer: the chip covers the talking mouth.
        if (s_xz_state == XiaozhiState::Speaking && (t_ms - s_speak_since_ms) < 3500 &&
            !s_now_playing && s_last_stt_text[0] != '\0') {
            mode = 2;
            std::snprintf(buf, sizeof(buf), "Bạn: %s", s_last_stt_text);
        } else if (s_xz_state == XiaozhiState::Idle && s_last_act_pending && s_last_act_code[0] != '\0') {
            mode = 3;
            bg_hex = 0x451A03;
            bd_hex = 0xF59E0B;
            tx_hex = 0xFEF3C7;
            std::snprintf(buf, sizeof(buf), LV_SYMBOL_WARNING " Mã kích hoạt: %s • Chạm góc phải mở QR", s_last_act_code);
        }
    }

    if (mode == 0) {
        set_visible(s_ctx_chip, false);
        s_ctx_last_mode = 0;
        return;
    }
    set_visible(s_ctx_chip, true);
    if (mode != s_ctx_last_mode) {
        lv_obj_set_style_bg_color(s_ctx_chip, lv_color_hex(bg_hex), 0);
        lv_obj_set_style_border_color(s_ctx_chip, lv_color_hex(bd_hex), 0);
        lv_obj_set_style_text_color(s_lbl_ctx, lv_color_hex(tx_hex), 0);
    }
    if (mode != s_ctx_last_mode || std::strcmp(s_ctx_last_text, buf) != 0) {
        std::snprintf(s_ctx_last_text, sizeof(s_ctx_last_text), "%s", buf);
        lv_label_set_text(s_lbl_ctx, buf);
    }
    s_ctx_last_mode = mode;
}

void update_action_dock(bool force) {
    if (!s_dock || !s_btn_dock_left || !s_btn_dock_main || !s_btn_dock_right) return;
    const bool show_dock = is_ai_active_state(s_xz_state);
    set_visible(s_dock, show_dock);
    if (!show_dock) {
        s_dock_applied_state = XiaozhiState::Idle;
        return;
    }
    if (!force && s_dock_applied_state == s_xz_state &&
        s_dock_applied_np == s_now_playing &&
        s_dock_applied_vad == s_live_vad_speech) {
        return;
    }
    s_dock_applied_state = s_xz_state;
    s_dock_applied_np = s_now_playing;
    s_dock_applied_vad = s_live_vad_speech;
    const bool three = (s_xz_state == XiaozhiState::Speaking || s_xz_state == XiaozhiState::Listening);
    lv_obj_set_width(s_btn_dock_main, three ? 200 : 322);

    if (s_xz_state == XiaozhiState::Speaking) {
        set_visible(s_btn_dock_left, true);
        set_visible(s_btn_dock_main, true);
        set_visible(s_btn_dock_right, true);
        lv_obj_set_style_bg_color(s_btn_dock_left, lv_color_hex(0x334155), 0);
        lv_label_set_text(s_lbl_dock_left, LV_SYMBOL_VOLUME_MID " -");
        lv_obj_set_style_bg_color(s_btn_dock_main, lv_color_hex(s_now_playing ? 0x059669 : 0xDC2626), 0);
        lv_label_set_text(s_lbl_dock_main, s_now_playing ? LV_SYMBOL_STOP " Dừng nhạc" : LV_SYMBOL_STOP " Ngắt lời");
        lv_obj_set_style_bg_color(s_btn_dock_right, lv_color_hex(0x334155), 0);
        lv_label_set_text(s_lbl_dock_right, LV_SYMBOL_VOLUME_MAX " +");
    } else if (s_xz_state == XiaozhiState::Listening) {
        set_visible(s_btn_dock_left, true);
        set_visible(s_btn_dock_main, true);
        set_visible(s_btn_dock_right, true);
        lv_obj_set_style_bg_color(s_btn_dock_left, lv_color_hex(0x475569), 0);
        lv_label_set_text(s_lbl_dock_left, LV_SYMBOL_CLOSE " Hủy");
        lv_obj_set_style_bg_color(s_btn_dock_main, lv_color_hex(0x0284C7), 0);
        lv_label_set_text(s_lbl_dock_main, LV_SYMBOL_OK " Gửi ngay");
        lv_obj_set_style_bg_color(s_btn_dock_right, lv_color_hex(s_live_vad_speech ? 0x15803D : 0x1E293B), 0);
        lv_label_set_text(s_lbl_dock_right, s_live_vad_speech ? LV_SYMBOL_AUDIO " Đang thu" : LV_SYMBOL_MUTE " Im lặng");
    } else if (s_xz_state == XiaozhiState::Connecting) {
        set_visible(s_btn_dock_left, true);
        set_visible(s_btn_dock_main, true);
        set_visible(s_btn_dock_right, false);
        lv_obj_set_style_bg_color(s_btn_dock_left, lv_color_hex(0x475569), 0);
        lv_label_set_text(s_lbl_dock_left, LV_SYMBOL_CLOSE " Hủy");
        lv_obj_set_style_bg_color(s_btn_dock_main, lv_color_hex(0xB45309), 0);
        lv_label_set_text(s_lbl_dock_main, LV_SYMBOL_REFRESH " Đang nối...");
    } else if (s_xz_state == XiaozhiState::Thinking) {
        set_visible(s_btn_dock_left, true);
        set_visible(s_btn_dock_main, true);
        set_visible(s_btn_dock_right, false);
        lv_obj_set_style_bg_color(s_btn_dock_left, lv_color_hex(0x475569), 0);
        lv_label_set_text(s_lbl_dock_left, LV_SYMBOL_CLOSE " Hủy");
        lv_obj_set_style_bg_color(s_btn_dock_main, lv_color_hex(0x0284C7), 0);
        lv_label_set_text(s_lbl_dock_main, LV_SYMBOL_AUDIO " Hỏi câu khác");
    } else if (s_xz_state == XiaozhiState::FollowUp) {
        set_visible(s_btn_dock_left, true);
        set_visible(s_btn_dock_main, true);
        set_visible(s_btn_dock_right, false);
        lv_obj_set_style_bg_color(s_btn_dock_left, lv_color_hex(0x475569), 0);
        lv_label_set_text(s_lbl_dock_left, LV_SYMBOL_CLOSE " Xong");
        lv_obj_set_style_bg_color(s_btn_dock_main, lv_color_hex(0x0284C7), 0);
        lv_label_set_text(s_lbl_dock_main, LV_SYMBOL_AUDIO " Nói tiếp");
    } else if (s_xz_state == XiaozhiState::Error) {
        set_visible(s_btn_dock_left, true);
        set_visible(s_btn_dock_main, true);
        set_visible(s_btn_dock_right, false);
        lv_obj_set_style_bg_color(s_btn_dock_left, lv_color_hex(0x334155), 0);
        lv_label_set_text(s_lbl_dock_left, "QR");
        lv_obj_set_style_bg_color(s_btn_dock_main, lv_color_hex(0xD97706), 0);
        lv_label_set_text(s_lbl_dock_main, LV_SYMBOL_REFRESH " Thử lại");
    }
}

void sync_chrome_visibility() {
    set_visible(s_lbl_clock, s_cfg.show_top_bar);
    set_visible(s_lbl_badge, s_cfg.show_top_bar);

    const bool wx3d = is_wxrdie_style(s_cfg.style) && s_3d.ready;
    const bool ai_active = is_ai_active_state(s_xz_state);
    const int64_t idle_ms = (s_xz_state == XiaozhiState::Idle && s_idle_since_ms > 0)
                                ? (now_ms() - s_idle_since_ms)
                                : 0;
    const bool zen_hide = wx3d && (s_xz_state == XiaozhiState::Idle) &&
                          !s_last_act_pending && !s_has_custom_sub && (idle_ms > 15000LL);

    const bool show_sub = s_cfg.show_subtitle && !zen_hide;
    const bool expanded = ai_active || s_now_playing;
    set_visible(s_sub_pill, show_sub && (wx3d || expanded));
    set_visible(s_lbl_sub, show_sub);
    set_visible(s_page_dots, !expanded && !zen_hide);
    set_visible(s_lbl_hint, s_cfg.show_subtitle && !ai_active && (!wx3d || idle_ms < 10000LL));

    if (s_sub_pill && s_lbl_sub) {
        if (expanded) {
            if (!s_sub_card_expanded) {
                s_sub_card_expanded = true;
                lv_obj_set_size(s_sub_pill, 444, 56);
                lv_obj_set_style_radius(s_sub_pill, 16, 0);
                lv_obj_align(s_sub_pill, LV_ALIGN_TOP_MID, 0, 366);
                lv_obj_set_size(s_lbl_sub, 420, 44);
                lv_label_set_long_mode(s_lbl_sub, LV_LABEL_LONG_DOT);
                lv_obj_align(s_lbl_sub, LV_ALIGN_TOP_MID, 0, 372);
            }
            uint32_t border_hex = s_now_playing ? 0x10B981U
                                                : (s_xz_state == XiaozhiState::Error
                                                       ? 0xEF4444U
                                                       : (s_xz_state == XiaozhiState::Listening
                                                              ? s_cfg.listen_color
                                                              : (s_xz_state == XiaozhiState::Thinking
                                                                     ? s_cfg.think_color
                                                                     : (s_xz_state == XiaozhiState::FollowUp
                                                                            ? 0x38BDF8U
                                                                            : 0x94A3B8U))));
            if (border_hex != s_sub_pill_border_hex) {
                s_sub_pill_border_hex = border_hex;
                lv_obj_set_style_border_color(s_sub_pill, lv_color_hex(border_hex), 0);
                lv_obj_set_style_border_opa(s_sub_pill, LV_OPA_70, 0);
            }
            const uint32_t sub_col = s_now_playing ? 0x6EE7B7U : 0xF8FAFCU;
            if (sub_col != s_sub_lbl_color_hex) {
                s_sub_lbl_color_hex = sub_col;
                lv_obj_set_style_text_color(s_lbl_sub, lv_color_hex(sub_col), 0);
            }
        } else {
            if (s_sub_card_expanded) {
                s_sub_card_expanded = false;
                lv_obj_set_size(s_sub_pill, 428, 38);
                lv_obj_set_style_radius(s_sub_pill, 19, 0);
                lv_obj_align(s_sub_pill, LV_ALIGN_BOTTOM_MID, 0, -18);
                lv_obj_set_size(s_lbl_sub, 404, 24);
                lv_label_set_long_mode(s_lbl_sub, LV_LABEL_LONG_SCROLL_CIRCULAR);
                s_sub_pill_border_hex = 0xFFFFFFFFU;
                lv_obj_set_style_border_color(s_sub_pill, lv_color_hex(0xFFF5EC), 0);
                lv_obj_set_style_border_opa(s_sub_pill, LV_OPA_30, 0);
                apply_chrome_contrast(s_cfg.bg_color);
            }
            lv_obj_align(s_lbl_sub, LV_ALIGN_BOTTOM_MID, 0, wx3d ? -25 : -56);
        }
    }

    update_state_pill();
    update_action_dock(false);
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
    uint8_t idx = static_cast<uint8_t>(((idle_elapsed - 15000LL) / 20000LL) % 8LL);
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
        case 3:
            lv_label_set_text(s_lbl_hint, "Nói \"mở bài Lạc Trôi\" để nghe nhạc YouTube");
            break;
        case 4:
            lv_label_set_text(s_lbl_hint, "Nói \"nhắc tôi họp lúc 3 giờ chiều\"");
            break;
        case 5:
            lv_label_set_text(s_lbl_hint, "Nói \"hẹn giờ 10 phút\" hoặc \"bật đèn màu xanh\"");
            break;
        case 6:
            lv_label_set_text(s_lbl_hint, "Hỏi \"hôm nay có tin gì mới\" hoặc thời tiết");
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

void trigger_playful_eye_reaction(lv_coord_t tap_x, lv_coord_t tap_y) {
    s_idle_since_ms = now_ms();
    if (is_wxrdie_style(s_cfg.style)) {
        // 1. Nose poke zone (IMG_3337 grumpy scowl!)
        if (tap_x >= 195 && tap_x <= 285 && tap_y >= 224 && tap_y <= 286) {
            screen_eyes_test_emotion(XiaozhiEmotion::Angry, 2200);
            if (s_lbl_sub) {
                s_has_custom_sub = true;
                s_custom_sub_until_ms = now_ms() + 3000;
                lv_label_set_text(s_lbl_sub, "Á! Đừng bóp mũi tui!");
                sync_chrome_visibility();
            }
            board_audio_play_tone(587, 55);
            return;
        }
        // 2. Mouth poke zone -> cycle 3D Jelly Heart, 3D Emerald $$, 3D Lime Pacifier
        if (tap_y > 286 && tap_y <= 390) {
            static constexpr XiaozhiEmotion kMouthCycle[3] = {
                XiaozhiEmotion::Loving,
                XiaozhiEmotion::Happy,
                XiaozhiEmotion::Sleepy,
            };
            XiaozhiEmotion pick = kMouthCycle[s_mouth_poke_cycle % 3U];
            ++s_mouth_poke_cycle;
            screen_eyes_test_emotion(pick, 3200);
            board_audio_play_tone(1175, 45);
            return;
        }
        // 3. Left / Right eye poke -> wink that specific eye!
        s_wink_left_eye = (tap_x < 240);
        screen_eyes_test_emotion(XiaozhiEmotion::Winking, 2200);
        board_audio_play_tone(1046, 45);
        return;
    }

    static constexpr XiaozhiEmotion kPlayful[3] = {
        XiaozhiEmotion::Happy,
        XiaozhiEmotion::Winking,
        XiaozhiEmotion::Laughing,
    };
    s_wink_left_eye = false;
    XiaozhiEmotion pick = kPlayful[esp_random() % 3U];
    screen_eyes_test_emotion(pick, 2200);
    board_audio_play_tone(1046, 45);
}

bool point_in_eye_zone(lv_coord_t x, lv_coord_t y) {
    if (is_wxrdie_style(s_cfg.style)) {
        return (x >= 32 && x <= 448 && y >= 72 && y <= 390);
    }
    return (x >= 36 && x <= 444 && y >= 84 && y <= 324);
}

void on_root_event(lv_event_t* e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        ui_lcd_note_user_touch();
        ambient_audio_notify_activity();
        s_idle_since_ms = now_ms();
        if (s_amb_sleep_active && s_emotion_src == EmotionSource::AmbientAudio) {
            s_amb_sleep_active = false;
            s_emotion = XiaozhiEmotion::Neutral;
            s_emotion_src = EmotionSource::None;
            s_emotion_until_ms = 0;
        }
        if (s_has_custom_sub && s_xz_state == XiaozhiState::Idle && !s_now_playing) {
            s_has_custom_sub = false;
            s_last_idle_sub[0] = '\0';  // rewrite the hint on the next status refresh
        }
        sync_chrome_visibility();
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
            if (s_cfg.gaze_enabled) {
                s_target_gaze_x = std::clamp((static_cast<float>(pt.x) - 240.0f) * 0.11f, -22.0f, 22.0f);
                s_target_gaze_y = std::clamp((static_cast<float>(pt.y) - 185.0f) * 0.08f, -14.0f, 16.0f);
            }
        }
    } else if (code == LV_EVENT_PRESSING) {
        if (!s_touch_down || s_touch_swiped) return;
        lv_point_t pt = {};
        if (lv_indev_t* indev = lv_indev_get_act()) {
            lv_indev_get_point(indev, &pt);
            if (s_cfg.gaze_enabled) {
                s_target_gaze_x = std::clamp((static_cast<float>(pt.x) - 240.0f) * 0.11f, -22.0f, 22.0f);
                s_target_gaze_y = std::clamp((static_cast<float>(pt.y) - 185.0f) * 0.08f, -14.0f, 16.0f);
            }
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
        s_target_gaze_x = 0.0f;
        s_target_gaze_y = 0.0f;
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
                    trigger_playful_eye_reaction(s_press_x, s_press_y);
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

void on_dock_left_tap(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    lv_event_stop_bubbling(e);
    ui_lcd_note_user_touch();
    if (s_xz_state == XiaozhiState::Speaking) {
        ui_lcd_get_display_audio(nullptr, &s_cached_vol_pct);
        s_cached_vol_pct = (s_cached_vol_pct >= 15) ? static_cast<uint8_t>(s_cached_vol_pct - 10) : 5;
        board_audio_set_volume(s_cached_vol_pct);
        ui_lcd_request_save_volume(s_cached_vol_pct);
    } else if (s_xz_state == XiaozhiState::Error) {
        ui_lcd_trigger_context_qr();
    } else {
        xiaozhi_cancel_turn();
    }
}

void on_dock_main_tap(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    lv_event_stop_bubbling(e);
    ui_lcd_note_user_touch();
    if (s_xz_state == XiaozhiState::Error) {
        xiaozhi_trigger_reconnect();
    } else if (s_xz_state != XiaozhiState::Connecting) {
        xiaozhi_toggle_chat();
    }
}

void on_dock_right_tap(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    lv_event_stop_bubbling(e);
    ui_lcd_note_user_touch();
    if (s_xz_state == XiaozhiState::Speaking) {
        ui_lcd_get_display_audio(nullptr, &s_cached_vol_pct);
        s_cached_vol_pct = (s_cached_vol_pct <= 90) ? static_cast<uint8_t>(s_cached_vol_pct + 10) : 100;
        board_audio_set_volume(s_cached_vol_pct);
        ui_lcd_request_save_volume(s_cached_vol_pct);
    }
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
    if (st == XiaozhiState::Connecting) return kEmotionAmber;
    if (st == XiaozhiState::Listening || st == XiaozhiState::FollowUp) return s_cfg.listen_color;
    if (st == XiaozhiState::Thinking) return s_cfg.think_color;
    if (st == XiaozhiState::Speaking) return s_cfg.speak_color;
    if (st == XiaozhiState::Error) return kEmotionRed;
    if (ui_lcd_is_night_mode()) return dim_hex_for_night(s_cfg.idle_color);
    return s_cfg.idle_color;
}

int style_border_width(uint8_t style) {
    if (style == kStyleCyberNeon) return 11;
    if (style == kStyleMecha) return 4;
    if (is_wxrdie_style(style)) return 5;
    return 0;
}

void set_eye_visible(EyeParts& eye, bool visible) {
    set_visible(eye.body, visible);
    if (!visible) {
        set_visible(eye.img_sclera, false);
        set_visible(eye.img_iris, false);
        set_visible(eye.img_prop, false);
        set_visible(eye.iris, false);
        set_visible(eye.pupil, false);
        set_visible(eye.shine1, false);
        set_visible(eye.shine2, false);
        set_visible(eye.fx_lbl, false);
        set_visible(eye.heart_l, false);
        set_visible(eye.heart_r, false);
        set_visible(eye.heart_m, false);
        set_visible(eye.heart_b, false);
        set_visible(eye.lid_top, false);
        set_visible(eye.lid_bot, false);
        set_visible(eye.blush, false);
        set_visible(eye.tear, false);
    }
}

void apply_eye_theme(EyeParts& eye, uint8_t style, uint32_t eye_hex, uint32_t bg_hex, uint8_t glow,
                     XiaozhiEmotion emo = XiaozhiEmotion::Neutral) {
    lv_color_t eye_col = lv_color_hex(eye_hex);
    lv_color_t bg_col = lv_color_hex(bg_hex);
    const bool wx3d = is_wxrdie_style(style) && s_3d.ready;

    if (is_wxrdie_style(style)) {
        const bool angry = (emo == XiaozhiEmotion::Angry);
        uint32_t lid_top_col = angry ? 0xF87171 : 0xFFF0E4;
        uint32_t lid_bot_col = angry ? 0xDC2626 : 0xEEB391;
        uint32_t lid_line = angry ? 0x7F1D1D : 0x6B3E28;
        const bool pic = wx3d && backdrop_on();
        lv_obj_set_style_bg_color(eye.lid_top, lv_color_hex(lid_top_col), 0);
        lv_obj_set_style_bg_grad_color(eye.lid_top, lv_color_hex(lid_bot_col), 0);
        lv_obj_set_style_bg_grad_dir(eye.lid_top, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_border_color(eye.lid_top, lv_color_hex(lid_line), 0);
        lv_obj_set_style_border_opa(eye.lid_top, LV_OPA_70, 0);
        // lid_pic shows the skin, over it comes only the lash line
        lv_obj_set_style_border_width(eye.lid_top, pic ? 3 : 2, 0);
        lv_obj_set_style_border_side(eye.lid_top, pic ? LV_BORDER_SIDE_BOTTOM : LV_BORDER_SIDE_FULL, 0);
        lv_obj_set_style_border_post(eye.lid_top, true, 0);
        if (pic) lv_obj_set_style_radius(eye.lid_top, 0, 0);
        set_visible(eye.lid_pic, pic);
        if (pic && eye.lid_pic) lv_img_set_src(eye.lid_pic, &s_lid_dsc[angry ? 1 : 0]);
        lv_obj_set_style_bg_opa(eye.lid_top, pic ? LV_OPA_TRANSP : LV_OPA_COVER, 0);

        lv_obj_set_style_bg_color(eye.lid_bot, lv_color_hex(lid_top_col), 0);
        lv_obj_set_style_bg_grad_color(eye.lid_bot, lv_color_hex(lid_bot_col), 0);
        lv_obj_set_style_bg_grad_dir(eye.lid_bot, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_border_width(eye.lid_bot, 2, 0);
        lv_obj_set_style_border_color(eye.lid_bot, lv_color_hex(lid_line), 0);
        lv_obj_set_style_border_opa(eye.lid_bot, LV_OPA_70, 0);
    } else {
        lv_obj_set_style_bg_color(eye.lid_top, bg_col, 0);
        lv_obj_set_style_bg_grad_dir(eye.lid_top, LV_GRAD_DIR_NONE, 0);
        lv_obj_set_style_border_width(eye.lid_top, 0, 0);
        lv_obj_set_style_bg_color(eye.lid_bot, bg_col, 0);
        lv_obj_set_style_bg_grad_dir(eye.lid_bot, LV_GRAD_DIR_NONE, 0);
        lv_obj_set_style_border_width(eye.lid_bot, 0, 0);
    }

    int border_w = wx3d ? 0 : style_border_width(style);
    lv_obj_set_style_border_width(eye.body, border_w, 0);
    lv_obj_set_style_border_color(eye.body, eye_col, 0);
    lv_obj_set_style_border_opa(eye.body, LV_OPA_COVER, 0);

    // Use O(1) outline glow instead of CPU-heavy LVGL software shadow blur
    int outline_w = 0;
    lv_opa_t outline_opa = LV_OPA_TRANSP;
    if (glow > 0 && !wx3d) {
        if (style == kStyleCyberNeon) {
            outline_w = std::min(5, std::max(2, (static_cast<int>(glow) * 5) / 100));
            outline_opa = static_cast<lv_opa_t>((static_cast<int>(glow) * 140) / 100);
        } else if (is_wxrdie_style(style)) {
            outline_w = std::min(5, std::max(2, (static_cast<int>(glow) * 5) / 100));
            outline_opa = static_cast<lv_opa_t>((static_cast<int>(glow) * 130) / 100);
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
        case kStyleWxrdie:
        case kStyleWxrdie3: {
            if (wx3d) {
                lv_obj_set_style_bg_opa(eye.body, LV_OPA_TRANSP, 0);
                lv_obj_set_style_radius(eye.lid_top, (emo == XiaozhiEmotion::Angry) ? 10 : 28, 0);
                lv_obj_set_style_radius(eye.lid_bot, 48, 0);
                break;
            }
            const bool angry = (emo == XiaozhiEmotion::Angry);
            const bool money = (emo == XiaozhiEmotion::Happy);
            const bool loving = (emo == XiaozhiEmotion::Loving);
            const bool cool = (emo == XiaozhiEmotion::Cool);

            // Bright crisp 3D vinyl sclera with dark socket outline so eyes pop on light skin bg
            uint32_t sclera_hex = 0xFFFDF8;
            uint32_t socket_hex = 0x2A1A12;
            if (angry) {
                sclera_hex = 0xFFF5E6;
                socket_hex = 0x7F1D1D;
            } else if (money) {
                sclera_hex = 0x0A2411;
                socket_hex = 0x15803D;
            } else if (loving) {
                sclera_hex = 0xFFF1F2;
                socket_hex = 0xBE123C;
            }

            lv_obj_set_style_bg_color(eye.body, lv_color_hex(sclera_hex), 0);
            lv_obj_set_style_bg_opa(eye.body, LV_OPA_COVER, 0);
            lv_obj_set_style_border_color(eye.body, lv_color_hex(socket_hex), 0);

            // 2-tone toxic/acid green iris (or fiery crimson/amber in Angry, bright lime in Cool)
            uint32_t iris_fill = angry ? 0xDC2626 : (cool ? 0x84CC16 : eye_hex);
            uint32_t iris_ring = angry ? 0xFB923C : (cool ? 0xD9F99D : 0xA3E635);
            if (emo == XiaozhiEmotion::Sad || emo == XiaozhiEmotion::Sleepy) {
                iris_fill = 0x16A34A;
                iris_ring = 0x86EFAC;
            }
            if (eye.iris) {
                lv_obj_set_style_bg_color(eye.iris, lv_color_hex(iris_fill), 0);
                lv_obj_set_style_bg_opa(eye.iris, LV_OPA_COVER, 0);
                lv_obj_set_style_border_width(eye.iris, 7, 0);
                lv_obj_set_style_border_color(eye.iris, lv_color_hex(iris_ring), 0);
                lv_obj_set_style_border_opa(eye.iris, LV_OPA_COVER, 0);
                lv_obj_set_style_radius(eye.iris, LV_RADIUS_CIRCLE, 0);
            }

            lv_obj_set_style_bg_color(eye.pupil, lv_color_hex(0x0A0807), 0);
            lv_obj_set_style_bg_opa(eye.pupil, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(eye.pupil, LV_RADIUS_CIRCLE, 0);

            lv_obj_set_style_bg_color(eye.shine1, lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_bg_opa(eye.shine1, LV_OPA_90, 0);
            lv_obj_set_style_radius(eye.shine1, LV_RADIUS_CIRCLE, 0);

            lv_obj_set_style_bg_color(eye.shine2, lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_bg_opa(eye.shine2, LV_OPA_70, 0);
            lv_obj_set_style_radius(eye.shine2, LV_RADIUS_CIRCLE, 0);

            if (eye.fx_lbl) {
                lv_obj_set_style_text_color(eye.fx_lbl, lv_color_hex(0x4ADE80), 0);
            }

            lv_obj_set_style_radius(eye.lid_top, angry ? 8 : 20, 0);
            lv_obj_set_style_radius(eye.lid_bot, 48, 0);
            break;
        }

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
                       int top_lid, int bot_lid, int gx, int gy, uint8_t amp, bool show_blush,
                       int iris_pct = 68, int pupil_pct = 56) {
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
    } else if (is_wxrdie_style(style)) {
        radius = min_dim / 2;
    }

    int body_gx = (style == kStyleKawaii || is_wxrdie_style(style)) ? (gx / 3) : gx;
    int body_gy = (style == kStyleKawaii || is_wxrdie_style(style)) ? (gy / 3) : gy;
    int ex = std::clamp(cx - w / 2 + body_gx, 6, 474 - w);
    int ey = std::clamp(cy - h / 2 + body_gy, 42, 376 - h);

    set_visible(eye.body, true);
    set_geom(eye.body, eye.body_g, ex, ey, w, h);
    if (radius != eye.last_radius) {
        lv_obj_set_style_radius(eye.body, radius, 0);
        eye.last_radius = radius;
    }

    const int inner_w = std::max(0, w - 2 * border_w);
    const int inner_h = std::max(0, h - 2 * border_w);
    const bool open_enough = (h > 44 && top_lid < (h * 55) / 100);

    if (!is_wxrdie_style(style)) {
        set_visible(eye.img_sclera, false);
        set_visible(eye.img_iris, false);
        set_visible(eye.img_prop, false);
        set_visible(eye.iris, false);
        set_visible(eye.fx_lbl, false);
        set_visible(eye.heart_l, false);
        set_visible(eye.heart_r, false);
        set_visible(eye.heart_m, false);
        set_visible(eye.heart_b, false);
        set_visible(eye.tear, false);
    }

    if (is_wxrdie_style(style)) {
        const bool wx3d = s_3d.ready;
        const bool money = (s_emotion == XiaozhiEmotion::Laughing);  // IMG_3344
        const bool loving = (s_emotion == XiaozhiEmotion::Loving);
        const bool sad = (s_emotion == XiaozhiEmotion::Sad || s_xz_state == XiaozhiState::Error);
        const bool angry = (s_emotion == XiaozhiEmotion::Angry);

        if (wx3d) {
            set_visible(eye.iris, false);
            set_visible(eye.pupil, false);
            set_visible(eye.shine1, false);
            set_visible(eye.shine2, false);
            set_visible(eye.fx_lbl, false);
            set_visible(eye.heart_l, false);
            set_visible(eye.heart_r, false);
            set_visible(eye.heart_m, false);
            set_visible(eye.heart_b, false);
            set_visible(eye.blush, false);  // Subsurface cheek blush is already raytraced on 3D face

            if ((loving || money) && open_enough) {
                // Free-standing 3D Jelly Heart (IMG_3332) or 3D Emerald '$' (IMG_3344) floating directly on 3D face!
                set_visible(eye.body, false);
                set_visible(eye.img_sclera, false);
                set_visible(eye.img_iris, false);
                const lv_img_dsc_t* prop = loving ? &s_3d.heart : &s_3d.dollar;
                if (eye.img_prop) {
                    if (eye.last_prop_src != prop) {
                        lv_img_set_src(eye.img_prop, prop);
                        eye.last_prop_src = prop;
                    }
                    int beat = loving ? static_cast<int>(3.0f * std::sinf(static_cast<float>(s_frame_cnt) * 0.20f)) : 0;
                    int pw = static_cast<int>(prop->header.w);
                    int ph = static_cast<int>(prop->header.h);
                    set_visible(eye.img_prop, true);
                    set_geom(eye.img_prop, eye.img_prop_g,
                             cx - pw / 2 + gx / 3,
                             cy - ph / 2 + gy / 3 - beat,
                             pw, ph);
                }
                top_lid = 0;
                bot_lid = 0;
            } else {
                set_visible(eye.img_prop, false);
                set_visible(eye.body, true);
                if (eye.img_sclera) {
                    int sw = static_cast<int>(s_3d.sclera.header.w);
                    int sh = static_cast<int>(s_3d.sclera.header.h);
                    set_visible(eye.img_sclera, true);
                    set_geom(eye.img_sclera, eye.img_sclera_g, (w - sw) / 2, (h - sh) / 2, sw, sh);
                }
                if (eye.img_iris && h > 30) {
                    const lv_img_dsc_t* isrc = angry ? &s_3d.iris_ruby : &s_3d.iris_emerald;
                    if (eye.last_iris_src != isrc) {
                        lv_img_set_src(eye.img_iris, isrc);
                        eye.last_iris_src = isrc;
                    }
                    int iw = static_cast<int>(isrc->header.w);
                    int ih = static_cast<int>(isrc->header.h);
                    int max_dx = std::max(0, (w - iw) / 2 - 4);
                    int max_dy = std::max(0, (h - ih) / 2 - 4);
                    int ix = (w - iw) / 2 + std::clamp((gx * 82) / 100, -max_dx, max_dx);
                    int iy = (h - ih) / 2 + 2 + std::clamp((gy * 82) / 100, -max_dy, max_dy);
                    set_visible(eye.img_iris, true);
                    set_geom(eye.img_iris, eye.img_iris_g, ix, iy, iw, ih);
                } else {
                    set_visible(eye.img_iris, false);
                }
            }

            if (sad && eye.tear) {
                int drop_anim = static_cast<int>((s_frame_cnt * 2U) % 38U);
                int tx = is_left ? (ex + 12) : (ex + w - 30);
                int ty = std::min(340, ey + h - 12);
                set_visible(eye.tear, true);
                set_geom(eye.tear, eye.tear_g, tx, ty, 18, 64 + (drop_anim / 2));
            } else {
                set_visible(eye.tear, false);
            }
        } else if (money && open_enough) {
            // IMG_3344: glowing green $$ eyes
            set_visible(eye.iris, false);
            set_visible(eye.pupil, false);
            set_visible(eye.shine1, false);
            set_visible(eye.shine2, false);
            set_visible(eye.heart_l, false);
            set_visible(eye.heart_r, false);
            set_visible(eye.heart_m, false);
            set_visible(eye.heart_b, false);
            if (eye.fx_lbl) {
                set_visible(eye.fx_lbl, true);
                lv_obj_align(eye.fx_lbl, LV_ALIGN_CENTER, gx / 4, gy / 4);
            }
        } else if (loving && open_enough) {
            // IMG_3332: glossy red heart eyes (zero-rotation 4-part clay heart)
            set_visible(eye.iris, false);
            set_visible(eye.pupil, false);
            set_visible(eye.fx_lbl, false);
            int hs = std::clamp(std::min(inner_w, inner_h) * 68 / 100, 42, 86);
            int hcx = inner_w / 2 + std::clamp(gx / 3, -10, 10);
            int hcy = inner_h / 2 + std::clamp(gy / 3, -8, 8);
            int lobe = (hs * 52) / 100;
            int top_y = hcy - (hs * 44) / 100;
            set_visible(eye.heart_l, true);
            set_geom(eye.heart_l, eye.heart_l_g, hcx - lobe + 4, top_y, lobe, lobe);
            set_visible(eye.heart_r, true);
            set_geom(eye.heart_r, eye.heart_r_g, hcx - 4, top_y, lobe, lobe);
            int mw = (hs * 76) / 100;
            int mh = (hs * 34) / 100;
            set_visible(eye.heart_m, true);
            set_geom(eye.heart_m, eye.heart_m_g, hcx - mw / 2, top_y + (lobe * 52) / 100, mw, mh);
            int bw = (hs * 42) / 100;
            int bh = (hs * 30) / 100;
            set_visible(eye.heart_b, true);
            set_geom(eye.heart_b, eye.heart_b_g, hcx - bw / 2, top_y + (lobe * 86) / 100, bw, bh);

            int s1 = std::clamp(lobe / 3, 10, 18);
            set_visible(eye.shine1, true);
            set_geom(eye.shine1, eye.shine1_g, hcx - lobe + 10, top_y + 6, s1, s1);
            set_visible(eye.shine2, false);
        } else if (h > 36 && inner_w > 28) {
            // Iconic THE WXRDIE big glossy 2-tone neon green iris + deep black pupil
            set_visible(eye.fx_lbl, false);
            set_visible(eye.heart_l, false);
            set_visible(eye.heart_r, false);
            set_visible(eye.heart_m, false);
            set_visible(eye.heart_b, false);

            int iris_d = std::clamp((std::min(inner_w, inner_h) * iris_pct) / 100, 32, 98);
            int max_dx = std::max(0, (inner_w - iris_d) / 2 - 2);
            int max_dy = std::max(0, (inner_h - iris_d) / 2 - 2);
            int ix = (inner_w - iris_d) / 2 + std::clamp((gx * 72) / 100, -max_dx, max_dx);
            int iy = (inner_h - iris_d) / 2 + std::clamp((gy * 72) / 100, -max_dy, max_dy);
            set_visible(eye.iris, true);
            set_geom(eye.iris, eye.iris_g, ix, iy, iris_d, iris_d);

            int pd = std::max(14, (iris_d * pupil_pct) / 100);
            int px = ix + (iris_d - pd) / 2;
            int py = iy + (iris_d - pd) / 2;
            set_visible(eye.pupil, true);
            set_geom(eye.pupil, eye.pupil_g, px, py, pd, pd);

            if (open_enough) {
                int s1 = std::clamp(iris_d / 4, 12, 24);
                int s2 = std::clamp(s1 * 45 / 100, 6, 11);
                set_visible(eye.shine1, true);
                set_geom(eye.shine1, eye.shine1_g,
                         ix + std::max(4, iris_d / 6), iy + std::max(4, iris_d / 6), s1, s1);
                set_visible(eye.shine2, true);
                set_geom(eye.shine2, eye.shine2_g,
                         ix + iris_d - s2 - std::max(6, iris_d / 5),
                         iy + iris_d - s2 - std::max(6, iris_d / 5), s2, s2);
            } else {
                set_visible(eye.shine1, false);
                set_visible(eye.shine2, false);
            }
        } else {
            set_visible(eye.iris, false);
            set_visible(eye.pupil, false);
            set_visible(eye.shine1, false);
            set_visible(eye.shine2, false);
            set_visible(eye.fx_lbl, false);
            set_visible(eye.heart_l, false);
            set_visible(eye.heart_r, false);
            set_visible(eye.heart_m, false);
            set_visible(eye.heart_b, false);
        }

        if (show_blush) {
            int bx = is_left ? std::max(8, ex - 2) : std::min(480 - 46, ex + w - 36);
            int by = std::min(360, ey + h + 4);
            set_visible(eye.blush, true);
            set_pos_cached(eye.blush, eye.blush_g, bx, by);
        } else {
            set_visible(eye.blush, false);
        }

        // IMG_3350: smooth streaming blue tears when Sad
        if (sad && eye.tear) {
            int drop_anim = static_cast<int>((s_frame_cnt * 2U) % 36U);
            int tx = ex + w / 2 - 8;
            int ty = std::min(358, ey + h - 4 + (drop_anim / 2));
            set_visible(eye.tear, true);
            set_geom(eye.tear, eye.tear_g, tx, ty, 16, 24 + (drop_anim / 3));
        } else {
            set_visible(eye.tear, false);
        }
    } else if (style == kStyleKawaii) {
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
    const bool clay_lid = backdrop_on() && eye.lid_pic;
    if (top_lid <= (clay_lid ? 10 : 0)) {
        set_visible(eye.lid_top, false);
    } else {
        set_visible(eye.lid_top, true);
        int half = w / 2 + 3;
        if (clay_lid) {  // the lash line is as wide as the round eye at that height
            const float r = static_cast<float>(std::min(w, h)) * 0.48f;
            const float up = r - static_cast<float>(top_lid);
            if (up > 0.0f) half -= static_cast<int>(r - std::sqrt(std::max(0.0f, r * r - up * up)));
        }
        set_geom(eye.lid_top, eye.lid_top_g, ex + w / 2 - half, ey - 3, half * 2, top_lid + 4);
        if (clay_lid) {
            const int inset = lv_obj_get_style_border_width(eye.lid_top, 0) + lv_obj_get_style_pad_left(eye.lid_top, 0);
            // The lid sits on the eye socket, whatever the size of the eye
            lv_obj_set_pos(eye.lid_pic, half - wxrdie3d::kLidW / 2 - inset, (h + 6 - wxrdie3d::kLidH) / 2 - inset);
        }
    }

    if (bot_lid <= (is_wxrdie_style(s_cfg.style) ? 10 : 0)) {
        set_visible(eye.lid_bot, false);
    } else {
        set_visible(eye.lid_bot, true);
        set_geom(eye.lid_bot, eye.lid_bot_g, ex - 3, ey + h - bot_lid - 1, w + 6, bot_lid + 4);
    }
}

void layout_wxrdie_mouth(bool visible, XiaozhiState st, XiaozhiEmotion emo, uint8_t amp, int gx, bool snap = false) {
    if (!s_mouth.cavity) return;
    set_visible(s_lips_img, false);
    if (!visible) {
        set_visible(s_mouth.cavity, false);
        set_visible(s_pacifier_img, false);
        return;
    }

    uint32_t focus_rem = 0;
    const bool focus_on = ui_lcd_get_focus_state(&focus_rem);
    const bool use_pacifier = s_3d.ready &&
                              (st == XiaozhiState::Idle) &&
                              (emo == XiaozhiEmotion::Sleepy ||
                               (emo == XiaozhiEmotion::Neutral && focus_on));
    if (use_pacifier && s_pacifier_img) {
        set_visible(s_mouth.cavity, false);
        int pw = static_cast<int>(s_3d.pacifier.header.w);
        int ph = static_cast<int>(s_3d.pacifier.header.h);
        int bob = static_cast<int>(2.0f * std::sinf(static_cast<float>(s_frame_cnt) * 0.11f));
        set_visible(s_pacifier_img, true);
        set_geom(s_pacifier_img, s_pacifier_g,
                 240 - pw / 2 + gx / 5,
                 kWxrdieMouthCenterY - ph / 2 + 6 + bob,
                 pw, ph);
        return;
    }
    set_visible(s_pacifier_img, false);

    const bool sad_lips = (emo == XiaozhiEmotion::Sad);
    const bool closed = st != XiaozhiState::Speaking && emo != XiaozhiEmotion::Angry && emo != XiaozhiEmotion::Laughing &&
                        emo != XiaozhiEmotion::Surprised && emo != XiaozhiEmotion::Happy;
    if (closed && backdrop_on() && s_lips_img) {
        const lv_img_dsc_t* src = &s_lips_dsc[sad_lips ? 1 : 0];
        if (lv_img_get_src(s_lips_img) != src) lv_img_set_src(s_lips_img, src);
        const int side = (emo == XiaozhiEmotion::Thinking || emo == XiaozhiEmotion::Confused) ? 12 : 0;
        const int bob = (st == XiaozhiState::Idle) ? static_cast<int>(1.6f * std::sinf(static_cast<float>(s_frame_cnt) * 0.08f)) : 0;
        set_visible(s_mouth.cavity, false);
        set_visible(s_lips_img, true);
        set_geom(s_lips_img, s_lips_g, 240 - wxrdie3d::kLipsW / 2 + std::clamp(gx / 4, -8, 8) + side,
                 kWxrdieMouthCenterY - 32 + bob, wxrdie3d::kLipsW, wxrdie3d::kLipsH);
        return;
    }

    // Subtle idle breathing pulse
    int breath = (st == XiaozhiState::Idle && emo == XiaozhiEmotion::Neutral)
                     ? static_cast<int>(2.5f * std::sinf(static_cast<float>(s_frame_cnt) * 0.08f))
                     : 0;

    int target_mw = 112;
    int target_mh = 42 + breath;
    int target_mx = std::clamp(gx / 4, -8, 8);
    int target_my = kWxrdieMouthCenterY;
    int mrad = 22;
    bool show_top_teeth = true;
    bool show_bot_teeth = true;
    bool show_tongue = true;
    bool gap_tooth = true;  // Iconic missing bottom tooth like IMG_3335
    uint32_t border_hex = 0x2A1A12;
    uint32_t tooth_hex = 0xFFFDF7;

    if (st == XiaozhiState::Speaking) {
        int open = 34 + (static_cast<int>(amp) * 46) / 100;
        target_mw = 104 + (static_cast<int>(amp) * 40) / 100;
        target_mh = std::clamp(open, 34, 80);
        mrad = std::min(target_mh / 2, 32);
        show_tongue = (amp >= 28);
    } else if (st == XiaozhiState::Listening) {
        target_mw = 88;
        target_mh = 38;
        mrad = 21;
        show_bot_teeth = false;
    } else if (st == XiaozhiState::Thinking) {
        target_mw = 72;
        target_mh = 26;
        mrad = 13;
        target_mx += 14;
        show_bot_teeth = false;
    }

    switch (emo) {
        case XiaozhiEmotion::Happy:
            target_mw = 180;
            target_mh = 68 + static_cast<int>(s_amb_beat_energy / 8U);
            mrad = 32;
            show_top_teeth = true;
            show_bot_teeth = true;
            show_tongue = true;
            border_hex = 0x166534;
            break;
        case XiaozhiEmotion::Laughing: {
            int bounce = static_cast<int>(5.0f * std::sinf(static_cast<float>(s_frame_cnt) * 0.45f)) +
                         static_cast<int>(s_amb_beat_energy / 7U);
            target_mw = 188;
            target_mh = 72 + bounce;
            mrad = 34;
            show_top_teeth = true;
            show_bot_teeth = true;
            show_tongue = true;
            border_hex = 0x2A1A12;
            break;
        }
        case XiaozhiEmotion::Angry:
            // IMG_3346: wide fiery devil grin with yellowish fangs
            target_mw = 234;
            target_mh = 68;
            mrad = 24;
            show_top_teeth = true;
            show_bot_teeth = true;
            show_tongue = false;
            gap_tooth = false;
            border_hex = 0x7F1D1D;
            tooth_hex = 0xFDE68A;
            break;
        case XiaozhiEmotion::Loving:
            target_mw = 82;
            target_mh = 42;
            mrad = 22;
            show_top_teeth = true;
            show_bot_teeth = false;
            show_tongue = true;
            border_hex = 0x9F1239;
            break;
        case XiaozhiEmotion::Winking:
            target_mw = 108;
            target_mh = 42;
            target_mx += 14;
            mrad = 24;
            show_top_teeth = true;
            show_bot_teeth = true;
            show_tongue = false;
            break;
        case XiaozhiEmotion::Surprised:
            target_mw = 72;
            target_mh = 70;
            mrad = 35;
            show_top_teeth = false;
            show_bot_teeth = false;
            show_tongue = true;
            break;
        case XiaozhiEmotion::Thinking:
            target_mw = 72;
            target_mh = 26;
            target_mx += 18;
            mrad = 13;
            show_top_teeth = true;
            show_bot_teeth = false;
            show_tongue = false;
            break;
        case XiaozhiEmotion::Sad:
            target_mw = 88;
            target_mh = 26;
            target_my += 10;
            mrad = 13;
            show_top_teeth = true;
            show_bot_teeth = false;
            show_tongue = false;
            border_hex = 0x334155;
            break;
        case XiaozhiEmotion::Sleepy:
            target_mw = 80;
            target_mh = 36;
            mrad = 18;
            show_top_teeth = false;
            show_bot_teeth = false;
            show_tongue = false;
            break;
        case XiaozhiEmotion::Confused:
            target_mw = 80;
            target_mh = 28;
            target_mx -= 16;
            mrad = 14;
            show_top_teeth = true;
            show_bot_teeth = false;
            show_tongue = false;
            break;
        case XiaozhiEmotion::Cool:
            target_mw = 112;
            target_mh = 34;
            target_mx += 10;
            mrad = 20;
            show_top_teeth = true;
            show_bot_teeth = false;
            show_tongue = false;
            break;
        default:
            break;
    }

    if (snap || !s_anim.initialized) {
        s_anim.mw = static_cast<float>(target_mw);
        s_anim.mh = static_cast<float>(target_mh);
        s_anim.mx = static_cast<float>(target_mx);
        s_anim.my = static_cast<float>(target_my);
    } else {
        const float m_alpha = (st == XiaozhiState::Speaking) ? 0.36f : 0.24f;
        s_anim.mw = lerpf(s_anim.mw, static_cast<float>(target_mw), m_alpha);
        s_anim.mh = lerpf(s_anim.mh, static_cast<float>(target_mh), m_alpha);
        s_anim.mx = lerpf(s_anim.mx, static_cast<float>(target_mx), 0.22f);
        s_anim.my = lerpf(s_anim.my, static_cast<float>(target_my), 0.22f);
    }

    int mw = std::clamp(static_cast<int>(s_anim.mw + 0.5f), 52, 260);
    int mh = std::clamp(static_cast<int>(s_anim.mh + 0.5f), 22, 86);
    int mx_ofs = static_cast<int>(s_anim.mx + 0.5f);
    int my = static_cast<int>(s_anim.my + 0.5f);
    mrad = std::min(mrad, mh / 2);

    set_visible(s_mouth.cavity, true);
    int cx = 240 - mw / 2 + mx_ofs;
    int cy = my - mh / 2;
    set_geom(s_mouth.cavity, s_mouth.cavity_g, cx, cy, mw, mh);

    if (mrad != s_mouth.last_radius) {
        lv_obj_set_style_radius(s_mouth.cavity, mrad, 0);
        s_mouth.last_radius = mrad;
    }
    if (border_hex != s_mouth.last_border_hex) {
        lv_obj_set_style_border_color(s_mouth.cavity, lv_color_hex(border_hex), 0);
        s_mouth.last_border_hex = border_hex;
    }

    const int inner_w = std::max(0, mw - 8);
    const int inner_h = std::max(0, mh - 8);
    const bool need_tooth_col = (tooth_hex != s_mouth.last_tooth_hex);
    if (need_tooth_col) {
        s_mouth.last_tooth_hex = tooth_hex;
        const bool fang = (tooth_hex == 0xFDE68A);
        auto paint = [fang](lv_obj_t* t) {
            if (!t) return;
            lv_obj_set_style_bg_color(t, lv_color_hex(fang ? 0xFEF9C3 : 0xFFFFFF), 0);
            lv_obj_set_style_bg_grad_color(t, lv_color_hex(fang ? 0xFACC15 : 0xDBEAFE), 0);
        };
        for (lv_obj_t* t : s_mouth.teeth_top) paint(t);
        for (lv_obj_t* t : s_mouth.teeth_bot) paint(t);
    }

    // Tongue peeking inside cavity
    if (show_tongue && inner_h >= 24 && s_mouth.tongue) {
        int tw = std::clamp((inner_w * 46) / 100, 32, 92);
        int th = std::clamp((inner_h * 48) / 100, 14, 30);
        set_visible(s_mouth.tongue, true);
        set_geom(s_mouth.tongue, s_mouth.tongue_g, (inner_w - tw) / 2, inner_h - th + 4, tw, th);
    } else {
        set_visible(s_mouth.tongue, false);
    }

    // Top row of teeth (5 blocky/vinyl teeth like THE WXRDIE art)
    const int pad_x = 12;
    const int span_w = std::max(20, inner_w - pad_x * 2);
    if (show_top_teeth && inner_h >= 16) {
        const int gap_px = 4;
        // A small mouth shows two baby front teeth, a wide grin the whole row
        const int count = (mw >= kWideMouth) ? kWxrdieTopTeeth : 2;
        const int tw = (count == 2) ? std::clamp(inner_w / 5, 12, 22)
                                    : std::max(10, (span_w - gap_px * (count - 1)) / count);
        const int th = std::clamp(inner_h * 34 / 100, 10, 20);
        const int total_w = tw * count + gap_px * (count - 1);
        const int start_x = (inner_w - total_w) / 2;
        for (int i = 0; i < kWxrdieTopTeeth; ++i) {
            lv_obj_t* t = s_mouth.teeth_top[i];
            if (!t) continue;
            set_visible(t, i < count);
            if (i >= count) continue;
            set_geom(t, s_mouth.top_g[i], start_x + i * (tw + gap_px), -2, tw, th);
        }
    } else {
        for (int i = 0; i < kWxrdieTopTeeth; ++i) {
            set_visible(s_mouth.teeth_top[i], false);
        }
    }

    // Bottom row of teeth (4 teeth across 5 slots, leaving slot 2 missing when gap_tooth=true like IMG_3335!)
    if (show_bot_teeth && inner_h >= 34 && mw >= kWideMouth) {
        const int slots = gap_tooth ? 5 : kWxrdieBotTeeth;
        const int gap_px = 4;
        const int tw = std::max(10, (span_w - gap_px * (slots - 1)) / slots);
        const int th = std::clamp(inner_h * 30 / 100, 9, 18);
        const int total_w = tw * slots + gap_px * (slots - 1);
        const int start_x = (inner_w - total_w) / 2;
        for (int i = 0; i < kWxrdieBotTeeth; ++i) {
            lv_obj_t* t = s_mouth.teeth_bot[i];
            if (!t) continue;
            int slot_idx = (gap_tooth && i >= 2) ? (i + 1) : i;
            set_visible(t, true);
            set_geom(t, s_mouth.bot_g[i], start_x + slot_idx * (tw + gap_px), inner_h - th + 2, tw, th);
        }
    } else {
        for (int i = 0; i < kWxrdieBotTeeth; ++i) {
            set_visible(s_mouth.teeth_bot[i], false);
        }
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

    // Freeze redraws (0 FPS) after the first Connecting frame so Core 0, L1 caches, and PSRAM stay free for TLS
    if (s_xz_state == XiaozhiState::Connecting && s_prev_xz_state == XiaozhiState::Connecting) {
        return;
    }

    if (s_emotion != XiaozhiEmotion::Neutral && s_emotion_until_ms > 0 && t_ms >= s_emotion_until_ms) {
        s_emotion = XiaozhiEmotion::Neutral;
        s_emotion_src = EmotionSource::None;
        s_emotion_until_ms = 0;
        s_amb_sleep_active = false;
    }

    // Priority State Machine:
    // (1) Hard Overrides: DoorUiEvent > XiaozhiState != Idle > Focus Pacifier > User Poke / Admin Test
    // (2) Ambient Acoustic Reaction (Idle only, active day & night unless Focus Mode is on)
    // (3) Weighted Idle Mood Cycling (6-12s natural transitions)
    uint32_t amb_focus_rem = 0;
    const bool focus_on = ui_lcd_get_focus_state(&amb_focus_rem);
    const bool ambient_allowed = (s_xz_state == XiaozhiState::Idle) && !focus_on;
    ambient_audio_set_suppressed(!ambient_allowed || !s_amb_cfg.ambient_audio_enabled);

    if (!ambient_allowed) {
        s_amb_beat_energy = 0;
        if (s_emotion_src == EmotionSource::IdleMood || s_emotion_src == EmotionSource::AmbientAudio) {
            s_emotion = XiaozhiEmotion::Neutral;
            s_emotion_src = EmotionSource::None;
            s_emotion_until_ms = 0;
            s_amb_sleep_active = false;
        }
    } else if (s_emotion_src != EmotionSource::HardOverride && !s_touch_down) {
        // Tier 2: Ambient Acoustic Reaction
        if (s_amb_cfg.ambient_audio_enabled) {
            AmbientAudioSnapshot snap{};
            ambient_audio_get_snapshot(&snap);
            s_amb_beat_energy = (snap.event_flags & kAmbientFlagMusicBeat) ? snap.beat_energy : 0U;

            // Wake up from LongSilence Sleepy as soon as sound returns
            if (s_amb_sleep_active && !(snap.event_flags & kAmbientFlagLongSilence)) {
                s_amb_sleep_active = false;
                if (s_emotion_src == EmotionSource::AmbientAudio && s_emotion == XiaozhiEmotion::Sleepy) {
                    s_emotion = XiaozhiEmotion::Neutral;
                    s_emotion_src = EmotionSource::None;
                    s_emotion_until_ms = 0;
                }
            }

            if ((snap.event_flags & kAmbientFlagSpike) && t_ms >= s_amb_spike_cd_ms) {
                s_emotion = XiaozhiEmotion::Surprised;
                s_emotion_src = EmotionSource::AmbientAudio;
                s_emotion_until_ms = t_ms + 1800;
                s_amb_spike_cd_ms = t_ms + 4000;
                s_amb_sleep_active = false;
            } else if ((snap.event_flags & kAmbientFlagLoudNoise) && t_ms >= s_amb_loud_cd_ms &&
                       !(s_emotion_src == EmotionSource::AmbientAudio && s_emotion == XiaozhiEmotion::Surprised)) {
                s_emotion = s_amb_loud_alt ? XiaozhiEmotion::Angry : XiaozhiEmotion::Confused;
                s_amb_loud_alt = !s_amb_loud_alt;
                s_emotion_src = EmotionSource::AmbientAudio;
                s_emotion_until_ms = t_ms + 2500;
                s_amb_loud_cd_ms = t_ms + 12000;
                s_amb_sleep_active = false;
            } else if ((snap.event_flags & kAmbientFlagMusicBeat) &&
                       !(s_emotion_src == EmotionSource::AmbientAudio &&
                         (s_emotion == XiaozhiEmotion::Surprised || s_emotion == XiaozhiEmotion::Confused ||
                          s_emotion == XiaozhiEmotion::Angry))) {
                if (s_emotion_src != EmotionSource::AmbientAudio ||
                    (s_emotion != XiaozhiEmotion::Laughing && s_emotion != XiaozhiEmotion::Happy)) {
                    s_emotion = ((esp_random() & 1U) == 0U) ? XiaozhiEmotion::Laughing : XiaozhiEmotion::Happy;
                }
                s_emotion_src = EmotionSource::AmbientAudio;
                s_emotion_until_ms = t_ms + 2000;
                s_amb_sleep_active = false;
            } else if ((snap.event_flags & kAmbientFlagSpeechChatter) && t_ms >= s_amb_speech_cd_ms &&
                       s_emotion_src != EmotionSource::AmbientAudio) {
                s_emotion = XiaozhiEmotion::Thinking;
                s_emotion_src = EmotionSource::AmbientAudio;
                s_emotion_until_ms = t_ms + 2500;
                s_amb_speech_cd_ms = t_ms + 7000;
                s_amb_sleep_active = false;
            } else if ((snap.event_flags & kAmbientFlagLongSilence) &&
                       s_emotion_src != EmotionSource::AmbientAudio) {
                s_emotion = XiaozhiEmotion::Sleepy;
                s_emotion_src = EmotionSource::AmbientAudio;
                s_emotion_until_ms = 0;  // Hold until sound or touch
                s_amb_sleep_active = true;
            }
        } else {
            s_amb_beat_energy = 0;
            if (s_emotion_src == EmotionSource::AmbientAudio) {
                s_emotion = XiaozhiEmotion::Neutral;
                s_emotion_src = EmotionSource::None;
                s_emotion_until_ms = 0;
                s_amb_sleep_active = false;
            }
        }

        // Tier 3: Weighted Idle Mood Cycling (6-12s)
        if (s_amb_cfg.mood_cycle_enabled && s_emotion_src != EmotionSource::AmbientAudio) {
            if (s_next_mood_ms == 0) {
                s_next_mood_ms = t_ms + static_cast<int64_t>(rand_range(6000, 12000));
            } else if (t_ms >= s_next_mood_ms) {
                const uint32_t interval_ms = rand_range(6000, 12000);
                s_next_mood_ms = t_ms + static_cast<int64_t>(interval_ms);
                const uint32_t r = rand_range(0, 99);
                if (r < 45U) {
                    s_emotion = XiaozhiEmotion::Neutral;
                    s_emotion_src = EmotionSource::None;
                    s_emotion_until_ms = 0;
                } else if (r < 60U) {
                    s_emotion = XiaozhiEmotion::Cool;
                    s_emotion_src = EmotionSource::IdleMood;
                    s_emotion_until_ms = t_ms + static_cast<int64_t>(rand_range(4200, 6200));
                } else if (r < 72U) {
                    s_wink_left_eye = ((esp_random() & 1U) != 0U);
                    s_emotion = XiaozhiEmotion::Winking;
                    s_emotion_src = EmotionSource::IdleMood;
                    s_emotion_until_ms = t_ms + static_cast<int64_t>(rand_range(1800, 2600));
                } else if (r < 82U) {
                    s_emotion = XiaozhiEmotion::Thinking;
                    s_emotion_src = EmotionSource::IdleMood;
                    s_emotion_until_ms = t_ms + static_cast<int64_t>(rand_range(3800, 5600));
                } else if (r < 92U) {
                    s_emotion = ((esp_random() & 1U) == 0U) ? XiaozhiEmotion::Happy : XiaozhiEmotion::Laughing;
                    s_emotion_src = EmotionSource::IdleMood;
                    s_emotion_until_ms = t_ms + static_cast<int64_t>(rand_range(3200, 4800));
                } else {
                    s_emotion = XiaozhiEmotion::Loving;
                    s_emotion_src = EmotionSource::IdleMood;
                    s_emotion_until_ms = t_ms + static_cast<int64_t>(rand_range(3400, 5000));
                }
            }
        } else if (!s_amb_cfg.mood_cycle_enabled && s_emotion_src == EmotionSource::IdleMood) {
            s_emotion = XiaozhiEmotion::Neutral;
            s_emotion_src = EmotionSource::None;
            s_emotion_until_ms = 0;
            s_next_mood_ms = 0;
        }
    } else {
        s_amb_beat_energy = 0;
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

    // 2. Natural & touch-tracking gaze (honors gaze_enabled, smooth 30fps easing)
    const bool state_changed = (s_xz_state != s_prev_xz_state);
    if (!s_cfg.gaze_enabled) {
        s_target_gaze_x = 0.0f;
        s_target_gaze_y = 0.0f;
        s_gaze_x = 0.0f;
        s_gaze_y = 0.0f;
    } else if (s_touch_down) {
        // Real-time 3D eyeball tracking toward the user's finger!
        s_gaze_x = lerpf(s_gaze_x, s_target_gaze_x, 0.28f);
        s_gaze_y = lerpf(s_gaze_y, s_target_gaze_y, 0.28f);
    } else if (s_xz_state == XiaozhiState::Thinking || s_emotion == XiaozhiEmotion::Thinking) {
        if (state_changed || t_ms >= s_next_gaze_ms) {
            static constexpr float kThinkX[4] = {-14.0f, 0.0f, 14.0f, 0.0f};
            s_think_step = state_changed ? 0 : static_cast<uint8_t>((s_think_step + 1) % 4);
            s_target_gaze_x = kThinkX[s_think_step];
            s_target_gaze_y = -16.0f;
            s_next_gaze_ms = t_ms + 1100;
        }
        s_gaze_x = lerpf(s_gaze_x, s_target_gaze_x, 0.14f);
        s_gaze_y = lerpf(s_gaze_y, s_target_gaze_y, 0.14f);
    } else if (s_emotion == XiaozhiEmotion::Confused) {
        s_target_gaze_x = 14.0f;
        s_target_gaze_y = -10.0f;
        s_gaze_x = lerpf(s_gaze_x, s_target_gaze_x, 0.16f);
        s_gaze_y = lerpf(s_gaze_y, s_target_gaze_y, 0.16f);
    } else if (s_xz_state == XiaozhiState::Listening || s_xz_state == XiaozhiState::Speaking) {
        s_target_gaze_x = 0.0f;
        s_target_gaze_y = 0.0f;
        s_gaze_x = lerpf(s_gaze_x, s_target_gaze_x, 0.18f);
        s_gaze_y = lerpf(s_gaze_y, s_target_gaze_y, 0.18f);
    } else {
        if (state_changed) {
            s_next_gaze_ms = t_ms + rand_range(2200, 4800);
        } else if (t_ms >= s_next_gaze_ms) {
            s_next_gaze_ms = t_ms + rand_range(2200, 4800);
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
        s_gaze_x = lerpf(s_gaze_x, s_target_gaze_x, 0.14f);
        s_gaze_y = lerpf(s_gaze_y, s_target_gaze_y, 0.14f);
    }
    s_prev_xz_state = s_xz_state;

    // 3. Live Mic VU/VAD & Smooth TTS Speaking Amplitude
    AmbientAudioSnapshot live_mic{};
    ambient_audio_get_snapshot(&live_mic);
    const float raw_mic = static_cast<float>(live_mic.rms_norm);
    s_live_mic_level = lerpf(s_live_mic_level, raw_mic, (raw_mic > s_live_mic_level) ? 0.55f : 0.22f);
    s_live_vad_speech = live_mic.vad_speech;
    if (s_xz_state == XiaozhiState::Listening) {
        update_state_pill();
    }

    const float raw_spk = (s_xz_state == XiaozhiState::Speaking)
                              ? static_cast<float>(board_audio_get_playback_level())
                              : 0.0f;
    s_smooth_speak_amp = lerpf(s_smooth_speak_amp, raw_spk, (raw_spk > s_smooth_speak_amp) ? 0.55f : 0.24f);
    uint8_t amp = static_cast<uint8_t>(std::clamp(static_cast<int>(s_smooth_speak_amp + 0.5f), 0, 100));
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
        int mic_boost = (static_cast<int>(s_live_mic_level) / 34) * 2;
        w_l = w_r = std::min(182, base_w + 10 + mic_boost);
        h_l = h_r = std::min(200, base_h + 12 + mic_boost);
    } else if (s_xz_state == XiaozhiState::Connecting) {
        w_l = w_r = std::min(182, base_w + 10);
        h_l = h_r = std::min(200, base_h + 12);
    } else if (s_xz_state == XiaozhiState::FollowUp) {
        w_l = w_r = std::min(182, base_w + 6);
        h_l = h_r = std::min(200, base_h + 6);
    } else if (s_xz_state == XiaozhiState::Speaking) {
        h_l = h_r = std::clamp(base_h - 6 + amp_boost, 60, 202);
        bot_lid_l = bot_lid_r = (h_l * 18) / 100 + (eye_amp / 6);
    }

    switch (s_emotion) {
        case XiaozhiEmotion::Happy:
            if (!is_wxrdie_style(s_cfg.style)) {
                bot_lid_l = bot_lid_r = (h_l * 45) / 100;
            } else {
                bot_lid_l = bot_lid_r = (h_l * 24) / 100;  // cheeks pushed up by the smile
            }
            break;
        case XiaozhiEmotion::Laughing:
            bot_lid_l = bot_lid_r = (h_l * (backdrop_on() ? 10 : 50)) / 100;
            break;
        case XiaozhiEmotion::Loving:
            w_l = w_r = std::min(182, w_l + 10);
            bot_lid_l = bot_lid_r = is_wxrdie_style(s_cfg.style) ? (h_l * 14) / 100 : (h_l * 30) / 100;
            break;
        case XiaozhiEmotion::Winking:
            if (backdrop_on()) {
                (s_wink_left_eye ? top_lid_l : top_lid_r) = (base_h * 94) / 100;
                (s_wink_left_eye ? bot_lid_l : bot_lid_r) = (base_h * 20) / 100;
            } else if (s_wink_left_eye) {
                h_l = std::max(14, base_h / 8);
                bot_lid_r = (h_r * 22) / 100;
            } else {
                h_r = std::max(14, base_h / 8);
                bot_lid_l = (h_l * 22) / 100;
            }
            break;
        case XiaozhiEmotion::Surprised:
            w_l = w_r = std::min(184, w_l + 14);
            h_l = h_r = std::min(204, h_l + 18);
            break;
        case XiaozhiEmotion::Thinking:
            top_lid_l = (h_l * 22) / 100;
            top_lid_r = (h_r * 10) / 100;
            break;
        case XiaozhiEmotion::Sleepy:
            top_lid_l = top_lid_r = (h_l * 56) / 100;
            break;
        case XiaozhiEmotion::Sad:
            top_lid_l = top_lid_r = (h_l * 38) / 100;
            break;
        case XiaozhiEmotion::Angry:
            top_lid_l = top_lid_r = (h_l * 44) / 100;
            break;
        case XiaozhiEmotion::Confused:
            top_lid_l = (h_l * 34) / 100;
            h_r = std::min(202, h_r + 14);
            break;
        case XiaozhiEmotion::Cool:
            top_lid_l = top_lid_r = (h_l * 38) / 100;
            bot_lid_l = bot_lid_r = (h_l * 24) / 100;
            break;
        default: {
            uint32_t frem = 0;
            const bool fon = ui_lcd_get_focus_state(&frem);
            if (is_wxrdie_style(s_cfg.style) && s_xz_state == XiaozhiState::Idle && fon) {
                // IMG_3349 pacifier DND pose: one eye closed plumply, the other half-lidded chill
                top_lid_l = (h_l * 34) / 100;
                if (backdrop_on()) top_lid_r = (h_r * 94) / 100;
                else h_r = std::max(18, base_h / 7);
            } else if (backdrop_on() && (s_xz_state == XiaozhiState::Idle || s_xz_state == XiaozhiState::Speaking)) {
                top_lid_l = top_lid_r = (h_l * (s_xz_state == XiaozhiState::Idle ? 28 : 14)) / 100;  // relaxed look
            }
            break;
        }
    }

    if (blink_close > 0.01f && backdrop_on()) {  // a real eyelid comes down
        const auto shut = [blink_close](int h) { return static_cast<int>(static_cast<float>(h) * blink_close * 0.94f); };
        top_lid_l = std::max(top_lid_l, shut(h_l));
        top_lid_r = std::max(top_lid_r, shut(h_r));
    } else if (blink_close > 0.01f) {
        h_l = std::max(12, static_cast<int>(static_cast<float>(h_l) * (1.0f - blink_close * 0.92f)));
        h_r = std::max(12, static_cast<int>(static_cast<float>(h_r) * (1.0f - blink_close * 0.92f)));
        if (h_l < 30) {
            top_lid_l = bot_lid_l = 0;
        }
        if (h_r < 30) {
            top_lid_r = bot_lid_r = 0;
        }
    }

    // Smooth 30fps interpolation for eye geometry, lids, iris/pupil dilation, and face background color
    const bool wxrdie = is_wxrdie_style(s_cfg.style);
    const bool wxrdie3 = (s_cfg.style == kStyleWxrdie3);
    const float target_iris = (s_emotion == XiaozhiEmotion::Surprised) ? 54.0f
                            : (s_emotion == XiaozhiEmotion::Angry) ? 62.0f
                            : 68.0f;
    const float target_pupil = (s_emotion == XiaozhiEmotion::Surprised) ? 38.0f
                             : (s_xz_state == XiaozhiState::Listening) ? 62.0f
                             : (s_emotion == XiaozhiEmotion::Angry) ? 48.0f
                             : 56.0f;
    const uint32_t target_bg = target_face_bg_hex(s_cfg.style, s_cfg.bg_color, s_emotion);
    const float tr = static_cast<float>((target_bg >> 16) & 0xFFU);
    const float tg = static_cast<float>((target_bg >> 8) & 0xFFU);
    const float tb = static_cast<float>(target_bg & 0xFFU);

    if (!s_anim.initialized) {
        s_anim.wl = static_cast<float>(w_l);
        s_anim.wr = static_cast<float>(w_r);
        s_anim.hl = static_cast<float>(h_l);
        s_anim.hr = static_cast<float>(h_r);
        s_anim.tl_l = static_cast<float>(top_lid_l);
        s_anim.tl_r = static_cast<float>(top_lid_r);
        s_anim.bl_l = static_cast<float>(bot_lid_l);
        s_anim.bl_r = static_cast<float>(bot_lid_r);
        s_anim.iris_pct = target_iris;
        s_anim.pupil_pct = target_pupil;
        s_anim.bg_r = tr;
        s_anim.bg_g = tg;
        s_anim.bg_b = tb;
        s_anim.initialized = true;
    } else {
        const float h_alpha = (blink_close > 0.01f) ? 0.58f : 0.24f;
        s_anim.wl = lerpf(s_anim.wl, static_cast<float>(w_l), 0.24f);
        s_anim.wr = lerpf(s_anim.wr, static_cast<float>(w_r), 0.24f);
        s_anim.hl = lerpf(s_anim.hl, static_cast<float>(h_l), h_alpha);
        s_anim.hr = lerpf(s_anim.hr, static_cast<float>(h_r), h_alpha);
        s_anim.tl_l = lerpf(s_anim.tl_l, static_cast<float>(top_lid_l), h_alpha);
        s_anim.tl_r = lerpf(s_anim.tl_r, static_cast<float>(top_lid_r), h_alpha);
        s_anim.bl_l = lerpf(s_anim.bl_l, static_cast<float>(bot_lid_l), 0.24f);
        s_anim.bl_r = lerpf(s_anim.bl_r, static_cast<float>(bot_lid_r), 0.24f);
        s_anim.iris_pct = lerpf(s_anim.iris_pct, target_iris, 0.20f);
        s_anim.pupil_pct = lerpf(s_anim.pupil_pct, target_pupil, 0.20f);
        const float bg_alpha = backdrop_on() ? 1.0f : 0.16f;  // each step redraws the whole screen
        s_anim.bg_r = lerpf(s_anim.bg_r, tr, bg_alpha);
        s_anim.bg_g = lerpf(s_anim.bg_g, tg, bg_alpha);
        s_anim.bg_b = lerpf(s_anim.bg_b, tb, bg_alpha);
    }

    w_l = static_cast<int>(s_anim.wl + 0.5f);
    w_r = static_cast<int>(s_anim.wr + 0.5f);
    h_l = static_cast<int>(s_anim.hl + 0.5f);
    h_r = static_cast<int>(s_anim.hr + 0.5f);
    top_lid_l = static_cast<int>(s_anim.tl_l + 0.5f);
    top_lid_r = static_cast<int>(s_anim.tl_r + 0.5f);
    bot_lid_l = static_cast<int>(s_anim.bl_l + 0.5f);
    bot_lid_r = static_cast<int>(s_anim.bl_r + 0.5f);
    if (backdrop_on()) {  // the cheeks take the place of the lower eyelids
        raise_cheeks(std::min(bot_lid_l * 3 / 4, 28), std::min(bot_lid_r * 3 / 4, 28));
        bot_lid_l = bot_lid_r = 0;
    }
    const int iris_pct = static_cast<int>(s_anim.iris_pct + 0.5f);
    const int pupil_pct = static_cast<int>(s_anim.pupil_pct + 0.5f);
    const uint32_t cur_bg_hex = pack_rgb(s_anim.bg_r, s_anim.bg_g, s_anim.bg_b);

    const uint32_t eye_hex = pick_eye_color(s_xz_state, s_emotion);
    const bool wx3d = wxrdie && s_3d.ready;

    if (s_hair_img) {
        set_visible(s_hair_img, wx3d && !backdrop_on());  // the picture has its own hair
    }
    if (s_cheek_l && s_cheek_r) {
        set_visible(s_cheek_l, wx3d && !backdrop_on());
        set_visible(s_cheek_r, wx3d && !backdrop_on());
    }

    sync_backdrop();
    if (s_style_dirty || cur_bg_hex != s_applied_bg_hex) {
        if (backdrop_on()) {
            // the picture covers the screen
        } else if (wx3d) {
            uint32_t top_col = (s_emotion == XiaozhiEmotion::Angry) ? 0xFF7B6B : 0xFFF7F0;
            lv_obj_set_style_bg_color(s_root, lv_color_hex(top_col), 0);
            lv_obj_set_style_bg_grad_color(s_root, lv_color_hex(cur_bg_hex), 0);
            lv_obj_set_style_bg_grad_dir(s_root, LV_GRAD_DIR_VER, 0);
        } else {
            lv_obj_set_style_bg_color(s_root, lv_color_hex(cur_bg_hex), 0);
            lv_obj_set_style_bg_grad_dir(s_root, LV_GRAD_DIR_NONE, 0);
        }
        apply_chrome_contrast(cur_bg_hex);
    }
    if (s_style_dirty || eye_hex != s_applied_eye_hex || s_cfg.style != s_applied_style ||
        s_cfg.glow_level != s_applied_glow || cur_bg_hex != s_applied_bg_hex ||
        (wxrdie && s_emotion != s_applied_emotion)) {
        apply_eye_theme(s_eye_l, s_cfg.style, eye_hex, cur_bg_hex, s_cfg.glow_level, s_emotion);
        apply_eye_theme(s_eye_m, s_cfg.style, eye_hex, cur_bg_hex, s_cfg.glow_level, s_emotion);
        apply_eye_theme(s_eye_r, s_cfg.style, eye_hex, cur_bg_hex, s_cfg.glow_level, s_emotion);
        s_applied_eye_hex = eye_hex;
        s_applied_style = s_cfg.style;
        s_applied_glow = s_cfg.glow_level;
        s_applied_bg_hex = cur_bg_hex;
        s_applied_emotion = s_emotion;
        s_style_dirty = false;
    }

    const bool show_blush = (s_cfg.style == kStyleKawaii || (wxrdie && !backdrop_on())) &&
                            (s_emotion == XiaozhiEmotion::Happy ||
                             s_emotion == XiaozhiEmotion::Laughing ||
                             s_emotion == XiaozhiEmotion::Loving);
    const int gx = static_cast<int>(s_gaze_x);
    const int gy = static_cast<int>(s_gaze_y);
    const int eye_cy = wxrdie ? kWxrdieEyeCenterY : kEyeCenterY;

    if (wxrdie3) {
        // IMG_3335 iconic 3-eye layout: center eye slightly larger & higher
        int w3 = std::clamp(std::min(w_l, 128), 88, 128);
        int h3 = std::clamp(std::min(h_l, 142), 14, 142);
        int w3_m = std::min(136, w3 + 8);
        int h3_m = (h3 < 30) ? h3 : std::min(148, h3 + 8);
        int g3 = std::clamp(gap / 3, 6, 16);
        int cx_m = 240;
        int cx_l = cx_m - w3_m / 2 - g3 - w3 / 2;
        int cx_r = cx_m + w3_m / 2 + g3 + w3 / 2;
        layout_single_eye(s_eye_l, true, cx_l, eye_cy + 4, w3, h3,
                          top_lid_l, bot_lid_l, gx, gy, static_cast<uint8_t>(eye_amp), false,
                          iris_pct, pupil_pct);
        layout_single_eye(s_eye_m, true, cx_m, eye_cy - 4, w3_m, h3_m,
                          top_lid_l, bot_lid_l, gx, gy, static_cast<uint8_t>(eye_amp), false,
                          iris_pct, pupil_pct);
        layout_single_eye(s_eye_r, false, cx_r, eye_cy + 4, w3, (h_r < 30) ? h_r : h3,
                          top_lid_r, bot_lid_r, gx, gy, static_cast<uint8_t>(eye_amp), false,
                          iris_pct, pupil_pct);
    } else {
        set_eye_visible(s_eye_m, false);
        layout_single_eye(s_eye_l, true, left_cx, eye_cy, w_l, h_l,
                          top_lid_l, bot_lid_l, gx, gy, static_cast<uint8_t>(eye_amp), show_blush,
                          iris_pct, pupil_pct);
        layout_single_eye(s_eye_r, false, right_cx, eye_cy, w_r, h_r,
                          top_lid_r, bot_lid_r, gx, gy, static_cast<uint8_t>(eye_amp), show_blush,
                          iris_pct, pupil_pct);
    }

    // Raytraced 3D button nose centered precisely at x=240 (zero full-screen PSRAM load)
    if (s_nose_3d_img) {
        set_visible(s_nose_3d_img, wx3d);
        if (wx3d) {
            const lv_img_dsc_t* nsrc = (s_emotion == XiaozhiEmotion::Angry) ? &s_3d.nose_devil : &s_3d.nose_norm;
            if (s_last_nose_src != nsrc) {
                lv_img_set_src(s_nose_3d_img, nsrc);
                s_last_nose_src = nsrc;
            }
            int nw = static_cast<int>(nsrc->header.w);
            int nh = static_cast<int>(nsrc->header.h);
            set_geom(s_nose_3d_img, s_nose_3d_g, 240 - nw / 2 + gx / 6, kWxrdieNoseCenterY - 22 + gy / 6, nw, nh);
        }
    }
    if (s_nose) {
        set_visible(s_nose, false);
    }

    layout_wxrdie_mouth(wxrdie, s_xz_state, s_emotion, amp, gx);

    if (s_cfg.show_voice_fx && s_xz_state == XiaozhiState::Listening && !backdrop_on()) {
        // Keep halo geometry fixed to avoid invalidating a 464x264 rect over 3D eye assets every frame
        int span_w = wxrdie3 ? 436 : ((right_cx - left_cx) + base_w + 56);
        int hw = std::clamp(span_w, 260, 464);
        int hh = std::clamp(base_h + 60, 150, 264);
        uint32_t h_col = s_live_vad_speech ? 0x22C55EU : s_cfg.listen_color;
        lv_opa_t h_opa = s_live_vad_speech ? LV_OPA_COVER : LV_OPA_60;
        set_visible(s_halo, true);
        set_geom(s_halo, s_halo_g, 240 - hw / 2, eye_cy - hh / 2, hw, hh);
        if (s_halo_color != h_col) {
            lv_obj_set_style_border_color(s_halo, lv_color_hex(h_col), 0);
            s_halo_color = h_col;
        }
        if (s_halo_opa != h_opa) {
            lv_obj_set_style_border_opa(s_halo, h_opa, 0);
            s_halo_opa = h_opa;
        }
    } else {
        set_visible(s_halo, false);
    }

    // 5-Bar Equalizer (hidden on Wxrdie styles where the mouth animates directly with speech)
    const bool show_eq = !wxrdie && s_cfg.show_voice_fx &&
                         (s_xz_state == XiaozhiState::Speaking ||
                          s_xz_state == XiaozhiState::Listening ||
                          s_xz_state == XiaozhiState::Connecting ||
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
            } else if (s_xz_state == XiaozhiState::Listening || s_xz_state == XiaozhiState::Connecting) {
                // Live Mic VU reactivity blended with subtle organic wave
                float wave = 0.70f + 0.30f * std::sinf(t_f * 0.45f + static_cast<float>(i) * 1.1f);
                float mic_drive = std::max(12.0f, s_live_mic_level) * kSpeakWeight[i] * wave / 100.0f;
                bh = std::clamp(6 + static_cast<int>(mic_drive * 28.0f), 6, 32);
                col = (s_xz_state == XiaozhiState::Connecting)
                          ? kEmotionAmber
                          : (s_live_vad_speech ? 0x22C55EU : s_cfg.listen_color);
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

    // Bottom thin progress bar: PTT hold ramp OR FollowUp countdown OR live Mic VU during Listening
    if (s_prog_bg && s_prog_fill) {
        bool show_prog = false;
        int fill_w = 0;
        uint32_t prog_col = 0x38BDF8;
        if (s_touch_down && !s_ptt_started && !s_touch_moved && !s_touch_swiped) {
            int64_t held = t_ms - s_press_ms;
            if (held >= 60) {
                show_prog = true;
                fill_w = std::clamp(static_cast<int>((held * 444LL) / kPttHoldMs), 16, 444);
                prog_col = 0xF59E0B;
            }
        } else if (s_xz_state == XiaozhiState::FollowUp) {
            uint32_t tot = 0;
            uint32_t rem = xiaozhi_get_followup_remaining_ms(&tot);
            if (tot > 0 && rem > 0) {
                show_prog = true;
                fill_w = std::clamp(static_cast<int>((static_cast<uint64_t>(rem) * 444ULL) / tot), 4, 444);
                prog_col = 0x38BDF8;
            }
        } else if (s_xz_state == XiaozhiState::Listening || s_xz_state == XiaozhiState::Connecting) {
            show_prog = true;
            int vu_w = std::clamp(static_cast<int>(s_live_mic_level * 4.44f), 20, 444);
            fill_w = (vu_w / 8) * 8;
            prog_col = (s_xz_state == XiaozhiState::Connecting)
                           ? 0xF59E0B
                           : (s_live_vad_speech ? 0x22C55E : s_cfg.listen_color);
        }
        set_visible(s_prog_bg, show_prog);
        set_visible(s_prog_fill, show_prog);
        if (show_prog) {
            set_geom(s_prog_fill, s_prog_fill_g, 0, 0, fill_w, 4);
            if (s_prog_fill_col != prog_col) {
                lv_obj_set_style_bg_color(s_prog_fill, lv_color_hex(prog_col), 0);
                s_prog_fill_col = prog_col;
            }
        }
    }

    // Ambient 3px Edge Frame
    bool show_edge = false;
    uint32_t edge_col = 0x38BDF8;
    lv_opa_t edge_opa = LV_OPA_COVER;
    ui_lcd_compute_ambient_edge(s_xz_state, s_cfg.listen_color, s_cfg.think_color,
                                &show_edge, &edge_col, &edge_opa);
    s_edge.apply(show_edge, edge_col, edge_opa);

    update_context_chip(t_ms);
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

    if (s_3d.ready) {
        out.img_sclera = lv_img_create(out.body);
        lv_img_set_src(out.img_sclera, &s_3d.sclera);
        lv_obj_clear_flag(out.img_sclera, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(out.img_sclera, LV_OBJ_FLAG_HIDDEN);

        out.img_iris = lv_img_create(out.body);
        lv_img_set_src(out.img_iris, &s_3d.iris_emerald);
        out.last_iris_src = &s_3d.iris_emerald;
        lv_obj_clear_flag(out.img_iris, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(out.img_iris, LV_OBJ_FLAG_HIDDEN);
    }

    out.iris = lv_obj_create(out.body);
    lv_obj_set_size(out.iris, 64, 64);
    lv_obj_set_style_radius(out.iris, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(out.iris, 7, 0);
    lv_obj_set_style_pad_all(out.iris, 0, 0);
    lv_obj_clear_flag(out.iris, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(out.iris, LV_OBJ_FLAG_HIDDEN);

    out.pupil = lv_obj_create(out.body);
    lv_obj_set_size(out.pupil, 40, 40);
    lv_obj_set_style_border_width(out.pupil, 0, 0);
    lv_obj_set_style_pad_all(out.pupil, 0, 0);
    lv_obj_clear_flag(out.pupil, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(out.pupil, LV_OBJ_FLAG_HIDDEN);

    auto make_heart_part = [&](lv_coord_t rad) {
        lv_obj_t* p = lv_obj_create(out.body);
        lv_obj_set_size(p, 24, 24);
        lv_obj_set_style_radius(p, rad, 0);
        lv_obj_set_style_bg_color(p, lv_color_hex(0xEF4444), 0);
        lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(p, 0, 0);
        lv_obj_set_style_pad_all(p, 0, 0);
        lv_obj_clear_flag(p, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(p, LV_OBJ_FLAG_HIDDEN);
        return p;
    };
    out.heart_l = make_heart_part(LV_RADIUS_CIRCLE);
    out.heart_r = make_heart_part(LV_RADIUS_CIRCLE);
    out.heart_m = make_heart_part(14);
    out.heart_b = make_heart_part(12);

    out.fx_lbl = lv_label_create(out.body);
    lv_label_set_text(out.fx_lbl, "$");
    lv_obj_set_style_text_font(out.fx_lbl, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(out.fx_lbl, lv_color_hex(0x4ADE80), 0);
    lv_obj_center(out.fx_lbl);
    lv_obj_add_flag(out.fx_lbl, LV_OBJ_FLAG_HIDDEN);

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

    out.lid_pic = lv_img_create(out.lid_top);
    lv_obj_clear_flag(out.lid_pic, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(out.lid_pic, LV_OBJ_FLAG_HIDDEN);

    out.lid_bot = lv_obj_create(parent);
    lv_obj_set_size(out.lid_bot, s_cfg.eye_w + 6, 0);
    lv_obj_set_style_bg_color(out.lid_bot, lv_color_hex(s_cfg.bg_color), 0);
    lv_obj_set_style_bg_opa(out.lid_bot, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(out.lid_bot, 42, 0);
    lv_obj_set_style_border_width(out.lid_bot, 0, 0);
    lv_obj_clear_flag(out.lid_bot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(out.lid_bot, LV_OBJ_FLAG_HIDDEN);

    if (s_3d.ready) {
        out.img_prop = lv_img_create(parent);
        lv_img_set_src(out.img_prop, &s_3d.heart);
        out.last_prop_src = &s_3d.heart;
        lv_obj_clear_flag(out.img_prop, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(out.img_prop, LV_OBJ_FLAG_HIDDEN);
    }

    out.blush = lv_obj_create(parent);
    lv_obj_set_size(out.blush, 38, 14);
    lv_obj_set_style_radius(out.blush, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(out.blush, lv_color_hex(0xFB7185), 0);
    lv_obj_set_style_bg_opa(out.blush, LV_OPA_60, 0);
    lv_obj_set_style_border_width(out.blush, 0, 0);
    lv_obj_clear_flag(out.blush, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(out.blush, LV_OBJ_FLAG_HIDDEN);

    out.tear = lv_obj_create(parent);
    lv_obj_set_size(out.tear, 18, 56);
    lv_obj_set_style_radius(out.tear, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(out.tear, lv_color_hex(0xE0F2FE), 0);
    lv_obj_set_style_bg_grad_color(out.tear, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_style_bg_grad_dir(out.tear, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(out.tear, LV_OPA_70, 0);
    lv_obj_set_style_border_width(out.tear, 1, 0);
    lv_obj_set_style_border_color(out.tear, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_opa(out.tear, LV_OPA_60, 0);
    lv_obj_clear_flag(out.tear, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(out.tear, LV_OBJ_FLAG_HIDDEN);
}

void create_wxrdie_mouth(lv_obj_t* parent, WxrdieMouth& out) {
    out = {};
    out.cavity = lv_obj_create(parent);
    lv_obj_set_size(out.cavity, 196, 54);
    lv_obj_set_style_bg_color(out.cavity, lv_color_hex(0x1E0A0D), 0);
    lv_obj_set_style_bg_grad_color(out.cavity, lv_color_hex(0x4C1620), 0);
    lv_obj_set_style_bg_grad_dir(out.cavity, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(out.cavity, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(out.cavity, 3, 0);
    lv_obj_set_style_border_color(out.cavity, lv_color_hex(0x5C3624), 0);
    lv_obj_set_style_border_opa(out.cavity, LV_OPA_COVER, 0);
    lv_obj_set_style_outline_width(out.cavity, 2, 0);
    lv_obj_set_style_outline_color(out.cavity, lv_color_hex(0xFFF5EC), 0);
    lv_obj_set_style_outline_opa(out.cavity, LV_OPA_50, 0);
    lv_obj_set_style_radius(out.cavity, 24, 0);
    lv_obj_set_style_pad_all(out.cavity, 0, 0);
    lv_obj_set_style_shadow_width(out.cavity, 0, 0);
    lv_obj_clear_flag(out.cavity, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(out.cavity, LV_OBJ_FLAG_HIDDEN);

    out.tongue = lv_obj_create(out.cavity);
    lv_obj_set_size(out.tongue, 64, 22);
    lv_obj_set_style_bg_color(out.tongue, lv_color_hex(0xFDA4AF), 0);
    lv_obj_set_style_bg_grad_color(out.tongue, lv_color_hex(0xE11D48), 0);
    lv_obj_set_style_bg_grad_dir(out.tongue, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(out.tongue, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(out.tongue, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(out.tongue, 0, 0);
    lv_obj_clear_flag(out.tongue, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(out.tongue, LV_OBJ_FLAG_HIDDEN);

    auto make_tooth = [&]() {
        lv_obj_t* t = lv_obj_create(out.cavity);
        lv_obj_set_size(t, 26, 16);
        lv_obj_set_style_bg_color(t, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_bg_grad_color(t, lv_color_hex(0xDBEAFE), 0);
        lv_obj_set_style_bg_grad_dir(t, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(t, 7, 0);
        lv_obj_set_style_border_width(t, 0, 0);
        lv_obj_set_style_pad_all(t, 0, 0);
        lv_obj_clear_flag(t, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(t, LV_OBJ_FLAG_HIDDEN);
        return t;
    };
    for (int i = 0; i < kWxrdieTopTeeth; ++i) {
        out.teeth_top[i] = make_tooth();
    }
    for (int i = 0; i < kWxrdieBotTeeth; ++i) {
        out.teeth_bot[i] = make_tooth();
    }
}

}  // namespace

lv_obj_t* screen_eyes_create(void) {
    wxrdie3d::ensure_baked(s_3d);
    if (door_get_eyes_ambient_config(&s_amb_cfg) != ESP_OK) {
        door_get_default_eyes_ambient_config(&s_amb_cfg);
    }
    ambient_audio_set_sensitivity(s_amb_cfg.ambient_sensitivity);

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

    // Luminous 3D vertical gradient skin background + symmetric coral cheek mounds (0 PSRAM read!)
    if (is_wxrdie_style(s_cfg.style) && s_3d.ready) {
        lv_obj_set_style_bg_color(s_root, lv_color_hex(0xFFF7F0), 0);
        lv_obj_set_style_bg_grad_color(s_root, lv_color_hex(s_cfg.bg_color), 0);
        lv_obj_set_style_bg_grad_dir(s_root, LV_GRAD_DIR_VER, 0);
    }

    wxrdie3d::register_mirror_decoder();
    s_backdrop_img = lv_img_create(s_root);
    lv_obj_set_pos(s_backdrop_img, 0, 0);
    lv_obj_clear_flag(s_backdrop_img, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_backdrop_img, LV_OBJ_FLAG_HIDDEN);

    auto make_cheek = [&](int cx) {
        lv_obj_t* c = lv_obj_create(s_root);
        lv_obj_set_size(c, 92, 54);
        lv_obj_set_pos(c, cx - 46, 238);
        lv_obj_set_style_radius(c, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(c, lv_color_hex(0xFF9EA6), 0);
        lv_obj_set_style_bg_opa(c, LV_OPA_30, 0);
        lv_obj_set_style_border_width(c, 0, 0);
        lv_obj_set_style_shadow_width(c, 0, 0);
        lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        set_visible(c, is_wxrdie_style(s_cfg.style) && s_3d.ready);
        return c;
    };
    s_cheek_l = make_cheek(84);
    s_cheek_r = make_cheek(396);

    s_nose_3d_g = {};
    s_last_nose_src = nullptr;
    if (s_3d.ready) {
        s_nose_3d_img = lv_img_create(s_root);
        lv_img_set_src(s_nose_3d_img, &s_3d.nose_norm);
        s_last_nose_src = &s_3d.nose_norm;
        lv_obj_set_pos(s_nose_3d_img, 240 - 32, kWxrdieNoseCenterY - 22);
        lv_obj_clear_flag(s_nose_3d_img, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        set_visible(s_nose_3d_img, is_wxrdie_style(s_cfg.style));
    }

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

    // Expressive Left, Middle (3-eye Wxrdie), Right Eyes & THE WXRDIE Mouth
    s_eye_l = {};
    s_eye_m = {};
    s_eye_r = {};
    create_eye_parts(s_root, s_eye_l);
    create_eye_parts(s_root, s_eye_m);
    create_eye_parts(s_root, s_eye_r);
    for (int side = 0; side < 2; ++side) {
        lv_obj_t* c = lv_img_create(s_root);
        lv_obj_set_pos(c, side ? 480 - wxrdie3d::kCheekX - wxrdie3d::kCheekW : wxrdie3d::kCheekX, wxrdie3d::kCheekY);
        lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN);
        s_cheek_top[side] = c;
        s_cheek_raise[side] = 0;
    }
    s_lips_g = {};
    s_lips_img = lv_img_create(s_root);
    lv_obj_clear_flag(s_lips_img, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_lips_img, LV_OBJ_FLAG_HIDDEN);
    if (s_nose_3d_img) lv_obj_move_to_index(s_nose_3d_img, lv_obj_get_index(s_cheek_top[1]));
    for (EyeParts* eye : {&s_eye_l, &s_eye_m, &s_eye_r}) {  // tears run over the cheeks
        if (eye->tear) lv_obj_move_to_index(eye->tear, lv_obj_get_index(s_cheek_top[1]));
    }
    create_wxrdie_mouth(s_root, s_mouth);

    s_pacifier_g = {};
    if (s_3d.ready) {
        s_pacifier_img = lv_img_create(s_root);
        lv_img_set_src(s_pacifier_img, &s_3d.pacifier);
        lv_obj_clear_flag(s_pacifier_img, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(s_pacifier_img, LV_OBJ_FLAG_HIDDEN);
    }

    // Fallback flat clay nose (only used if 3D face image is disabled)
    s_nose_g = {};
    s_nose_bg_hex = 0xFFFFFFFFU;
    s_nose = lv_obj_create(s_root);
    lv_obj_set_size(s_nose, 34, 24);
    lv_obj_set_style_radius(s_nose, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_nose, lv_color_hex(darken_hex(s_cfg.bg_color, 88)), 0);
    lv_obj_set_style_bg_opa(s_nose, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_nose, 2, 0);
    lv_obj_set_style_border_color(s_nose, lv_color_hex(darken_hex(s_cfg.bg_color, 70)), 0);
    lv_obj_set_style_border_opa(s_nose, LV_OPA_70, 0);
    lv_obj_set_style_shadow_width(s_nose, 0, 0);
    lv_obj_clear_flag(s_nose, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_nose, LV_OBJ_FLAG_HIDDEN);

    // 5-Bar Equalizer (for styles 0..4)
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

    // Cylindrical 3D Glossy Vinyl Dreadlocks Hair (frames top bezel & casts soft shadow onto forehead)
    if (s_3d.ready) {
        s_hair_img = lv_img_create(s_root);
        lv_img_set_src(s_hair_img, &s_3d.hair);
        lv_obj_set_pos(s_hair_img, 0, 0);
        lv_obj_clear_flag(s_hair_img, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        set_visible(s_hair_img, is_wxrdie_style(s_cfg.style));
    }

    // Ambient 3px edge strips
    s_edge.create(s_root);

    // Top HUD (sits cleanly on the dark 3D dreadlocks crown)
    s_lbl_clock = lv_label_create(s_root);
    lv_label_set_text(s_lbl_clock, "--:--");
    lv_obj_set_size(s_lbl_clock, 180, 22);
    lv_label_set_long_mode(s_lbl_clock, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(s_lbl_clock, lv_color_hex(0xF8FAFC), 0);
    lv_obj_align(s_lbl_clock, LV_ALIGN_TOP_LEFT, 16, 8);

    s_lbl_badge = lv_label_create(s_root);
    lv_label_set_text(s_lbl_badge, "NUC • AI");
    lv_obj_set_size(s_lbl_badge, 260, 24);
    lv_label_set_long_mode(s_lbl_badge, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(s_lbl_badge, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(s_lbl_badge, lv_color_hex(0xA7F3D0), 0);
    lv_obj_align(s_lbl_badge, LV_ALIGN_TOP_RIGHT, -16, 8);
    lv_obj_add_flag(s_lbl_badge, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_lbl_badge, on_badge_tap, LV_EVENT_CLICKED, nullptr);

    // Top Status Pill (centered between clock & badge during active AI turns)
    s_state_pill = lv_obj_create(s_root);
    lv_obj_set_size(s_state_pill, 152, 24);
    lv_obj_set_style_radius(s_state_pill, 12, 0);
    lv_obj_set_style_bg_color(s_state_pill, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(s_state_pill, LV_OPA_90, 0);
    lv_obj_set_style_border_width(s_state_pill, 1, 0);
    lv_obj_set_style_border_color(s_state_pill, lv_color_hex(0x475569), 0);
    lv_obj_set_style_pad_all(s_state_pill, 0, 0);
    lv_obj_set_style_shadow_width(s_state_pill, 0, 0);
    lv_obj_clear_flag(s_state_pill, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(s_state_pill, LV_ALIGN_TOP_MID, 0, 6);
    lv_obj_add_flag(s_state_pill, LV_OBJ_FLAG_HIDDEN);

    s_state_dot = lv_obj_create(s_state_pill);
    lv_obj_set_size(s_state_dot, 8, 8);
    lv_obj_set_style_radius(s_state_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_state_dot, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_style_bg_opa(s_state_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_state_dot, 0, 0);
    lv_obj_clear_flag(s_state_dot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(s_state_dot, LV_ALIGN_LEFT_MID, 10, 0);

    s_lbl_state = lv_label_create(s_state_pill);
    lv_label_set_text(s_lbl_state, "Đang nghe");
    lv_obj_set_size(s_lbl_state, 124, 20);
    lv_label_set_long_mode(s_lbl_state, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(s_lbl_state, lv_color_hex(0xF8FAFC), 0);
    lv_obj_set_style_text_align(s_lbl_state, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_lbl_state, LV_ALIGN_LEFT_MID, 20, 1);

    // Tier 1: Context / STT / MCP Tool Chip (y=336..362)
    s_ctx_chip = lv_obj_create(s_root);
    lv_obj_set_size(s_ctx_chip, 420, 26);
    lv_obj_set_style_radius(s_ctx_chip, 13, 0);
    lv_obj_set_style_bg_color(s_ctx_chip, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(s_ctx_chip, LV_OPA_80, 0);
    lv_obj_set_style_border_width(s_ctx_chip, 1, 0);
    lv_obj_set_style_border_color(s_ctx_chip, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_style_border_opa(s_ctx_chip, LV_OPA_60, 0);
    lv_obj_set_style_pad_all(s_ctx_chip, 0, 0);
    lv_obj_set_style_shadow_width(s_ctx_chip, 0, 0);
    lv_obj_clear_flag(s_ctx_chip, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(s_ctx_chip, LV_ALIGN_TOP_MID, 0, 336);
    lv_obj_add_flag(s_ctx_chip, LV_OBJ_FLAG_HIDDEN);

    s_lbl_ctx = lv_label_create(s_ctx_chip);
    lv_label_set_text(s_lbl_ctx, "");
    lv_obj_set_size(s_lbl_ctx, 396, 20);
    lv_label_set_long_mode(s_lbl_ctx, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_lbl_ctx, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_lbl_ctx, lv_color_hex(0xBAE6FD), 0);
    lv_obj_center(s_lbl_ctx);

    // Tier 2: Translucent dark speech bubble pill / 2-line Conversation Card
    s_sub_pill = lv_obj_create(s_root);
    lv_obj_set_size(s_sub_pill, 428, 38);
    lv_obj_set_style_radius(s_sub_pill, 19, 0);
    lv_obj_set_style_bg_color(s_sub_pill, lv_color_hex(0x131722), 0);
    lv_obj_set_style_bg_opa(s_sub_pill, LV_OPA_90, 0);
    lv_obj_set_style_border_width(s_sub_pill, 1, 0);
    lv_obj_set_style_border_color(s_sub_pill, lv_color_hex(0xFFF5EC), 0);
    lv_obj_set_style_border_opa(s_sub_pill, LV_OPA_30, 0);
    lv_obj_set_style_pad_all(s_sub_pill, 0, 0);
    lv_obj_set_style_shadow_width(s_sub_pill, 0, 0);
    lv_obj_clear_flag(s_sub_pill, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(s_sub_pill, LV_ALIGN_BOTTOM_MID, 0, -18);

    set_eye_visible(s_eye_m, false);
    s_anim.initialized = false;
    s_style_dirty = true;
    apply_eye_theme(s_eye_l, s_cfg.style, s_cfg.idle_color, s_cfg.bg_color, s_cfg.glow_level, s_emotion);
    apply_eye_theme(s_eye_m, s_cfg.style, s_cfg.idle_color, s_cfg.bg_color, s_cfg.glow_level, s_emotion);
    apply_eye_theme(s_eye_r, s_cfg.style, s_cfg.idle_color, s_cfg.bg_color, s_cfg.glow_level, s_emotion);
    int left_cx = 240 - static_cast<int>(s_cfg.eye_gap) / 2 - static_cast<int>(s_cfg.eye_w) / 2;
    int right_cx = 240 + static_cast<int>(s_cfg.eye_gap) / 2 + static_cast<int>(s_cfg.eye_w) / 2;
    const int init_cy = is_wxrdie_style(s_cfg.style) ? kWxrdieEyeCenterY : kEyeCenterY;
    layout_single_eye(s_eye_l, true, left_cx, init_cy, s_cfg.eye_w, s_cfg.eye_h, 0, 0, 0, 0, 0, false);
    layout_single_eye(s_eye_r, false, right_cx, init_cy, s_cfg.eye_w, s_cfg.eye_h, 0, 0, 0, 0, 0, false);
    layout_wxrdie_mouth(is_wxrdie_style(s_cfg.style), s_xz_state, s_emotion, 0, 0, true);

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
    lv_obj_set_size(s_lbl_sub, 404, 24);
    lv_obj_set_style_text_align(s_lbl_sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_lbl_sub, lv_color_hex(0xFFFBEB), 0);
    lv_obj_align(s_lbl_sub, LV_ALIGN_BOTTOM_MID, 0, -25);

    // Bottom hint (rotates contextual hints when Idle; auto-hidden in Wxrdie Zen mode)
    s_idle_since_ms = now_ms();
    s_last_hint_idx = 0xFFU;
    s_lbl_hint = lv_label_create(s_root);
    lv_label_set_text(s_lbl_hint, "Vuốt ngang: Đồng hồ & Cửa • Vuốt lên: Nhanh");
    lv_obj_set_size(s_lbl_hint, 440, 22);
    lv_label_set_long_mode(s_lbl_hint, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(s_lbl_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_lbl_hint, lv_color_hex(0x7C4A32), 0);
    lv_obj_align(s_lbl_hint, LV_ALIGN_BOTTOM_MID, 0, -60);

    apply_chrome_contrast(s_cfg.bg_color);

    // Tier 3: Non-overlapping Action Dock (y=428..466)
    XiaozhiConfig xz_vol_cfg = {};
    if (door_get_xiaozhi_config(&xz_vol_cfg) == ESP_OK) {
        s_cached_vol_pct = std::clamp<uint8_t>(xz_vol_cfg.volume, 5, 100);
    }
    s_dock = lv_obj_create(s_root);
    lv_obj_set_size(s_dock, 444, 38);
    lv_obj_set_style_bg_opa(s_dock, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_dock, 0, 0);
    lv_obj_set_style_pad_all(s_dock, 0, 0);
    lv_obj_set_style_shadow_width(s_dock, 0, 0);
    lv_obj_clear_flag(s_dock, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(s_dock, LV_ALIGN_TOP_MID, 0, 428);
    lv_obj_add_flag(s_dock, LV_OBJ_FLAG_HIDDEN);

    auto make_dock_btn = [&](lv_coord_t x, lv_coord_t w, uint32_t bg_hex, lv_event_cb_t cb, lv_obj_t** out_lbl) {
        lv_obj_t* b = lv_btn_create(s_dock);
        lv_obj_set_pos(b, x, 1);
        lv_obj_set_size(b, w, 36);
        lv_obj_set_style_radius(b, 18, 0);
        lv_obj_set_ext_click_area(b, 6);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(bg_hex), 0);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_t* l = lv_label_create(b);
        lv_obj_set_style_text_color(l, lv_color_hex(0xF8FAFC), 0);
        lv_obj_center(l);
        if (out_lbl) *out_lbl = l;
        return b;
    };
    s_btn_dock_left = make_dock_btn(0, 108, 0x334155, on_dock_left_tap, &s_lbl_dock_left);
    s_btn_dock_main = make_dock_btn(122, 200, 0xDC2626, on_dock_main_tap, &s_lbl_dock_main);
    s_btn_dock_right = make_dock_btn(336, 108, 0x334155, on_dock_right_tap, &s_lbl_dock_right);
    lv_label_set_text(s_lbl_dock_left, LV_SYMBOL_CLOSE " Hủy");
    lv_label_set_text(s_lbl_dock_main, LV_SYMBOL_STOP " Ngắt lời");
    lv_label_set_text(s_lbl_dock_right, LV_SYMBOL_VOLUME_MAX " +");

    // Thin bottom progress / Live Mic VU / Follow-up countdown bar (y=471)
    s_prog_bg = lv_obj_create(s_root);
    lv_obj_set_size(s_prog_bg, 444, 4);
    lv_obj_set_style_radius(s_prog_bg, 2, 0);
    lv_obj_set_style_bg_color(s_prog_bg, lv_color_hex(0x334155), 0);
    lv_obj_set_style_bg_opa(s_prog_bg, LV_OPA_70, 0);
    lv_obj_set_style_border_width(s_prog_bg, 0, 0);
    lv_obj_set_style_pad_all(s_prog_bg, 0, 0);
    lv_obj_clear_flag(s_prog_bg, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(s_prog_bg, LV_ALIGN_TOP_MID, 0, 471);
    lv_obj_add_flag(s_prog_bg, LV_OBJ_FLAG_HIDDEN);

    s_page_dots = ui_make_page_dots(s_root, 0, 0x34D399, 0x64748B);

    s_prog_fill_g = {};
    s_prog_fill = lv_obj_create(s_prog_bg);
    lv_obj_set_pos(s_prog_fill, 0, 0);
    lv_obj_set_size(s_prog_fill, 40, 4);
    lv_obj_set_style_radius(s_prog_fill, 2, 0);
    lv_obj_set_style_bg_color(s_prog_fill, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_style_bg_opa(s_prog_fill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_prog_fill, 0, 0);
    lv_obj_set_style_pad_all(s_prog_fill, 0, 0);
    lv_obj_clear_flag(s_prog_fill, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_prog_fill, LV_OBJ_FLAG_HIDDEN);

    sync_chrome_visibility();

    s_anim_timer = lv_timer_create(anim_tick_cb, 45, nullptr);
    return s_root;
}

void screen_eyes_apply_config(const EyesConfig* cfg) {
    if (!cfg) return;
    EyesConfig sanitized = *cfg;
    sanitized.style = (sanitized.style <= kStyleMax) ? sanitized.style : kStyleWxrdie;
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
    if (door_get_eyes_ambient_config(&s_amb_cfg) != ESP_OK) {
        door_get_default_eyes_ambient_config(&s_amb_cfg);
    }
    ambient_audio_set_sensitivity(s_amb_cfg.ambient_sensitivity);

    if (!s_root) return;
    if (is_wxrdie_style(s_cfg.style) && s_3d.ready) request_backdrops(s_cfg.bg_color);
    sync_backdrop();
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
    const bool wxrdie = is_wxrdie_style(s_cfg.style);
    apply_eye_theme(s_eye_l, s_cfg.style, eye_hex, s_cfg.bg_color, s_cfg.glow_level, s_emotion);
    apply_eye_theme(s_eye_m, s_cfg.style, eye_hex, s_cfg.bg_color, s_cfg.glow_level, s_emotion);
    apply_eye_theme(s_eye_r, s_cfg.style, eye_hex, s_cfg.bg_color, s_cfg.glow_level, s_emotion);
    s_applied_eye_hex = eye_hex;
    s_applied_style = s_cfg.style;
    s_applied_glow = s_cfg.glow_level;
    s_applied_bg_hex = s_cfg.bg_color;
    s_applied_emotion = s_emotion;
    s_style_dirty = false;

    const int eye_cy = wxrdie ? kWxrdieEyeCenterY : kEyeCenterY;
    if (s_cfg.style == kStyleWxrdie3) {
        int w3 = std::clamp<int>(std::min<int>(s_cfg.eye_w, 128), 88, 128);
        int h3 = std::clamp<int>(std::min<int>(s_cfg.eye_h, 142), 70, 142);
        int w3_m = std::min(136, w3 + 8);
        int h3_m = std::min(148, h3 + 8);
        int g3 = std::clamp<int>(s_cfg.eye_gap / 3, 6, 16);
        layout_single_eye(s_eye_l, true, 240 - w3_m / 2 - g3 - w3 / 2, eye_cy + 4, w3, h3, 0, 0, 0, 0, 0, false);
        layout_single_eye(s_eye_m, true, 240, eye_cy - 4, w3_m, h3_m, 0, 0, 0, 0, 0, false);
        layout_single_eye(s_eye_r, false, 240 + w3_m / 2 + g3 + w3 / 2, eye_cy + 4, w3, h3, 0, 0, 0, 0, 0, false);
    } else {
        set_eye_visible(s_eye_m, false);
        int left_cx = 240 - static_cast<int>(s_cfg.eye_gap) / 2 - static_cast<int>(s_cfg.eye_w) / 2;
        int right_cx = 240 + static_cast<int>(s_cfg.eye_gap) / 2 + static_cast<int>(s_cfg.eye_w) / 2;
        layout_single_eye(s_eye_l, true, left_cx, eye_cy, s_cfg.eye_w, s_cfg.eye_h, 0, 0, 0, 0, 0, false);
        layout_single_eye(s_eye_r, false, right_cx, eye_cy, s_cfg.eye_w, s_cfg.eye_h, 0, 0, 0, 0, 0, false);
    }
    if (s_cheek_l && s_cheek_r) {
        set_visible(s_cheek_l, wxrdie && s_3d.ready && !backdrop_on());
        set_visible(s_cheek_r, wxrdie && s_3d.ready && !backdrop_on());
    }
    if (s_nose_3d_img) {
        set_visible(s_nose_3d_img, wxrdie && s_3d.ready);
    }
    if (s_hair_img) {
        set_visible(s_hair_img, wxrdie && s_3d.ready);
    }
    if (s_nose) {
        set_visible(s_nose, false);
    }
    if (wxrdie && s_3d.ready) {
        lv_obj_set_style_bg_color(s_root, lv_color_hex(0xFFF7F0), 0);
        lv_obj_set_style_bg_grad_color(s_root, lv_color_hex(s_cfg.bg_color), 0);
        lv_obj_set_style_bg_grad_dir(s_root, LV_GRAD_DIR_VER, 0);
    } else {
        lv_obj_set_style_bg_color(s_root, lv_color_hex(s_cfg.bg_color), 0);
        lv_obj_set_style_bg_grad_dir(s_root, LV_GRAD_DIR_NONE, 0);
    }
    apply_chrome_contrast(s_cfg.bg_color);
    sync_chrome_visibility();
    s_anim.initialized = false;
    layout_wxrdie_mouth(wxrdie, s_xz_state, s_emotion, 0, 0, true);
}

static void set_state_and_text(XiaozhiState state, const char* subtitle);

void screen_eyes_set_state(XiaozhiState state, const char* subtitle) {
    set_state_and_text(state, subtitle);
    if (!s_lbl_sub || !s_sub_card_expanded) return;
    // Center a one-line sentence in the two-line card.
    lv_point_t size = {};
    lv_txt_get_size(&size, lv_label_get_text(s_lbl_sub), &vn_font_16, 0, 0, 420, LV_TEXT_FLAG_NONE);
    const bool one_line = size.y <= vn_font_16.line_height;
    lv_obj_set_height(s_lbl_sub, one_line ? 22 : 44);
    lv_obj_align(s_lbl_sub, LV_ALIGN_TOP_MID, 0, one_line ? 383 : 372);
}

static void set_state_and_text(XiaozhiState state, const char* subtitle) {
    const XiaozhiState prev = s_xz_state;
    s_xz_state = state;
    if (state == XiaozhiState::Speaking && prev != XiaozhiState::Speaking) s_speak_since_ms = now_ms();
    if (state == XiaozhiState::Idle && prev != XiaozhiState::Idle) {
        s_idle_since_ms = now_ms();
        s_last_hint_idx = 0xFFU;
        s_last_stt_text[0] = '\0';
    } else if (state == XiaozhiState::Listening || state == XiaozhiState::Connecting) {
        s_last_stt_text[0] = '\0';
    } else if (state == XiaozhiState::Thinking && subtitle && subtitle[0] != '\0' &&
               std::strncmp(subtitle, "Đang suy nghĩ", std::strlen("Đang suy nghĩ")) != 0) {
        std::snprintf(s_last_stt_text, sizeof(s_last_stt_text), "%s", subtitle);
    }
    if (!s_lbl_sub) return;

    if (state != XiaozhiState::Speaking) {
        if (s_now_playing) {
            s_now_playing = false;
            s_now_playing_title[0] = '\0';
            apply_chrome_contrast(s_cfg.bg_color);
        }
    } else if (subtitle && subtitle[0] != '\0') {
        char np_buf[160] = {};
        if (detect_now_playing_text(subtitle, np_buf, sizeof(np_buf))) {
            s_now_playing = true;
            std::snprintf(s_now_playing_title, sizeof(s_now_playing_title), "%s", np_buf);
            apply_chrome_contrast(s_cfg.bg_color);
            s_has_custom_sub = true;
            lv_label_set_text(s_lbl_sub, s_now_playing_title);
            sync_chrome_visibility();
            update_action_dock(true);
            return;
        }
    }

    sync_chrome_visibility();
    update_action_dock(true);
    update_context_chip(now_ms());

    if (state == XiaozhiState::Speaking && s_now_playing && s_now_playing_title[0] != '\0') {
        // Preserve Now Playing bar while music keeps streaming
        lv_label_set_text(s_lbl_sub, s_now_playing_title);
        return;
    }

    if (state == XiaozhiState::Idle && subtitle && std::strncmp(subtitle, "Sẵn sàng", std::strlen("Sẵn sàng")) == 0) {
        subtitle = nullptr;  // the ordinary idle hint, not a message
    }
    if (subtitle && subtitle[0] != '\0') {
        s_has_custom_sub = true;
        s_custom_sub_until_ms = (state == XiaozhiState::Idle) ? now_ms() + 6000 : 0;
        lv_label_set_text(s_lbl_sub, subtitle);  // while thinking this is the question as understood
    } else {
        s_has_custom_sub = false;
        switch (state) {
            case XiaozhiState::Connecting:
                lv_label_set_text(s_lbl_sub, "Đang kết nối Xiaozhi AI...");
                break;
            case XiaozhiState::Listening:
                lv_label_set_text(s_lbl_sub, "Đang nghe bạn nói...");
                break;
            case XiaozhiState::Thinking:
                lv_label_set_text(s_lbl_sub, "Đang suy nghĩ câu trả lời...");
                break;
            case XiaozhiState::Speaking:
                lv_label_set_text(s_lbl_sub, "Đang trả lời...");
                break;
            case XiaozhiState::FollowUp:
                lv_label_set_text(s_lbl_sub, "Bạn có thể nói tiếp ngay bây giờ...");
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

const lv_img_dsc_t* screen_eyes_stage_backdrop(void) {
    const size_t i = static_cast<size_t>(Backdrop::Stage);
    return s_backdrop_ready[i].load() ? &s_backdrop_dsc[i] : nullptr;
}

void screen_eyes_set_tool_activity(const char* tool_name, bool active) {
    s_tool_active = active;
    if (active) {
        std::snprintf(s_tool_label, sizeof(s_tool_label), "%s", format_mcp_tool_label(tool_name));
        s_tool_hold_until_ms = now_ms() + 2400;
    } else if (s_tool_label[0] != '\0') {
        // Keep visible briefly (~1.8s) so user can actually read which Lab tool ran
        s_tool_hold_until_ms = now_ms() + 1800;
    }
    update_state_pill();
    update_context_chip(now_ms());
}

void screen_eyes_set_emotion(XiaozhiEmotion emotion) {
    if (s_explicit_emotion_until_ms > 0 && now_ms() < s_explicit_emotion_until_ms) {
        return;
    }
    s_explicit_emotion_until_ms = 0;
    s_emotion = emotion;
    s_amb_sleep_active = false;
    s_emotion_src = (emotion == XiaozhiEmotion::Neutral) ? EmotionSource::None : EmotionSource::HardOverride;
    s_emotion_until_ms = (emotion == XiaozhiEmotion::Neutral) ? 0 : (now_ms() + 8000);
}

void screen_eyes_test_emotion(XiaozhiEmotion emotion, uint32_t duration_ms) {
    s_emotion = emotion;
    s_amb_sleep_active = false;
    if (emotion == XiaozhiEmotion::Neutral) {
        s_emotion_src = EmotionSource::None;
        s_emotion_until_ms = 0;
        s_explicit_emotion_until_ms = 0;
    } else {
        s_emotion_src = EmotionSource::HardOverride;
        uint32_t dur = std::clamp<uint32_t>(duration_ms, 500U, 30000U);
        s_emotion_until_ms = now_ms() + static_cast<int64_t>(dur);
        s_explicit_emotion_until_ms = s_emotion_until_ms;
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
        if (s_has_custom_sub && !s_now_playing && s_custom_sub_until_ms > 0 && now_ms() >= s_custom_sub_until_ms) {
            s_has_custom_sub = false;
            s_custom_sub_until_ms = 0;
            s_last_idle_sub[0] = '\0';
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
        uint32_t frem = 0;
        const bool focus_on = ui_lcd_get_focus_state(&frem);
        if (t && std::strlen(t + 1) >= 5) {
            char buf[40];
            if (is_wxrdie_style(s_cfg.style)) {
                const char* dtag = focus_on ? " • FOCUS"
                                 : (status->lockdown ? " • KHÓA" : " • LAB");
                std::snprintf(buf, sizeof(buf), "%.5s%s", t + 1, dtag);
            } else {
                std::snprintf(buf, sizeof(buf), "%.5s", t + 1);
            }
            ui_set_text(s_lbl_clock, buf);
        }
        char pill[64];
        const XiaozhiLink link = xiaozhi_get_link();
        std::snprintf(pill, sizeof(pill), "NUC%s • AI%s • %s%u%%",
                      status->hub_online ? "" : " " LV_SYMBOL_CLOSE,
                      link == XiaozhiLink::Online ? "" : (link == XiaozhiLink::Connecting ? " ..." : " " LV_SYMBOL_CLOSE),
                      (batt && batt->charging) ? LV_SYMBOL_CHARGE : "",
                      batt ? static_cast<unsigned>(batt->percent) : 100U);
        ui_set_text(s_lbl_badge, pill);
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
        s_custom_sub_until_ms = now_ms() + 6000;
        lv_label_set_text(s_lbl_sub, buf);
        sync_chrome_visibility();
    }
}
