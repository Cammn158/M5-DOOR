#include "screen_phone.h"

#include <cstdio>
#include <ctime>

#include "phone_apps.h"
#include "vn_font_16.h"

LV_FONT_DECLARE(vn_30);
LV_FONT_DECLARE(clock_font_70);

lv_font_t g_phone_font;

namespace {

lv_font_t s_symbols;

constexpr lv_coord_t BAR_H = 34;
constexpr lv_coord_t KEYS_H = 480 - BAR_H - PHONE_PAGE_H;
constexpr uint32_t SAY_SHOWN_MS = 2500;
constexpr uint32_t LIVE_TURN_MS = 5000;
constexpr uint32_t LIVE = 0x1597B5;

enum class Page : uint8_t { Home, App };

lv_obj_t* s_root = nullptr;
lv_obj_t* s_page = nullptr;
lv_obj_t* s_lbl_net = nullptr;
lv_obj_t* s_lbl_title = nullptr;
lv_obj_t* s_lbl_right = nullptr;
lv_obj_t* s_line = nullptr;  // under the bar, in the color of the app
lv_obj_t* s_say = nullptr;  // what the assistant hears and says, over the bar
lv_obj_t* s_lbl_say = nullptr;
lv_obj_t* s_mic = nullptr;
lv_obj_t* s_lbl_left = nullptr;
lv_obj_t* s_lbl_back = nullptr;
void (*s_on_left)() = nullptr;
void (*s_on_right)() = nullptr;

Page s_where = Page::Home;
Page s_next = Page::Home;
const PhoneApp* s_app = nullptr;
const PhoneApp* s_next_app = nullptr;
bool s_switching = false;

XiaozhiState s_xz = XiaozhiState::Idle;
uint32_t s_say_until = 0;
char s_clock[8] = "";

// Home page
lv_obj_t* s_lbl_time = nullptr;
lv_obj_t* s_lbl_weekday = nullptr;
lv_obj_t* s_lbl_date = nullptr;
lv_obj_t* s_lbl_live = nullptr;   // the song, the next reminder and the door take turns
lv_obj_t* s_lbl_day = nullptr;    // on the tile of the clock
lv_obj_t* s_lbl_count = nullptr;  // on the tile of the alarms

void show(Page page, const PhoneApp* app = nullptr);

void read_clock() {
    struct tm t = {};
    if (board_rtc_get(&t) != ESP_OK || t.tm_year + 1900 < 2020) return;
    std::snprintf(s_clock, sizeof(s_clock), "%02d:%02d", t.tm_hour, t.tm_min);
    if (!s_lbl_time) return;
    static const char* const DAYS[] = {"Chủ nhật", "Thứ hai", "Thứ ba", "Thứ tư", "Thứ năm", "Thứ sáu", "Thứ bảy"};
    char text[48];
    ui_set_text(s_lbl_time, s_clock);
    ui_set_text(s_lbl_weekday, DAYS[(t.tm_wday % 7 + 7) % 7]);
    std::snprintf(text, sizeof(text), "%d tháng %d, %d", t.tm_mday, t.tm_mon + 1, t.tm_year + 1900);
    ui_set_text(s_lbl_date, text);
    std::snprintf(text, sizeof(text), "%d", t.tm_mday);
    ui_set_text(s_lbl_day, text);
}

// ---- Pages ----
const char* door_text() {
    const DoorStatus* s = ui_lcd_get_cached_status();
    return !s || !s->hub_online ? "Chưa nối được cửa lab"
           : s->lockdown        ? "Cửa lab đang khóa toàn bộ"
           : s->latched_open    ? "Cửa lab đang mở"
           : s->allowed_now     ? "Cửa lab trong giờ mở"
                                : "Cửa lab ngoài giờ mở";
}

void show_live(const AssistView* view) {
    char lines[3][256];
    int n = 0;
    if (view->music != AssistMusic::Off) std::snprintf(lines[n++], sizeof(lines[0]), LV_SYMBOL_AUDIO "  %s", view->title);
    if (view->reminders) std::snprintf(lines[n++], sizeof(lines[0]), LV_SYMBOL_BELL "  %s", view->next);
    std::snprintf(lines[n++], sizeof(lines[0]), LV_SYMBOL_HOME "  %s", door_text());
    ui_set_text(s_lbl_live, lines[lv_tick_get() / LIVE_TURN_MS % n]);
    char count[8] = "";
    if (view->reminders) std::snprintf(count, sizeof(count), "%u", view->reminders);
    ui_set_text(s_lbl_count, count);
}

void draw_icon(lv_event_t* e) {
    const auto* app = static_cast<const PhoneApp*>(lv_event_get_user_data(e));
    lv_area_t box;
    lv_obj_get_coords(lv_event_get_target(e), &box);
    app->draw(lv_event_get_draw_ctx(e), (box.x1 + box.x2) / 2, (box.y1 + box.y2) / 2 - 11);
}

void on_app(lv_event_t* e) {
    const auto* app = static_cast<const PhoneApp*>(lv_event_get_user_data(e));
    if (app->go) app->go();
    else show(Page::App, app);
}

void on_live(lv_event_t*) {
    ui_lcd_phone_go(ui_lcd_get_assist()->music != AssistMusic::Off ? PhoneLink::Music : PhoneLink::Clock);
}

lv_obj_t* make_tile(lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, uint32_t color, lv_event_cb_t action, const PhoneApp* app) {
    lv_obj_t* tile = lv_obj_create(s_page);
    lv_obj_remove_style_all(tile);
    lv_obj_set_pos(tile, x, y);
    lv_obj_set_size(tile, w, h);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(tile, lv_color_hex(color), 0);
    lv_obj_set_style_bg_color(tile, lv_color_lighten(lv_color_hex(color), LV_OPA_40), LV_STATE_PRESSED);
    lv_obj_clear_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(tile, action, LV_EVENT_CLICKED, const_cast<PhoneApp*>(app));
    return tile;
}

// Two rows of four, then a square of four beside the big live tile. Tiles touch inside a row, like on the Nokia X.
void open_home() {
    constexpr lv_coord_t W = 116, H = 88, GAP = 8, SMALL = 96, LEFT = 8, BOTTOM_Y = 2 * (H + GAP);
    for (int i = 0; i < PHONE_APPS_N; ++i) {
        const PhoneApp& app = PHONE_APPS[i];
        lv_obj_t* tile = i < 8 ? make_tile(LEFT + i % 4 * W, i / 4 * (H + GAP), W, H, app.color, on_app, &app)
                               : make_tile(LEFT + i % 2 * W, BOTTOM_Y + (i - 8) / 2 * SMALL, W, SMALL, app.color, on_app, &app);
        if (app.draw) {
            lv_obj_add_event_cb(tile, draw_icon, LV_EVENT_DRAW_MAIN_END, const_cast<PhoneApp*>(&app));
        } else {
            lv_obj_t* icon = phone_label(tile, app.symbol ? &lv_font_montserrat_28 : &lv_font_montserrat_48, 0xFFFFFF,
                                         app.symbol ? app.symbol : "");
            lv_obj_align(icon, LV_ALIGN_CENTER, 0, -11);
            if (!app.symbol) s_lbl_day = icon;
        }
        lv_obj_align(phone_label(tile, &vn_font_16, 0xFFFFFF, app.name), LV_ALIGN_BOTTOM_MID, 0, -5);
        if (i == PHONE_ALARMS) {
            s_lbl_count = phone_label(tile, &vn_font_16, 0xFFFFFF, "");
            lv_obj_align(s_lbl_count, LV_ALIGN_TOP_RIGHT, -10, 8);
        }
    }

    lv_obj_t* live = make_tile(LEFT + 2 * W, BOTTOM_Y, 2 * W, 2 * SMALL, LIVE, on_live, nullptr);
    s_lbl_time = phone_label(live, &clock_font_70, 0xFFFFFF, "--:--");
    lv_obj_align(s_lbl_time, LV_ALIGN_TOP_MID, 0, 16);
    s_lbl_weekday = phone_label(live, &g_phone_font, 0xFFFFFF, "");
    lv_obj_align(s_lbl_weekday, LV_ALIGN_TOP_MID, 0, 76);
    s_lbl_date = phone_label(live, &vn_font_16, 0xFFFFFF, "");
    lv_obj_align(s_lbl_date, LV_ALIGN_TOP_MID, 0, 113);
    s_lbl_live = phone_label(live, &vn_font_16, 0xFFFFFF, "");
    lv_obj_set_width(s_lbl_live, 212);
    lv_obj_set_height(s_lbl_live, 44);
    lv_obj_set_style_text_align(s_lbl_live, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_lbl_live, LV_LABEL_LONG_DOT);
    lv_obj_align(s_lbl_live, LV_ALIGN_TOP_MID, 0, 143);

    phone_set_keys(nullptr, nullptr, "");
    read_clock();
    show_live(ui_lcd_get_assist());
}

void leave_page() {
    if (s_app && s_app->close) s_app->close();
    s_app = nullptr;
    s_lbl_time = s_lbl_weekday = s_lbl_date = s_lbl_live = s_lbl_day = s_lbl_count = nullptr;
    lv_obj_clean(s_page);
}

void switch_page(void*) {
    s_switching = false;
    leave_page();
    s_where = s_next;
    ui_set_text(s_lbl_title, s_where == Page::App ? s_next_app->name : "");
    ui_set_bg(s_line, s_where == Page::App ? s_next_app->color : 0x000000);
    if (s_where == Page::Home) {
        open_home();
    } else {
        s_app = s_next_app;
        phone_set_keys(nullptr, nullptr);
        s_app->open(s_page);
    }
    screen_phone_update_status(nullptr, nullptr);
}

// Later, because the touched object is part of the page that goes away.
void show(Page page, const PhoneApp* app) {
    s_next = page;
    s_next_app = app;
    if (!s_switching) lv_async_call(switch_page, nullptr);
    s_switching = true;
}

void go_back() {
    if (s_where == Page::App) show(Page::Home);
}

// ---- Keys ----
void on_left(lv_event_t*) {
    if (s_on_left) s_on_left();
}
void on_right(lv_event_t*) {
    if (s_on_right) s_on_right();
    else go_back();
}
void on_mic(lv_event_t*) { xiaozhi_toggle_chat(); }

void draw_mic(lv_event_t* e) {
    lv_area_t box;
    lv_obj_get_coords(lv_event_get_target(e), &box);
    const lv_coord_t x = (box.x1 + box.x2) / 2, y = (box.y1 + box.y2) / 2;
    lv_draw_rect_dsc_t rect;
    lv_draw_rect_dsc_init(&rect);
    rect.bg_color = lv_color_white();
    rect.radius = LV_RADIUS_CIRCLE;
    const lv_area_t capsule = {static_cast<lv_coord_t>(x - 5), static_cast<lv_coord_t>(y - 15), static_cast<lv_coord_t>(x + 5),
                               static_cast<lv_coord_t>(y + 5)};
    lv_draw_rect(lv_event_get_draw_ctx(e), &rect, &capsule);
    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.color = lv_color_white();
    arc.width = 3;
    const lv_point_t middle = {x, y};
    lv_draw_arc(lv_event_get_draw_ctx(e), &arc, &middle, 11, 0, 180);
    rect.radius = 0;
    const lv_area_t stem = {static_cast<lv_coord_t>(x - 1), static_cast<lv_coord_t>(y + 10), static_cast<lv_coord_t>(x + 1),
                            static_cast<lv_coord_t>(y + 16)};
    lv_draw_rect(lv_event_get_draw_ctx(e), &rect, &stem);
}

lv_obj_t* make_key(lv_coord_t x, lv_text_align_t align, lv_event_cb_t action) {
    lv_obj_t* key = lv_obj_create(s_root);
    lv_obj_remove_style_all(key);
    lv_obj_set_size(key, 196, KEYS_H);
    lv_obj_set_pos(key, x, 480 - KEYS_H);
    lv_obj_set_style_bg_color(key, lv_color_hex(0x2A2A2A), 0);
    lv_obj_set_style_bg_opa(key, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_clear_flag(key, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(key, action, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* label = phone_label(key, &g_phone_font, 0xF8FAFC, "");
    lv_obj_set_width(label, 172);
    lv_obj_set_style_text_align(label, align, 0);
    lv_obj_center(label);
    return label;
}

void on_root(lv_event_t* e) {
    if (lv_event_get_code(e) != LV_EVENT_GESTURE) return;
    lv_indev_t* indev = lv_indev_get_act();
    if (!indev) return;
    const lv_dir_t dir = lv_indev_get_gesture_dir(indev);
    lv_indev_wait_release(indev);
    if (dir == LV_DIR_RIGHT) go_back();
    else if (dir == LV_DIR_TOP && s_where == Page::Home) ui_lcd_open_drawer();
}

}  // namespace

lv_obj_t* phone_label(lv_obj_t* parent, const lv_font_t* font, uint32_t color, const char* text) {
    lv_obj_t* label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_label_set_text(label, text);
    return label;
}

void phone_set_keys(const char* left, void (*on_left_key)(), const char* right, void (*on_right_key)()) {
    ui_set_text(s_lbl_left, left ? left : "");
    ui_set_text(s_lbl_back, right);
    s_on_left = on_left_key;
    s_on_right = on_right_key;
}

bool phone_is_visible(void) { return s_root && lv_scr_act() == s_root; }
void phone_open_app(const char* name) {
    for (const PhoneApp& app : PHONE_APPS) {
        if (strcmp(app.name, name) == 0) show(Page::App, &app);
    }
}

lv_obj_t* screen_phone_create(void) {
    g_phone_font = vn_30;
    g_phone_font.fallback = &s_symbols;
    s_symbols = lv_font_montserrat_28;
    s_symbols.fallback = &vn_font_16;

    s_root = lv_obj_create(nullptr);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(0x000000), 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_text_font(s_root, &vn_font_16, 0);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_root, on_root, LV_EVENT_GESTURE, nullptr);

    s_page = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_page);
    lv_obj_set_pos(s_page, 0, BAR_H);
    lv_obj_set_size(s_page, PHONE_PAGE_W, PHONE_PAGE_H);
    lv_obj_clear_flag(s_page, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_net = phone_label(s_root, &vn_font_16, 0xF8FAFC, "");
    lv_obj_align(s_lbl_net, LV_ALIGN_TOP_LEFT, 14, 7);
    s_lbl_title = phone_label(s_root, &vn_font_16, 0xF8FAFC, "");
    lv_obj_align(s_lbl_title, LV_ALIGN_TOP_MID, 0, 7);
    s_lbl_right = phone_label(s_root, &vn_font_16, 0xF8FAFC, "");
    lv_obj_align(s_lbl_right, LV_ALIGN_TOP_RIGHT, -14, 7);

    s_line = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_line);
    lv_obj_set_pos(s_line, 0, BAR_H - 3);
    lv_obj_set_size(s_line, 480, 3);
    lv_obj_set_style_bg_opa(s_line, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_line, lv_color_hex(0x000000), 0);

    s_lbl_left = make_key(0, LV_TEXT_ALIGN_LEFT, on_left);
    s_lbl_back = make_key(284, LV_TEXT_ALIGN_RIGHT, on_right);
    lv_obj_t* between = lv_obj_create(s_root);
    lv_obj_remove_style_all(between);
    lv_obj_set_pos(between, 196, 480 - KEYS_H);
    lv_obj_set_size(between, 88, KEYS_H);
    lv_obj_clear_flag(between, LV_OBJ_FLAG_SCROLLABLE);
    s_mic = lv_obj_create(between);
    lv_obj_remove_style_all(s_mic);
    lv_obj_set_size(s_mic, 52, 52);
    lv_obj_center(s_mic);
    lv_obj_set_ext_click_area(s_mic, 8);
    lv_obj_set_style_radius(s_mic, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_mic, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_mic, lv_color_hex(0x2563EB), 0);
    lv_obj_clear_flag(s_mic, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_mic, on_mic, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(s_mic, draw_mic, LV_EVENT_DRAW_MAIN_END, nullptr);

    s_say = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_say);
    lv_obj_set_size(s_say, 480, BAR_H);
    lv_obj_set_style_bg_opa(s_say, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_say, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_say, LV_OBJ_FLAG_HIDDEN);
    s_lbl_say = phone_label(s_say, &vn_font_16, 0xFFFFFF, "");
    lv_obj_set_size(s_lbl_say, 456, 21);
    lv_obj_set_style_text_align(s_lbl_say, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_lbl_say, LV_LABEL_LONG_DOT);
    lv_obj_center(s_lbl_say);

    open_home();
    return s_root;
}

void screen_phone_home(void) {
    if (s_root) show(Page::Home);
}

bool screen_phone_is_busy(void) { return s_app && s_app->busy; }

void screen_phone_set_xiaozhi_state(XiaozhiState state, const char* subtitle) {
    if (!s_root) return;
    s_xz = state;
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
    ui_set_text(s_lbl_say, subtitle && subtitle[0] ? subtitle : text);
    ui_set_bg(s_say, color);
    lv_obj_clear_flag(s_say, LV_OBJ_FLAG_HIDDEN);
}

void screen_phone_update_status(const DoorStatus* status, const BatteryStatus* battery) {
    if (!s_root) return;
    static int s_percent = -1;
    static bool s_charging = false;
    if (battery) {
        s_percent = battery->percent;
        s_charging = battery->charging || battery->usb_powered;
    }
    if (status) ui_set_text(s_lbl_net, status->sta_connected ? LV_SYMBOL_WIFI "  ACLAB" : LV_SYMBOL_CLOSE "  Mất Wi-Fi");
    const char* symbol = s_charging        ? LV_SYMBOL_CHARGE
                         : s_percent > 85  ? LV_SYMBOL_BATTERY_FULL
                         : s_percent > 60  ? LV_SYMBOL_BATTERY_3
                         : s_percent > 35  ? LV_SYMBOL_BATTERY_2
                         : s_percent > 12  ? LV_SYMBOL_BATTERY_1
                         : s_percent >= 0  ? LV_SYMBOL_BATTERY_EMPTY
                                           : "";
    const AssistView* view = ui_lcd_get_assist();
    char text[64];
    std::snprintf(text, sizeof(text), "%s%s%s  %s", view->music != AssistMusic::Off ? LV_SYMBOL_AUDIO "  " : "",
                  view->reminders ? LV_SYMBOL_BELL "  " : "", s_clock, symbol);
    ui_set_text(s_lbl_right, text);
}

void screen_phone_sync(const AssistView* view) {
    if (!phone_is_visible()) return;
    lv_indev_t* touch = lv_indev_get_next(nullptr);
    if (touch && touch->proc.state == LV_INDEV_STATE_PRESSED) ui_lcd_note_user_touch();
    if (s_xz == XiaozhiState::Idle && lv_tick_get() - s_say_until < 0x80000000U) lv_obj_add_flag(s_say, LV_OBJ_FLAG_HIDDEN);

    static uint32_t s_clock_read = 0;
    if (lv_tick_elaps(s_clock_read) >= 1000) {
        s_clock_read = lv_tick_get();
        read_clock();
        screen_phone_update_status(nullptr, nullptr);
    }
    if (s_lbl_live) show_live(view);
    if (s_app && s_app->tick) s_app->tick(view);
}
