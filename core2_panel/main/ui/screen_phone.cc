#include "screen_phone.h"

#include <cstdio>
#include <cstring>
#include <ctime>

#include "board_hal.h"
#include "phone_apps.h"

namespace {

using namespace kit;

constexpr uint32_t SAY_SHOWN_MS = 2500;
constexpr uint32_t LIVE_TURN_MS = 5000;
constexpr lv_coord_t KEY_W = 134, MIC = 34;

lv_obj_t* s_root = nullptr;
lv_obj_t* s_page = nullptr;
lv_obj_t* s_lbl_net = nullptr;
lv_obj_t* s_lbl_title = nullptr;
lv_obj_t* s_lbl_right = nullptr;
lv_obj_t* s_line = nullptr;  // under the bar, in the color of the app
lv_obj_t* s_say = nullptr;   // what the assistant hears and says, over the bar
lv_obj_t* s_mic = nullptr;
lv_obj_t* s_left = nullptr;
lv_obj_t* s_right = nullptr;
lv_obj_t* s_live = nullptr;  // home: the song, the next reminder and the door take turns beside the microphone
void (*s_on_left)() = nullptr;
void (*s_on_right)() = nullptr;

const PhoneApp* s_app = nullptr;  // nullptr = home
const PhoneApp* s_next = nullptr;
bool s_switching = false;

XiaozhiState s_state = XiaozhiState::Idle;
uint32_t s_say_until = 0;
char s_clock[8] = "";

lv_obj_t* s_lbl_day = nullptr;    // on the tile of the clock
lv_obj_t* s_lbl_count = nullptr;  // on the tile of the alarms

void show_page(const PhoneApp* app);

void read_clock() {
    struct tm t = {};
    if (board_rtc_get(&t) != ESP_OK || t.tm_year + 1900 < 2020) return;
    std::snprintf(s_clock, sizeof(s_clock), "%02d:%02d", t.tm_hour, t.tm_min);
    char text[8];
    std::snprintf(text, sizeof(text), "%d", t.tm_mday);
    if (s_lbl_day) ui_set_text(s_lbl_day, text);
}

const char* door_text() {
    const DoorStatus* s = ui_lcd_get_cached_status();
    return !s || !s->hub_online ? "Chưa nối được cửa lab"
           : s->lockdown        ? "Cửa lab khóa toàn bộ"
           : s->latched_open    ? "Cửa lab đang mở"
           : s->allowed_now     ? "Cửa lab trong giờ mở"
                                : "Cửa lab ngoài giờ mở";
}

void show_live(const AssistView* view) {
    static char s_lines[3][256], s_shown[256] = "";
    int n = 0;
    if (view->music != AssistMusic::Off) std::snprintf(s_lines[n++], sizeof(s_lines[0]), LV_SYMBOL_AUDIO " %s", view->title);
    if (view->reminders) std::snprintf(s_lines[n++], sizeof(s_lines[0]), LV_SYMBOL_BELL " %s", view->next);
    std::snprintf(s_lines[n++], sizeof(s_lines[0]), LV_SYMBOL_HOME " %s", door_text());
    const char* line = s_lines[lv_tick_get() / LIVE_TURN_MS % n];
    if (std::strcmp(s_shown, line) != 0) {
        std::snprintf(s_shown, sizeof(s_shown), "%s", line);
        lv_label_set_text(text_of(s_live), s_shown);
    }
    char count[8] = "";
    if (view->reminders) std::snprintf(count, sizeof(count), "%u", view->reminders);
    if (s_lbl_count) ui_set_text(s_lbl_count, count);
}

void draw_icon(lv_event_t* e) {
    const auto* app = static_cast<const PhoneApp*>(lv_event_get_user_data(e));
    lv_area_t area;
    lv_obj_get_coords(lv_event_get_target(e), &area);
    app->draw(lv_event_get_draw_ctx(e), (area.x1 + area.x2) / 2, area.y1 + 20);
}

void on_app(lv_event_t* e) {
    ui_lcd_note_user_touch();
    const auto* app = static_cast<const PhoneApp*>(lv_event_get_user_data(e));
    if (app->go) app->go();
    else show_page(app);
}

void on_live(lv_event_t*) {
    ui_lcd_note_user_touch();
    ui_lcd_phone_go(ui_lcd_get_assist()->music != AssistMusic::Off ? PhoneLink::Music : PhoneLink::Clock);
}

// Three rows of four; the tiles touch inside a row, like on the Nokia X.
void open_home() {
    constexpr lv_coord_t W = 79, H = 57;
    for (int i = 0; i < PHONE_APPS_N; ++i) {
        const PhoneApp& app = PHONE_APPS[i];
        lv_obj_t* tile = box(s_page, 2 + i % 4 * W, 1 + i / 4 * (H + 3), W, H, app.color);
        lv_obj_add_flag(tile, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(tile, lv_color_lighten(lv_color_hex(app.color), LV_OPA_40), LV_STATE_PRESSED);
        lv_obj_add_event_cb(tile, on_app, LV_EVENT_CLICKED, const_cast<PhoneApp*>(&app));
        if (app.draw) {
            lv_obj_add_event_cb(tile, draw_icon, LV_EVENT_DRAW_MAIN_END, const_cast<PhoneApp*>(&app));
        } else {
            lv_obj_t* icon = label(tile, &lv_font_montserrat_28, WHITE, app.symbol ? app.symbol : "");
            lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 4);
            if (!app.symbol) s_lbl_day = icon;
        }
        lv_obj_align(label(tile, &vn_font_16, WHITE, app.name), LV_ALIGN_BOTTOM_MID, 0, -1);
        if (i == PHONE_ALARMS) {
            s_lbl_count = label(tile, &vn_font_16, WHITE);
            lv_obj_align(s_lbl_count, LV_ALIGN_TOP_RIGHT, -8, 2);
        }
    }
    phone_set_keys(nullptr, nullptr, "");
    read_clock();
    show_live(ui_lcd_get_assist());
}

void switch_page(void*) {
    s_switching = false;
    if (s_app && s_app->close) s_app->close();
    s_lbl_day = s_lbl_count = nullptr;
    lv_obj_clean(s_page);
    s_app = s_next;
    ui_set_text(s_lbl_title, s_app ? s_app->name : "");
    ui_set_bg(s_line, s_app ? s_app->color : 0x000000);
    show(s_live, !s_app);
    show(s_left, s_app != nullptr);
    show(s_right, s_app != nullptr);
    lv_obj_set_x(s_mic, s_app ? (UI_LCD_W - MIC) / 2 : UI_LCD_W - MIC - 8);
    if (s_app) {
        phone_set_keys(nullptr, nullptr);
        s_app->open(s_page);
    } else {
        open_home();
    }
    screen_phone_update_status(nullptr, nullptr);
}

// Later, because the touched object is part of the page that goes away.
void show_page(const PhoneApp* app) {
    s_next = app;
    if (!s_switching) lv_async_call(switch_page, nullptr);
    s_switching = true;
}

void go_back() {
    if (s_app) show_page(nullptr);
}

// ---- Keys ----
void on_left(lv_event_t*) {
    ui_lcd_note_user_touch();
    if (s_on_left) s_on_left();
}
void on_right(lv_event_t*) {
    ui_lcd_note_user_touch();
    if (s_on_right) s_on_right();
    else go_back();
}
void on_mic(lv_event_t*) {
    ui_lcd_note_user_touch();
    xiaozhi_toggle_chat();
}

void draw_mic(lv_event_t* e) {
    lv_area_t area;
    lv_obj_get_coords(lv_event_get_target(e), &area);
    const lv_coord_t x = (area.x1 + area.x2) / 2, y = (area.y1 + area.y2) / 2;
    lv_draw_rect_dsc_t rect;
    lv_draw_rect_dsc_init(&rect);
    rect.bg_color = lv_color_white();
    rect.radius = LV_RADIUS_CIRCLE;
    const lv_area_t capsule = {static_cast<lv_coord_t>(x - 3), static_cast<lv_coord_t>(y - 11), static_cast<lv_coord_t>(x + 3), static_cast<lv_coord_t>(y + 2)};
    lv_draw_rect(lv_event_get_draw_ctx(e), &rect, &capsule);
    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.color = lv_color_white();
    arc.width = 2;
    const lv_point_t middle = {x, static_cast<lv_coord_t>(y - 1)};
    lv_draw_arc(lv_event_get_draw_ctx(e), &arc, &middle, 8, 0, 180);
    rect.radius = 0;
    const lv_area_t stem = {static_cast<lv_coord_t>(x - 1), static_cast<lv_coord_t>(y + 7), x, static_cast<lv_coord_t>(y + 11)};
    lv_draw_rect(lv_event_get_draw_ctx(e), &rect, &stem);
}

lv_obj_t* make_key(lv_coord_t x, lv_coord_t w, lv_text_align_t align, lv_event_cb_t action) {
    lv_obj_t* key = box(s_root, x, UI_LCD_H - PHONE_KEYS_H, w, PHONE_KEYS_H, 0x2A2A2A);
    lv_obj_add_flag(key, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_opa(key, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(key, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_add_event_cb(key, action, LV_EVENT_CLICKED, nullptr);
    label_in(key, 10, 8, w - 20, 22, &vn_font_16, WHITE, align);
    return key;
}

void on_root(lv_event_t* e) {
    lv_indev_t* touch = lv_indev_get_act();
    if (!touch) return;
    ui_lcd_note_user_touch();
    const lv_dir_t dir = lv_indev_get_gesture_dir(touch);
    lv_indev_wait_release(touch);
    if (dir == LV_DIR_RIGHT) go_back();
    else if (dir == LV_DIR_TOP && !s_app) ui_lcd_open_drawer();
}

}  // namespace

void phone_set_keys(const char* left, void (*on_left_key)(), const char* right, void (*on_right_key)()) {
    ui_set_text(text_of(s_left), left ? left : "");
    ui_set_text(text_of(s_right), right);
    s_on_left = on_left_key;
    s_on_right = on_right_key;
}

bool phone_is_visible(void) { return s_root && lv_scr_act() == s_root; }

void phone_open_app(const char* name) {
    for (const PhoneApp& app : PHONE_APPS) {
        if (std::strcmp(app.name, name) == 0) show_page(&app);
    }
}

lv_obj_t* screen_phone_create(void) {
    s_root = screen(0x000000);
    lv_obj_add_event_cb(s_root, on_root, LV_EVENT_GESTURE, nullptr);
    s_page = box(s_root, 0, PHONE_BAR_H, PHONE_PAGE_W, PHONE_PAGE_H, 0x000000);

    s_lbl_net = label(s_root, &vn_font_16, WHITE);
    lv_obj_set_pos(s_lbl_net, 6, 1);
    s_lbl_title = label(s_root, &vn_font_16, WHITE);
    lv_obj_align(s_lbl_title, LV_ALIGN_TOP_MID, 0, 1);
    s_lbl_right = label(s_root, &vn_font_16, WHITE);
    lv_obj_align(s_lbl_right, LV_ALIGN_TOP_RIGHT, -6, 1);
    s_line = box(s_root, 0, PHONE_BAR_H - 2, UI_LCD_W, 2, 0x000000);

    s_left = make_key(0, KEY_W, LV_TEXT_ALIGN_LEFT, on_left);
    s_right = make_key(UI_LCD_W - KEY_W, KEY_W, LV_TEXT_ALIGN_RIGHT, on_right);
    s_live = make_key(0, UI_LCD_W - MIC - 16, LV_TEXT_ALIGN_LEFT, on_live);
    s_mic = box(s_root, 0, UI_LCD_H - PHONE_KEYS_H + (PHONE_KEYS_H - MIC) / 2, MIC, MIC, 0x2563EB, MIC / 2);
    lv_obj_add_flag(s_mic, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(s_mic, 6);
    lv_obj_add_event_cb(s_mic, on_mic, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(s_mic, draw_mic, LV_EVENT_DRAW_MAIN_END, nullptr);

    s_say = box(s_root, 0, 0, UI_LCD_W, PHONE_BAR_H, 0x2563EB);
    lv_obj_clear_flag(s_say, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_say, LV_OBJ_FLAG_HIDDEN);
    label_in(s_say, 6, 1, UI_LCD_W - 12, 21, &vn_font_16, 0xFFFFFF);

    switch_page(nullptr);
    return s_root;
}

void screen_phone_home(void) {
    if (s_root) show_page(nullptr);
}

bool screen_phone_is_busy(void) { return s_app && s_app->busy; }

// Left = back (on the home page the drawer), right = home
bool screen_phone_take_button(int which) {
    if (!phone_is_visible() || which == 1) return false;
    if (!s_app) ui_lcd_open_drawer();
    else if (which == 0 && s_on_right) s_on_right();
    else go_back();
    return true;
}

void screen_phone_set_xiaozhi_state(XiaozhiState state, const char* subtitle) {
    if (!s_root) return;
    s_state = state;
    const char* text = "";
    uint32_t color = 0x2563EB;
    switch (state) {
        case XiaozhiState::Connecting: text = "Đang nối..."; color = 0xB45309; break;
        case XiaozhiState::Listening:  text = "Đang nghe..."; color = 0x15803D; break;
        case XiaozhiState::FollowUp:   text = "Nói tiếp đi, tôi đang nghe"; color = 0x15803D; break;
        case XiaozhiState::Thinking:   text = "Đang nghĩ..."; color = 0xB45309; break;
        case XiaozhiState::Speaking:   text = "Đang trả lời..."; color = 0x7C3AED; break;
        case XiaozhiState::Error:      text = "Có lỗi, thử lại nhé"; color = 0xB91C1C; break;
        default: break;
    }
    ui_set_bg(s_mic, color);
    if (state == XiaozhiState::Idle) {
        s_say_until = lv_tick_get() + SAY_SHOWN_MS;  // the last words stay a moment
        return;
    }
    static char s_shown[160] = "";
    if (subtitle && subtitle[0]) text = subtitle;
    if (std::strncmp(s_shown, text, sizeof(s_shown) - 1) != 0) {
        std::snprintf(s_shown, sizeof(s_shown), "%s", text);
        lv_point_t size;
        lv_txt_get_size(&size, s_shown, &vn_font_16, 0, 0, UI_LCD_W - 12, LV_TEXT_FLAG_NONE);
        const lv_coord_t lines = size.y > 24 ? 2 : 1;
        lv_obj_set_height(s_say, lines * 21 + 3);
        lv_obj_set_height(text_of(s_say), lines * 21);
        lv_label_set_text(text_of(s_say), s_shown);
    }
    ui_set_bg(s_say, color);
    show(s_say, true);
}

void screen_phone_update_status(const DoorStatus* status, const BatteryStatus* battery) {
    if (!s_root) return;
    static int s_percent = -1;
    static bool s_charging = false;
    if (battery) {
        s_percent = battery->percent;
        s_charging = battery->charging || battery->usb_powered;
    }
    if (status) ui_set_text(s_lbl_net, status->sta_connected ? LV_SYMBOL_WIFI " ACLAB" : LV_SYMBOL_CLOSE " Wi-Fi");
    const char* symbol = s_charging        ? LV_SYMBOL_CHARGE
                         : s_percent > 85  ? LV_SYMBOL_BATTERY_FULL
                         : s_percent > 60  ? LV_SYMBOL_BATTERY_3
                         : s_percent > 35  ? LV_SYMBOL_BATTERY_2
                         : s_percent > 12  ? LV_SYMBOL_BATTERY_1
                         : s_percent >= 0  ? LV_SYMBOL_BATTERY_EMPTY
                                           : "";
    const AssistView* view = ui_lcd_get_assist();
    char text[64];
    std::snprintf(text, sizeof(text), "%s%s%s %s", view->music != AssistMusic::Off ? LV_SYMBOL_AUDIO " " : "", view->reminders ? LV_SYMBOL_BELL " " : "", s_clock, symbol);
    ui_set_text(s_lbl_right, text);
}

void screen_phone_sync(const AssistView* view) {
    if (!phone_is_visible()) return;
    lv_indev_t* touch = lv_indev_get_next(nullptr);
    if (touch && touch->proc.state == LV_INDEV_STATE_PRESSED) ui_lcd_note_user_touch();
    if (s_state == XiaozhiState::Idle && lv_tick_get() - s_say_until < 0x80000000U) show(s_say, false);
    static uint32_t s_clock_read = 0;
    if (lv_tick_elaps(s_clock_read) >= 1000) {
        s_clock_read = lv_tick_get();
        read_clock();
        screen_phone_update_status(nullptr, nullptr);
    }
    if (!s_app) show_live(view);
    else if (s_app->tick) s_app->tick(view);
}
