#include "phone_apps.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

#include "board_hal.h"
#include "cJSON.h"
#include "clock_font_112.h"
#include "lab_door/nuc_hub_client.h"
#include "phone_logic.h"
#include "ui_lcd_internal.h"
#include "vn_font_16.h"

namespace {

constexpr uint32_t WHITE = 0xF8FAFC;
constexpr uint32_t GREY = 0x94A3B8;
constexpr uint32_t GREEN = 0x2E9E1F;
constexpr uint32_t RED = 0xDC2626;
constexpr uint32_t AMBER = 0xFBBF24;
constexpr uint32_t PANEL = 0x2A2A2A;
constexpr uint32_t MUSIC = 0xC62828;
constexpr uint32_t LAMP = 0x8E24AA;
constexpr uint32_t CALC = 0xA3195B;
constexpr uint32_t BLUE = 0x2B5FD9;

// ---- Shared ----
lv_obj_t* box(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, uint32_t color, lv_coord_t radius) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

lv_obj_t* button(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, uint32_t color, const lv_font_t* font,
                 const char* text, lv_event_cb_t action, void* data = nullptr) {
    lv_obj_t* o = box(parent, x, y, w, h, color, 0);
    lv_obj_set_style_bg_color(o, lv_color_lighten(lv_color_hex(color), LV_OPA_30), LV_STATE_PRESSED);
    lv_obj_add_event_cb(o, action, LV_EVENT_CLICKED, data);
    lv_obj_center(phone_label(o, font, WHITE, text));
    return o;
}

lv_obj_t* note(lv_obj_t* page, lv_coord_t y, lv_coord_t h) {  // one or two lines in the middle
    lv_obj_t* label = phone_label(page, &vn_font_16, AMBER, "");
    lv_obj_set_pos(label, 20, y);
    lv_obj_set_size(label, 440, h);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    return label;
}

void style_items(lv_obj_t* matrix, const lv_font_t* font, uint32_t color) {
    lv_obj_set_style_bg_opa(matrix, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(matrix, 0, 0);
    lv_obj_set_style_pad_all(matrix, 0, 0);
    lv_obj_set_style_pad_gap(matrix, 8, 0);
    lv_obj_set_style_text_font(matrix, font, LV_PART_ITEMS);
    lv_obj_set_style_text_color(matrix, lv_color_hex(WHITE), LV_PART_ITEMS);
    lv_obj_set_style_bg_color(matrix, lv_color_hex(color), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(matrix, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_border_width(matrix, 0, LV_PART_ITEMS);
    lv_obj_set_style_shadow_width(matrix, 0, LV_PART_ITEMS);
    lv_obj_set_style_radius(matrix, 0, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(matrix, lv_color_hex(0x5A5A5A), static_cast<lv_style_selector_t>(LV_PART_ITEMS) | LV_STATE_PRESSED);
}

void ask(const char* tool, cJSON* args) {
    char* text = cJSON_PrintUnformatted(args);
    cJSON_Delete(args);
    if (text) assist_ask(tool, text);
    cJSON_free(text);
}

// ---- Icons that no font has ----
void fill(lv_draw_ctx_t* ctx, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, uint32_t color, lv_coord_t radius) {
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = lv_color_hex(color);
    dsc.radius = radius;
    const lv_area_t area = {x, y, static_cast<lv_coord_t>(x + w - 1), static_cast<lv_coord_t>(y + h - 1)};
    lv_draw_rect(ctx, &dsc, &area);
}
void line(lv_draw_ctx_t* ctx, lv_coord_t x1, lv_coord_t y1, lv_coord_t x2, lv_coord_t y2, lv_coord_t width) {
    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.color = lv_color_white();
    dsc.width = width;
    dsc.round_start = dsc.round_end = 1;
    const lv_point_t a = {x1, y1}, b = {x2, y2};
    lv_draw_line(ctx, &dsc, &a, &b);
}
void circle(lv_draw_ctx_t* ctx, lv_coord_t x, lv_coord_t y, uint16_t radius, lv_coord_t width) {
    lv_draw_arc_dsc_t dsc;
    lv_draw_arc_dsc_init(&dsc);
    dsc.color = lv_color_white();
    dsc.width = width;
    const lv_point_t middle = {x, y};
    lv_draw_arc(ctx, &dsc, &middle, radius, 0, 360);
}
void draw_stopwatch(lv_draw_ctx_t* ctx, lv_coord_t x, lv_coord_t y) {
    fill(ctx, x - 5, y - 24, 10, 5, 0xFFFFFF, 1);
    fill(ctx, x - 2, y - 20, 4, 5, 0xFFFFFF, 0);
    circle(ctx, x, y + 4, 19, 4);
    line(ctx, x, y + 4, x + 8, y - 4, 4);
}
void draw_lamp(lv_draw_ctx_t* ctx, lv_coord_t x, lv_coord_t y) {
    fill(ctx, x - 15, y - 23, 30, 30, 0xFFFFFF, 15);
    fill(ctx, x - 7, y + 2, 14, 10, 0xFFFFFF, 0);
    fill(ctx, x - 7, y + 14, 14, 3, 0xFFFFFF, 1);
    fill(ctx, x - 5, y + 19, 10, 3, 0xFFFFFF, 1);
}
void draw_calculator(lv_draw_ctx_t* ctx, lv_coord_t x, lv_coord_t y) {
    fill(ctx, x - 17, y - 22, 34, 44, 0xFFFFFF, 5);
    fill(ctx, x - 12, y - 17, 24, 9, CALC, 1);
    for (int i = 0; i < 9; ++i) fill(ctx, x - 12 + (i % 3) * 9, y - 3 + (i / 3) * 8, 6, 5, CALC, 1);
}
void draw_snake(lv_draw_ctx_t* ctx, lv_coord_t x, lv_coord_t y) {
    constexpr int8_t CELLS[][2] = {{-2, 1}, {-2, 0}, {-2, -1}, {-1, -1}, {0, -1}, {0, 0}, {0, 1}, {1, 1}, {2, 1}, {2, 0}};
    for (const auto& c : CELLS) fill(ctx, x + c[0] * 10 - 4, y + c[1] * 10 + 1, 9, 9, 0xFFFFFF, 1);
    fill(ctx, x + 17, y - 16, 7, 7, 0xFEF08A, 4);
}

// ---- Call to the door ----
lv_obj_t* s_call_state = nullptr;
lv_obj_t* s_call_key = nullptr;
lv_obj_t* s_call_symbol = nullptr;
uint32_t s_call_since = 0;
bool s_calling = false;

void on_call(lv_event_t*) {
    if (nuc_hub_intercom_is_active()) {
        nuc_hub_intercom_stop();
        ui_set_text(s_call_state, "Đã kết thúc");
    } else if (nuc_hub_intercom_start() != ESP_OK) {
        ui_set_text(s_call_state, "Không gọi được, cửa lab chưa kết nối");
    }
}
void call_tick(const AssistView*) {
    const bool on = nuc_hub_intercom_is_active();
    if (on && !s_calling) s_call_since = lv_tick_get();
    if (!on && s_calling) ui_set_text(s_call_state, "Đã kết thúc");
    s_calling = on;
    if (on) {
        const unsigned s = lv_tick_elaps(s_call_since) / 1000;
        char text[48];
        std::snprintf(text, sizeof(text), "Đang nói chuyện  %02u:%02u", s / 60, s % 60);
        ui_set_text(s_call_state, text);
    }
    ui_set_bg(s_call_key, on ? RED : GREEN);
    ui_set_text(s_call_symbol, on ? LV_SYMBOL_CLOSE : LV_SYMBOL_CALL);
}
void go_door() { ui_lcd_phone_go(PhoneLink::Dashboard); }
void call_open(lv_obj_t* page) {
    lv_obj_t* photo = box(page, 180, 28, 120, 120, GREEN, 0);
    lv_obj_center(phone_label(photo, &lv_font_montserrat_48, WHITE, LV_SYMBOL_HOME));
    lv_obj_align(phone_label(page, &g_phone_font, WHITE, "Cửa chính lab"), LV_ALIGN_TOP_MID, 0, 162);
    s_call_state = note(page, 212, 44);
    const DoorStatus* status = ui_lcd_get_cached_status();
    ui_set_text(s_call_state, status && status->hub_online ? "Chạm nút xanh để nói chuyện với người ngoài cửa"
                                                           : "Cửa lab chưa kết nối");
    s_call_key = box(page, 192, 268, 96, 96, GREEN, LV_RADIUS_CIRCLE);
    lv_obj_add_event_cb(s_call_key, on_call, LV_EVENT_CLICKED, nullptr);
    s_call_symbol = phone_label(s_call_key, &lv_font_montserrat_28, WHITE, LV_SYMBOL_CALL);
    lv_obj_center(s_call_symbol);
    s_calling = false;
    phone_set_keys("Cửa lab", go_door);
}
void call_close() {
    if (nuc_hub_intercom_is_active()) nuc_hub_intercom_stop();  // the microphone must not stay open unseen
}

// ---- Music ----
lv_obj_t* s_song = nullptr;
lv_obj_t* s_song_note = nullptr;

void find_song(const char* query) {
    cJSON* args = cJSON_CreateObject();
    cJSON_AddStringToObject(args, "query", query);
    ask("panel.play_music", args);
    ui_set_text(s_song_note, "Đang tìm...");
}
void find_typed_song() { find_song(lv_textarea_get_text(s_song)); }
void on_suggestion(lv_event_t* e) { find_song(static_cast<const char*>(lv_event_get_user_data(e))); }
void on_keyboard(lv_event_t* e) {
    if (lv_event_get_code(e) == LV_EVENT_READY) find_typed_song();
}
void music_open(lv_obj_t* page) {
    s_song = lv_textarea_create(page);
    lv_obj_set_pos(s_song, 12, 4);
    lv_obj_set_size(s_song, 456, 48);
    lv_textarea_set_one_line(s_song, true);
    lv_textarea_set_max_length(s_song, 80);
    lv_textarea_set_placeholder_text(s_song, "Tên bài hát, ca sĩ (gõ không dấu cũng được)");
    lv_obj_set_style_text_font(s_song, &vn_font_16, 0);
    lv_obj_set_style_text_color(s_song, lv_color_hex(WHITE), 0);
    lv_obj_set_style_text_color(s_song, lv_color_hex(GREY), LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_style_bg_color(s_song, lv_color_hex(0x000000), 0);
    lv_obj_set_style_radius(s_song, 0, 0);
    lv_obj_set_style_border_color(s_song, lv_color_hex(MUSIC), 0);
    lv_obj_add_state(s_song, LV_STATE_FOCUSED);

    static constexpr const char* SUGGESTIONS[][2] = {
        {"Nhạc trẻ", "nhạc trẻ Việt Nam hay nhất"}, {"Sơn Tùng", "Sơn Tùng M-TP"}, {"Lofi", "lofi chill Việt Nam"}, {"Không lời", "nhạc không lời thư giãn"}};
    for (int i = 0; i < 4; ++i) {
        button(page, 12 + i * 116, 58, 108, 40, MUSIC, &vn_font_16, SUGGESTIONS[i][0], on_suggestion,
               const_cast<char*>(SUGGESTIONS[i][1]));
    }
    s_song_note = note(page, 102, 44);

    lv_obj_t* keyboard = lv_keyboard_create(page);
    lv_obj_set_size(keyboard, 480, 238);
    lv_obj_align(keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(keyboard, s_song);
    style_items(keyboard, &vn_font_16, PANEL);
    lv_obj_set_style_bg_color(keyboard, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(keyboard, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(keyboard, 6, 0);
    lv_obj_set_style_pad_gap(keyboard, 5, 0);
    lv_obj_set_style_radius(keyboard, 0, 0);
    lv_obj_clear_flag(keyboard, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(keyboard, on_keyboard, LV_EVENT_READY, nullptr);
    phone_set_keys("Tìm", find_typed_song);
}
void music_tick(const AssistView*) {
    std::string text;
    bool ok = false;
    if (assist_answer(&text, &ok) && !ok) ui_set_text(s_song_note, text.c_str());  // otherwise the music screen appears
}
void music_go() {
    if (ui_lcd_get_assist()->music != AssistMusic::Off) ui_lcd_phone_go(PhoneLink::Music);
    else phone_open_app("YouTube");
}

// ---- Alarms ----
constexpr size_t MAX_ROWS = 20;
lv_obj_t* s_alarm_page = nullptr;
lv_obj_t* s_alarm_note = nullptr;
lv_obj_t* s_hour = nullptr;
lv_obj_t* s_minute = nullptr;
lv_obj_t* s_repeat = nullptr;
int s_shown = -1;  // reminders in the list; -1 = the list is not on the screen
uint32_t s_shown_sum = 0;
AssistReminder* s_rows = nullptr;

void alarm_list();

void on_delete(lv_event_t* e) {
    cJSON* args = cJSON_CreateObject();
    cJSON_AddNumberToObject(args, "number", static_cast<double>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e))));
    ask("panel.cancel_reminder", args);
}
void save_alarm() {
    static constexpr const char* REPEATS[] = {"không", "mỗi ngày", "các ngày trong tuần"};
    char clock[8];
    std::snprintf(clock, sizeof(clock), "%02u:%02u", static_cast<unsigned>(lv_roller_get_selected(s_hour) % 24),
                  static_cast<unsigned>(lv_roller_get_selected(s_minute) % 60));
    int repeat = 0;
    for (int i = 0; i < 3; ++i) {
        if (lv_btnmatrix_has_btn_ctrl(s_repeat, i, LV_BTNMATRIX_CTRL_CHECKED)) repeat = i;
    }
    cJSON* args = cJSON_CreateObject();
    cJSON_AddStringToObject(args, "message", "Báo thức");
    cJSON_AddStringToObject(args, "time", clock);
    cJSON_AddStringToObject(args, "repeat", REPEATS[repeat]);
    ask("panel.set_reminder", args);
    alarm_list();
}
lv_obj_t* roller(lv_coord_t x, int count, int selected) {
    std::string options;
    char text[8];
    for (int i = 0; i < count; ++i) {
        std::snprintf(text, sizeof(text), i ? "\n%02d" : "%02d", i);
        options += text;
    }
    lv_obj_t* o = lv_roller_create(s_alarm_page);
    // Not the endless mode: it repeats the list seven times, and 7 * 60 rows are taller than LVGL can count.
    lv_roller_set_options(o, options.c_str(), LV_ROLLER_MODE_NORMAL);
    lv_obj_set_style_text_font(o, &g_phone_font, 0);
    lv_obj_set_style_text_color(o, lv_color_hex(GREY), 0);
    lv_obj_set_style_text_color(o, lv_color_hex(WHITE), LV_PART_SELECTED);
    lv_obj_set_style_bg_color(o, lv_color_hex(PANEL), 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(BLUE), LV_PART_SELECTED);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_width(o, 130);
    lv_roller_set_visible_row_count(o, 4);
    lv_roller_set_selected(o, static_cast<uint16_t>(selected), LV_ANIM_OFF);
    lv_obj_set_pos(o, x, 20);
    return o;
}
void add_alarm() {
    s_shown = -1;
    lv_obj_clean(s_alarm_page);
    struct tm t = {};
    board_rtc_get(&t);
    s_hour = roller(90, 24, (t.tm_hour + 1) % 24);
    s_minute = roller(260, 60, 0);
    lv_obj_t* colon = phone_label(s_alarm_page, &g_phone_font, WHITE, ":");
    lv_obj_align(colon, LV_ALIGN_TOP_MID, 0, 88);

    static const char* const MAP[] = {"Một lần", "Mỗi ngày", "Thứ 2 - 6", ""};
    s_repeat = lv_btnmatrix_create(s_alarm_page);
    lv_btnmatrix_set_map(s_repeat, const_cast<const char**>(MAP));
    lv_btnmatrix_set_btn_ctrl_all(s_repeat, LV_BTNMATRIX_CTRL_CHECKABLE);
    lv_btnmatrix_set_one_checked(s_repeat, true);
    lv_btnmatrix_set_btn_ctrl(s_repeat, 0, LV_BTNMATRIX_CTRL_CHECKED);
    lv_obj_set_pos(s_repeat, 20, 286);
    lv_obj_set_size(s_repeat, 440, 60);
    style_items(s_repeat, &vn_font_16, PANEL);
    lv_obj_set_style_bg_color(s_repeat, lv_color_hex(BLUE), static_cast<lv_style_selector_t>(LV_PART_ITEMS) | LV_STATE_CHECKED);
    phone_set_keys("Lưu", save_alarm, "Hủy", alarm_list);
}
void alarm_list() {
    const int count = static_cast<int>(assist_list_reminders(s_rows, MAX_ROWS));
    lv_obj_clean(s_alarm_page);
    s_alarm_note = note(s_alarm_page, 8, 44);
    for (int i = 0; i < count; ++i) {
        lv_obj_t* row = box(s_alarm_page, 14, 58 + i * 74, 452, 66, PANEL, 0);
        lv_obj_t* text = phone_label(row, &vn_font_16, WHITE, s_rows[i].text);
        lv_obj_set_width(text, 364);
        lv_obj_set_style_max_height(text, 48, 0);
        lv_obj_align(text, LV_ALIGN_LEFT_MID, 14, 0);
        button(row, 390, 7, 54, 52, 0x7F1D1D, &vn_font_16, LV_SYMBOL_TRASH, on_delete,
               reinterpret_cast<void*>(static_cast<intptr_t>(s_rows[i].id)));
    }
    if (!count) {
        lv_obj_t* empty = phone_label(s_alarm_page, &g_phone_font, GREY, "Chưa có báo thức nào");
        lv_obj_align(empty, LV_ALIGN_TOP_MID, 0, 150);
    }
    s_shown = count;
    s_shown_sum = 0;
    for (int i = 0; i < count; ++i) s_shown_sum = s_shown_sum * 31 + static_cast<uint32_t>(s_rows[i].id);
    phone_set_keys("Thêm", add_alarm);
}
void alarm_open(lv_obj_t* page) {
    s_alarm_page = box(page, 0, 0, PHONE_PAGE_W, PHONE_PAGE_H, 0, 0);
    lv_obj_set_style_bg_opa(s_alarm_page, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(s_alarm_page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_alarm_page, LV_DIR_VER);
    s_rows = static_cast<AssistReminder*>(lv_mem_alloc(MAX_ROWS * sizeof(AssistReminder)));
    if (s_rows) alarm_list();
}
void alarm_close() {
    lv_mem_free(s_rows);
    s_rows = nullptr;
    s_shown = -1;
}
void alarm_tick(const AssistView*) {
    if (!s_rows) return;
    std::string text;
    bool ok = false;
    const bool answered = assist_answer(&text, &ok);
    if (s_shown >= 0) {
        const int count = static_cast<int>(assist_list_reminders(s_rows, MAX_ROWS));
        uint32_t sum = 0;
        for (int i = 0; i < count; ++i) sum = sum * 31 + static_cast<uint32_t>(s_rows[i].id);
        if (count != s_shown || sum != s_shown_sum) alarm_list();
        if (answered) ui_set_text(s_alarm_note, text.c_str());
    }
}

// ---- Lamp ----
struct LampColor {
    const char* name;
    uint32_t color;
};
constexpr LampColor LAMP_COLORS[] = {{"trắng ấm", 0xFFD080}, {"trắng", 0xFFFFFF}, {"vàng", 0xFFC000}, {"cam", 0xFF7000},
                                     {"đỏ", 0xFF0000},       {"hồng", 0xFF4090}, {"tím", 0x8000FF},  {"xanh dương", 0x0060FF},
                                     {"xanh lá", 0x00FF00}};
lv_obj_t* s_lamp_note = nullptr;

void ask_lamp(bool on, const char* color, int brightness) {
    cJSON* args = cJSON_CreateObject();
    cJSON_AddBoolToObject(args, "on", on);
    if (color) cJSON_AddStringToObject(args, "color", color);
    if (brightness) cJSON_AddNumberToObject(args, "brightness", brightness);
    ask("light", args);
}
void on_lamp(lv_event_t* e) { ask_lamp(lv_event_get_user_data(e) != nullptr, nullptr, 0); }
void on_lamp_color(lv_event_t* e) { ask_lamp(true, static_cast<const LampColor*>(lv_event_get_user_data(e))->name, 0); }
void on_lamp_slider(lv_event_t* e) { ask_lamp(true, nullptr, lv_slider_get_value(lv_event_get_target(e))); }
void lamp_open(lv_obj_t* page) {
    button(page, 20, 16, 212, 84, LAMP, &g_phone_font, "Bật đèn", on_lamp, const_cast<LampColor*>(LAMP_COLORS));
    button(page, 248, 16, 212, 84, PANEL, &g_phone_font, "Tắt đèn", on_lamp);
    for (int i = 0; i < 9; ++i) {
        lv_obj_t* o = box(page, 17 + i * 50, 128, 46, 46, LAMP_COLORS[i].color, 0);
        lv_obj_set_style_border_color(o, lv_color_hex(WHITE), 0);
        lv_obj_set_style_border_width(o, 2, 0);
        lv_obj_set_style_border_width(o, 6, LV_STATE_PRESSED);
        lv_obj_add_event_cb(o, on_lamp_color, LV_EVENT_CLICKED, const_cast<LampColor*>(&LAMP_COLORS[i]));
    }
    lv_obj_set_pos(phone_label(page, &vn_font_16, WHITE, "Độ sáng"), 24, 204);
    lv_obj_t* slider = lv_slider_create(page);
    lv_slider_set_range(slider, 5, 100);
    lv_slider_set_value(slider, 60, LV_ANIM_OFF);
    lv_obj_set_pos(slider, 36, 244);
    lv_obj_set_size(slider, 408, 18);
    lv_obj_set_ext_click_area(slider, 16);
    lv_obj_set_style_bg_color(slider, lv_color_hex(PANEL), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(slider, lv_color_hex(0xFACC15), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider, lv_color_hex(WHITE), LV_PART_KNOB);
    lv_obj_clear_flag(slider, LV_OBJ_FLAG_GESTURE_BUBBLE);  // sliding is not going back
    lv_obj_add_event_cb(slider, on_lamp_slider, LV_EVENT_RELEASED, nullptr);
    s_lamp_note = note(page, 306, 44);
}
void lamp_tick(const AssistView*) {
    std::string text;
    bool ok = false;
    if (assist_answer(&text, &ok)) ui_set_text(s_lamp_note, text.c_str());
}

// ---- Calculator ----
constexpr char CALC_KEYS[] = "C<%/789*456-123+s0.=";
phone::Calculator* s_calc = nullptr;
lv_obj_t* s_calc_text = nullptr;
lv_obj_t* s_calc_op = nullptr;

void on_calc(lv_event_t* e) {
    if (lv_event_get_code(e) == LV_EVENT_DRAW_PART_BEGIN) {
        lv_obj_draw_part_dsc_t* part = lv_event_get_draw_part_dsc(e);
        if (part->part != LV_PART_ITEMS || lv_btnmatrix_get_selected_btn(lv_event_get_target(e)) == part->id) return;
        const char key = CALC_KEYS[part->id];
        if (key == '=') part->rect_dsc->bg_color = lv_color_hex(0xE4611B);
        else if (std::strchr("+-*/", key)) part->rect_dsc->bg_color = lv_color_hex(CALC);
        else if (std::strchr("C<%", key)) part->rect_dsc->bg_color = lv_color_hex(0x4A4A4A);
        return;
    }
    const uint16_t id = lv_btnmatrix_get_selected_btn(lv_event_get_target(e));
    if (id >= sizeof(CALC_KEYS) - 1) return;
    s_calc->press(CALC_KEYS[id]);
    ui_set_text(s_calc_text, s_calc->text().c_str());
    const char op = s_calc->operation();
    ui_set_text(s_calc_op, op == '+' ? "+" : op == '-' ? "-" : op == '*' ? "x" : op == '/' ? ":" : "");
}
void calc_open(lv_obj_t* page) {
    static phone::Calculator calculator;  // the last number is still there next time
    s_calc = &calculator;
    lv_obj_t* display = box(page, 12, 6, 456, 76, 0xA3B899, 0);
    s_calc_op = phone_label(display, &g_phone_font, 0x1A2414, "");
    lv_obj_align(s_calc_op, LV_ALIGN_LEFT_MID, 14, 0);
    s_calc_text = phone_label(display, &g_phone_font, 0x1A2414, calculator.text().c_str());
    lv_obj_set_width(s_calc_text, 390);
    lv_obj_set_style_text_align(s_calc_text, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(s_calc_text, LV_ALIGN_RIGHT_MID, -14, 0);
    static const char* const MAP[] = {"C", LV_SYMBOL_BACKSPACE, "%", ":", "\n", "7", "8", "9", "x", "\n", "4", "5", "6", "-", "\n",
                                      "1", "2", "3", "+", "\n", "+/-", "0", ".", "=", ""};
    lv_obj_t* keys = lv_btnmatrix_create(page);
    lv_btnmatrix_set_map(keys, const_cast<const char**>(MAP));
    lv_btnmatrix_set_btn_ctrl_all(keys, LV_BTNMATRIX_CTRL_CLICK_TRIG);
    lv_obj_set_pos(keys, 12, 90);
    lv_obj_set_size(keys, 456, 288);
    style_items(keys, &g_phone_font, PANEL);
    lv_obj_add_event_cb(keys, on_calc, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_add_event_cb(keys, on_calc, LV_EVENT_DRAW_PART_BEGIN, nullptr);
}

// ---- Stopwatch ----
lv_obj_t* s_watch_text = nullptr;
lv_obj_t* s_watch_tenths = nullptr;
lv_timer_t* s_watch_timer = nullptr;
bool s_watch_on = false;  // it goes on while the app is closed
uint32_t s_watch_from = 0;
uint32_t s_watch_ms = 0;

void show_watch(lv_timer_t*) {
    const uint32_t ms = s_watch_ms + (s_watch_on ? lv_tick_elaps(s_watch_from) : 0);
    const unsigned s = ms / 1000;
    char text[16];
    std::snprintf(text, sizeof(text), "%02u:%02u", s / 60 % 100, s % 60);
    ui_set_text(s_watch_text, text);
    std::snprintf(text, sizeof(text), ".%u", static_cast<unsigned>(ms / 100 % 10));
    ui_set_text(s_watch_tenths, text);
}
void toggle_watch() {
    if (s_watch_on) s_watch_ms += lv_tick_elaps(s_watch_from);
    s_watch_on = !s_watch_on;
    s_watch_from = lv_tick_get();
    phone_set_keys(s_watch_on ? "Dừng" : s_watch_ms ? "Chạy tiếp" : "Bắt đầu", toggle_watch);
    show_watch(nullptr);
}
void on_watch_reset(lv_event_t*) {
    s_watch_ms = 0;
    s_watch_from = lv_tick_get();
    if (!s_watch_on) phone_set_keys("Bắt đầu", toggle_watch);
    show_watch(nullptr);
}
void watch_open(lv_obj_t* page) {
    s_watch_text = phone_label(page, &clock_font_112, WHITE, "00:00");
    lv_obj_align(s_watch_text, LV_ALIGN_TOP_MID, -24, 96);
    s_watch_tenths = phone_label(page, &lv_font_montserrat_48, 0x67E8F9, ".0");
    lv_obj_align(s_watch_tenths, LV_ALIGN_TOP_RIGHT, -22, 126);
    button(page, 160, 262, 160, 64, PANEL, &g_phone_font, "Đặt lại", on_watch_reset);
    s_watch_timer = lv_timer_create(show_watch, 100, nullptr);
    phone_set_keys(s_watch_on ? "Dừng" : s_watch_ms ? "Chạy tiếp" : "Bắt đầu", toggle_watch);
    show_watch(nullptr);
}
void watch_close() { lv_timer_del(s_watch_timer); }

// ---- Snake ----
constexpr lv_coord_t CELL = 19;
constexpr uint32_t LCD = 0x9DB38B;
constexpr uint32_t INK = 0x1F2A17;
phone::Snake* s_snake = nullptr;
lv_obj_t* s_board = nullptr;
lv_obj_t* s_snake_text = nullptr;
lv_obj_t* s_snake_big = nullptr;
lv_timer_t* s_snake_timer = nullptr;
bool s_snake_on = false, s_snake_dead = false;

void snake_key();
void show_score() {
    char text[64];
    std::snprintf(text, sizeof(text), "Điểm: %d      Cao nhất: %d", s_snake->score(), ui_lcd_get_snake_best());
    ui_set_text(s_snake_text, text);
}
void beep(uint16_t tone, uint32_t ms) {
    if (!board_audio_is_playing()) board_audio_play_tone(tone, ms);
}
void snake_step(lv_timer_t* timer) {
    if (!s_snake_on || !phone_is_visible() || ui_lcd_is_covered()) return;
    const int before = s_snake->score();
    const bool alive = s_snake->step();
    if (s_snake->score() != before) {
        beep(1320, 40);
        if (s_snake->score() > ui_lcd_get_snake_best()) ui_lcd_save_snake_best(static_cast<uint16_t>(s_snake->score()));
        show_score();
        lv_timer_set_period(timer, s_snake->delay_ms());
    }
    if (!alive) {
        beep(220, 300);
        s_snake_on = false;
        s_snake_dead = true;
        ui_set_text(s_snake_big, "Hết lượt!");
        phone_set_keys("Chơi lại", snake_key);
    }
    lv_obj_invalidate(s_board);
}
void snake_key() {  // start, pause, go on, again
    if (s_snake_dead) {
        *s_snake = phone::Snake(lv_tick_get());
        s_snake_dead = false;
        lv_timer_set_period(s_snake_timer, s_snake->delay_ms());
        show_score();
    }
    s_snake_on = !s_snake_on;
    ui_set_text(s_snake_big, s_snake_on ? "" : "Tạm dừng");
    phone_set_keys(s_snake_on ? "Tạm dừng" : "Chơi tiếp", snake_key);
    lv_obj_invalidate(s_board);
}
void draw_board(lv_event_t* e) {
    lv_area_t area;
    lv_obj_get_coords(s_board, &area);
    lv_draw_ctx_t* ctx = lv_event_get_draw_ctx(e);
    const auto cell = [&](int at, lv_coord_t inset, lv_coord_t radius) {
        fill(ctx, area.x1 + at % phone::Snake::W * CELL + inset, area.y1 + at / phone::Snake::W * CELL + inset, CELL - 2 * inset,
             CELL - 2 * inset, INK, radius);
    };
    for (int i = 0; i < s_snake->length(); ++i) cell(s_snake->at(i), 1, i == s_snake->length() - 1 ? 6 : 2);
    cell(s_snake->food(), 4, 6);
}
void on_board(lv_event_t* e) {
    using phone::Snake;
    lv_indev_t* indev = lv_indev_get_act();
    if (!indev) return;
    if (lv_event_get_code(e) == LV_EVENT_GESTURE) {
        const lv_dir_t dir = lv_indev_get_gesture_dir(indev);
        s_snake->turn(dir == LV_DIR_TOP ? Snake::Up : dir == LV_DIR_BOTTOM ? Snake::Down : dir == LV_DIR_LEFT ? Snake::Left : Snake::Right);
    } else {  // a tap: towards that side, like the keys 2 4 6 8
        lv_point_t p;
        lv_indev_get_point(indev, &p);
        lv_area_t area;
        lv_obj_get_coords(s_board, &area);
        const int dx = (p.x - (area.x1 + area.x2) / 2) * Snake::H, dy = (p.y - (area.y1 + area.y2) / 2) * Snake::W;
        s_snake->turn(LV_ABS(dx) > LV_ABS(dy) ? (dx > 0 ? Snake::Right : Snake::Left) : (dy > 0 ? Snake::Down : Snake::Up));
    }
}
void snake_open(lv_obj_t* page) {
    s_snake = new phone::Snake(lv_tick_get());
    s_snake_dead = s_snake_on = false;
    s_snake_text = phone_label(page, &vn_font_16, WHITE, "");
    lv_obj_align(s_snake_text, LV_ALIGN_TOP_MID, 0, 10);
    lv_obj_t* frame = box(page, 6, 40, phone::Snake::W * CELL + 12, phone::Snake::H * CELL + 12, LCD, 0);
    lv_obj_set_style_border_width(frame, 3, 0);
    lv_obj_set_style_border_color(frame, lv_color_hex(INK), 0);
    s_board = lv_obj_create(frame);
    lv_obj_remove_style_all(s_board);
    lv_obj_set_size(s_board, phone::Snake::W * CELL, phone::Snake::H * CELL);
    lv_obj_center(s_board);
    lv_obj_clear_flag(s_board, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s_board, draw_board, LV_EVENT_DRAW_MAIN, nullptr);
    lv_obj_add_event_cb(s_board, on_board, LV_EVENT_GESTURE, nullptr);
    lv_obj_add_event_cb(s_board, on_board, LV_EVENT_SHORT_CLICKED, nullptr);
    s_snake_big = phone_label(s_board, &g_phone_font, INK, "Vuốt hoặc chạm để rẽ");
    lv_obj_align(s_snake_big, LV_ALIGN_CENTER, 0, -60);
    s_snake_timer = lv_timer_create(snake_step, s_snake->delay_ms(), nullptr);
    show_score();
    phone_set_keys("Bắt đầu", snake_key);
}
void snake_close() {
    lv_timer_del(s_snake_timer);
    lv_obj_remove_event_cb(s_board, draw_board);
    delete s_snake;
    s_snake = nullptr;
}

// ---- News ----
lv_obj_t* s_news_text = nullptr;

void ask_news() {
    ui_set_text(s_news_text, "Đang lấy tin...");
    assist_ask("lab.get_news", "{}");
}
void news_open(lv_obj_t* page) {
    lv_obj_t* paper = box(page, 12, 6, 456, PHONE_PAGE_H - 12, 0x1A1A1A, 0);
    lv_obj_add_flag(paper, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(paper, LV_DIR_VER);
    lv_obj_set_style_pad_all(paper, 16, 0);
    s_news_text = phone_label(paper, &vn_font_16, WHITE, "");
    lv_obj_set_width(s_news_text, 424);
    lv_obj_set_style_text_line_space(s_news_text, 6, 0);
    phone_set_keys("Tải lại", ask_news);
    ask_news();
}
void news_tick(const AssistView*) {
    std::string text;
    bool ok = false;
    if (!assist_answer(&text, &ok)) return;
    for (int i = 2; i < 10; ++i) {  // each on its own line
        const std::string number = " " + std::to_string(i) + ": ";
        const size_t at = text.find(number);
        if (at != std::string::npos) text.replace(at, 1, "\n\n");
    }
    ui_set_text(s_news_text, text.c_str());
}

// ---- Settings ----
void on_drawer(lv_event_t*) { ui_lcd_open_drawer(); }
void on_leave(lv_event_t*) { ui_lcd_request_phone_mode(false); }
void settings_open(lv_obj_t* page) {
    button(page, 30, 40, 420, 84, BLUE, &g_phone_font, "Âm lượng, độ sáng", on_drawer);
    button(page, 30, 144, 420, 84, PANEL, &g_phone_font, "Tắt chế độ điện thoại", on_leave);
    lv_obj_t* text = note(page, 252, 66);
    ui_set_text(text, "Bật lại: vuốt lên từ dưới màn hình, chạm \"Điện thoại\".");
    ui_set_text_color(text, GREY);
}

void go_clock() { ui_lcd_phone_go(PhoneLink::Clock); }
void go_eyes() { ui_lcd_phone_go(PhoneLink::Eyes); }

}  // namespace

const PhoneApp PHONE_APPS[PHONE_APPS_N] = {
    {"Gọi cửa", GREEN, LV_SYMBOL_CALL, nullptr, nullptr, call_open, call_close, call_tick, true},
    {"Cửa lab", GREEN, LV_SYMBOL_HOME, nullptr, go_door, nullptr, nullptr, nullptr, false},
    {"Trợ lý", GREEN, LV_SYMBOL_EYE_OPEN, nullptr, go_eyes, nullptr, nullptr, nullptr, false},
    {"Đèn", LAMP, nullptr, draw_lamp, nullptr, lamp_open, nullptr, lamp_tick, false},
    {"Báo thức", BLUE, LV_SYMBOL_BELL, nullptr, nullptr, alarm_open, alarm_close, alarm_tick, true},
    {"Tin tức", BLUE, LV_SYMBOL_LIST, nullptr, nullptr, news_open, nullptr, news_tick, false},
    {"YouTube", MUSIC, LV_SYMBOL_PLAY, nullptr, music_go, music_open, nullptr, music_tick, false},
    {"Đồng hồ", 0xE4611B, nullptr, nullptr, go_clock, nullptr, nullptr, nullptr, false},
    {"Máy tính", CALC, nullptr, draw_calculator, nullptr, calc_open, nullptr, nullptr, true},
    {"Bấm giờ", 0x2A7DBF, nullptr, draw_stopwatch, nullptr, watch_open, watch_close, nullptr, true},
    {"Rắn", 0x1F3FA0, nullptr, draw_snake, nullptr, snake_open, snake_close, nullptr, true},
    {"Cài đặt", 0x3949AB, LV_SYMBOL_SETTINGS, nullptr, nullptr, settings_open, nullptr, nullptr, false},
};
