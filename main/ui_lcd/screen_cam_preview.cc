#include "screen_cam_preview.h"

#include <algorithm>
#include <cstring>

#include "esp32/rom/tjpgd.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "vn_font_16.h"

namespace {

constexpr const char* TAG = "cam_preview";
constexpr uint16_t DISP_W = 320;
constexpr uint16_t DISP_H = 240;
constexpr size_t JD_POOL_SIZE = 4096;

lv_obj_t* s_overlay = nullptr;
lv_obj_t* s_img = nullptr;
lv_obj_t* s_face_box = nullptr;
lv_obj_t* s_lbl_title = nullptr;
lv_obj_t* s_lbl_status = nullptr;

uint16_t* s_fb = nullptr;  // 320x240 RGB565 (byte-swapped for LV_COLOR_16_SWAP)
lv_img_dsc_t s_img_dsc = {};
uint8_t* s_jd_pool = nullptr;

struct JpgInputCtx {
    const uint8_t* data;
    size_t len;
    size_t pos;
    uint16_t src_w;
    uint16_t src_h;
    uint16_t dst_x0;
    uint16_t dst_y0;
    uint16_t dst_w;
    uint16_t dst_h;
};

inline uint16_t rgb888_to_rgb565_swapped(uint8_t r, uint8_t g, uint8_t b) {
    const uint16_t p = static_cast<uint16_t>(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
    return static_cast<uint16_t>((p >> 8) | (p << 8));
}

UINT tjpgd_input_cb(JDEC* jd, BYTE* buf, UINT nbyte) {
    auto* ctx = static_cast<JpgInputCtx*>(jd->device);
    if (!ctx || ctx->pos >= ctx->len) {
        return 0;
    }
    const size_t avail = ctx->len - ctx->pos;
    const size_t take = (nbyte < avail) ? nbyte : avail;
    if (buf != nullptr) {
        std::memcpy(buf, ctx->data + ctx->pos, take);
    }
    ctx->pos += take;
    return static_cast<UINT>(take);
}

UINT tjpgd_output_cb(JDEC* jd, void* bitmap, JRECT* rect) {
    if (!s_fb || !bitmap || !rect) {
        return 0;
    }
    const auto* ctx = static_cast<const JpgInputCtx*>(jd->device);
    const auto* src = static_cast<const uint8_t*>(bitmap);
    const uint16_t img_w = ctx->src_w;
    const uint16_t img_h = ctx->src_h;

    if (img_w == 160 && img_h == 120) {
        // Fast 2x integer upscale: 160x120 -> 320x240
        for (int y = rect->top; y <= rect->bottom; ++y) {
            if (y >= 120) break;
            uint16_t* row0 = s_fb + (static_cast<size_t>(y) * 2) * DISP_W;
            uint16_t* row1 = row0 + DISP_W;
            for (int x = rect->left; x <= rect->right; ++x) {
                const uint16_t p = rgb888_to_rgb565_swapped(src[0], src[1], src[2]);
                src += 3;
                if (x < 160) {
                    const size_t dx = static_cast<size_t>(x) * 2;
                    row0[dx] = p;
                    row0[dx + 1] = p;
                    row1[dx] = p;
                    row1[dx + 1] = p;
                }
            }
        }
        return 1;
    }

    if (img_w == DISP_W && img_h == DISP_H) {
        for (int y = rect->top; y <= rect->bottom; ++y) {
            if (y >= DISP_H) break;
            uint16_t* row = s_fb + static_cast<size_t>(y) * DISP_W;
            for (int x = rect->left; x <= rect->right; ++x) {
                const uint16_t p = rgb888_to_rgb565_swapped(src[0], src[1], src[2]);
                src += 3;
                if (x < DISP_W) {
                    row[x] = p;
                }
            }
        }
        return 1;
    }

    // Aspect-preserving nearest-neighbor fit into [dst_x0..dst_x0+dst_w, dst_y0..dst_y0+dst_h]
    if (img_w == 0 || img_h == 0) return 0;
    for (int y = rect->top; y <= rect->bottom; ++y) {
        const int dy0 = ctx->dst_y0 + (y * ctx->dst_h) / img_h;
        const int dy1 = std::min<int>(DISP_H, ctx->dst_y0 + ((y + 1) * ctx->dst_h) / img_h);
        for (int x = rect->left; x <= rect->right; ++x) {
            const uint16_t p = rgb888_to_rgb565_swapped(src[0], src[1], src[2]);
            src += 3;
            const int dx0 = ctx->dst_x0 + (x * ctx->dst_w) / img_w;
            const int dx1 = std::min<int>(DISP_W, ctx->dst_x0 + ((x + 1) * ctx->dst_w) / img_w);
            for (int dy = dy0; dy < dy1; ++dy) {
                uint16_t* row = s_fb + static_cast<size_t>(dy) * DISP_W;
                for (int dx = dx0; dx < dx1; ++dx) {
                    row[dx] = p;
                }
            }
        }
    }
    return 1;
}

void on_overlay_click(lv_event_t* e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
        screen_cam_preview_hide();
    }
}

bool ensure_buffers(void) {
    if (!s_fb) {
        s_fb = static_cast<uint16_t*>(
            heap_caps_calloc(DISP_W * DISP_H, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!s_fb) {
            s_fb = static_cast<uint16_t*>(std::calloc(DISP_W * DISP_H, sizeof(uint16_t)));
        }
        if (!s_fb) {
            ESP_LOGE(TAG, "Failed to allocate preview framebuffer");
            return false;
        }
    }
    if (!s_jd_pool) {
        s_jd_pool = static_cast<uint8_t*>(
            heap_caps_malloc(JD_POOL_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        if (!s_jd_pool) {
            s_jd_pool = static_cast<uint8_t*>(std::malloc(JD_POOL_SIZE));
        }
        if (!s_jd_pool) {
            ESP_LOGE(TAG, "Failed to allocate TJpgDec work pool");
            return false;
        }
    }
    return true;
}

void ensure_ui(lv_obj_t* parent) {
    if (s_overlay != nullptr || parent == nullptr) {
        return;
    }

    s_overlay = lv_obj_create(parent);
    lv_obj_set_pos(s_overlay, 0, 0);
    lv_obj_set_size(s_overlay, DISP_W, DISP_H);
    lv_obj_set_style_bg_color(s_overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_overlay, 0, 0);
    lv_obj_set_style_radius(s_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_overlay, 0, 0);
    lv_obj_set_style_text_font(s_overlay, &vn_font_16, 0);
    lv_obj_clear_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_overlay, on_overlay_click, LV_EVENT_CLICKED, nullptr);

    s_img = lv_img_create(s_overlay);
    lv_obj_set_pos(s_img, 0, 0);
    lv_obj_set_size(s_img, DISP_W, DISP_H);
    lv_obj_clear_flag(s_img, LV_OBJ_FLAG_CLICKABLE);
    if (s_fb) {
        s_img_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
        s_img_dsc.header.w = DISP_W;
        s_img_dsc.header.h = DISP_H;
        s_img_dsc.data_size = DISP_W * DISP_H * sizeof(uint16_t);
        s_img_dsc.data = reinterpret_cast<const uint8_t*>(s_fb);
        lv_img_set_src(s_img, &s_img_dsc);
    }

    s_face_box = lv_obj_create(s_overlay);
    lv_obj_set_style_bg_opa(s_face_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_face_box, 3, 0);
    lv_obj_set_style_border_color(s_face_box, lv_color_hex(0x22C55E), 0);
    lv_obj_set_style_radius(s_face_box, 6, 0);
    lv_obj_clear_flag(s_face_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_face_box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_face_box, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* top_bar = lv_obj_create(s_overlay);
    lv_obj_set_pos(top_bar, 0, 0);
    lv_obj_set_size(top_bar, DISP_W, 26);
    lv_obj_set_style_bg_color(top_bar, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(top_bar, LV_OPA_70, 0);
    lv_obj_set_style_border_width(top_bar, 0, 0);
    lv_obj_set_style_radius(top_bar, 0, 0);
    lv_obj_set_style_pad_hor(top_bar, 8, 0);
    lv_obj_set_style_pad_ver(top_bar, 2, 0);
    lv_obj_clear_flag(top_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(top_bar, LV_OBJ_FLAG_CLICKABLE);

    s_lbl_title = lv_label_create(top_bar);
    lv_obj_align(s_lbl_title, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_text_color(s_lbl_title, lv_color_hex(0x38BDF8), 0);
    lv_label_set_text(s_lbl_title, "CAMERA XEM THỬ");

    lv_obj_t* lbl_close = lv_label_create(top_bar);
    lv_obj_align(lbl_close, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_text_color(lbl_close, lv_color_hex(0xE2E8F0), 0);
    lv_label_set_text(lbl_close, LV_SYMBOL_CLOSE " Đóng");

    lv_obj_t* bot_bar = lv_obj_create(s_overlay);
    lv_obj_set_pos(bot_bar, 0, DISP_H - 26);
    lv_obj_set_size(bot_bar, DISP_W, 26);
    lv_obj_set_style_bg_color(bot_bar, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(bot_bar, LV_OPA_70, 0);
    lv_obj_set_style_border_width(bot_bar, 0, 0);
    lv_obj_set_style_radius(bot_bar, 0, 0);
    lv_obj_set_style_pad_hor(bot_bar, 8, 0);
    lv_obj_set_style_pad_ver(bot_bar, 2, 0);
    lv_obj_clear_flag(bot_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(bot_bar, LV_OBJ_FLAG_CLICKABLE);

    s_lbl_status = lv_label_create(bot_bar);
    lv_obj_align(s_lbl_status, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_text_color(s_lbl_status, lv_color_white(), 0);
    lv_label_set_text(s_lbl_status, "Đang chờ ảnh từ AtomS3R-Cam...");
}

}  // namespace

void screen_cam_preview_show(lv_obj_t* parent, const char* title, const char* status) {
    if (!parent || !ensure_buffers()) {
        return;
    }
    ensure_ui(parent);
    if (s_lbl_title && title && title[0]) {
        lv_label_set_text(s_lbl_title, title);
    }
    if (s_lbl_status && status && status[0]) {
        lv_label_set_text(s_lbl_status, status);
    }
    if (s_face_box) {
        lv_obj_add_flag(s_face_box, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_clear_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_overlay);
}

void screen_cam_preview_update(lv_obj_t* parent,
                               const uint8_t* jpg_data,
                               size_t jpg_len,
                               uint16_t width,
                               uint16_t height,
                               bool has_box,
                               uint8_t bx0,
                               uint8_t by0,
                               uint8_t bx1,
                               uint8_t by1,
                               const char* status) {
    if (!parent || !ensure_buffers()) {
        return;
    }
    ensure_ui(parent);

    uint16_t draw_x0 = 0;
    uint16_t draw_y0 = 0;
    uint16_t draw_w = DISP_W;
    uint16_t draw_h = DISP_H;
    static uint16_t s_last_w = 0;
    static uint16_t s_last_h = 0;

    if (jpg_data && jpg_len > 0) {
        JDEC jd{};
        JpgInputCtx ctx{jpg_data, jpg_len, 0, width, height, 0, 0, DISP_W, DISP_H};
        if (jd_prepare(&jd, tjpgd_input_cb, s_jd_pool, JD_POOL_SIZE, &ctx) == JDR_OK) {
            ctx.src_w = static_cast<uint16_t>(jd.width);
            ctx.src_h = static_cast<uint16_t>(jd.height);
            // Compute aspect-preserving target rectangle
            if (ctx.src_w > 0 && ctx.src_h > 0) {
                if (static_cast<uint32_t>(ctx.src_w) * DISP_H < static_cast<uint32_t>(ctx.src_h) * DISP_W) {
                    draw_h = DISP_H;
                    draw_w = static_cast<uint16_t>((static_cast<uint32_t>(ctx.src_w) * DISP_H) / ctx.src_h);
                    draw_x0 = static_cast<uint16_t>((DISP_W - draw_w) / 2);
                    draw_y0 = 0;
                } else {
                    draw_w = DISP_W;
                    draw_h = static_cast<uint16_t>((static_cast<uint32_t>(ctx.src_h) * DISP_W) / ctx.src_w);
                    draw_x0 = 0;
                    draw_y0 = static_cast<uint16_t>((DISP_H - draw_h) / 2);
                }
            }
            ctx.dst_x0 = draw_x0;
            ctx.dst_y0 = draw_y0;
            ctx.dst_w = draw_w;
            ctx.dst_h = draw_h;
            if (s_last_w != ctx.src_w || s_last_h != ctx.src_h) {
                std::memset(s_fb, 0, DISP_W * DISP_H * sizeof(uint16_t));
                s_last_w = ctx.src_w;
                s_last_h = ctx.src_h;
            }
            if (jd_decomp(&jd, tjpgd_output_cb, 0) == JDR_OK) {
                lv_obj_invalidate(s_img);
            }
        }
    }

    if (s_face_box) {
        if (has_box && bx1 > bx0 && by1 > by0) {
            const lv_coord_t x = static_cast<lv_coord_t>(draw_x0 + (static_cast<int>(bx0) * draw_w) / 255);
            const lv_coord_t y = static_cast<lv_coord_t>(draw_y0 + (static_cast<int>(by0) * draw_h) / 255);
            const lv_coord_t w = static_cast<lv_coord_t>(((static_cast<int>(bx1) - bx0) * draw_w) / 255);
            const lv_coord_t h = static_cast<lv_coord_t>(((static_cast<int>(by1) - by0) * draw_h) / 255);
            lv_obj_set_pos(s_face_box, x, y);
            lv_obj_set_size(s_face_box, std::max<lv_coord_t>(w, 8), std::max<lv_coord_t>(h, 8));
            lv_obj_clear_flag(s_face_box, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_face_box, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (s_lbl_status && status && status[0]) {
        lv_label_set_text(s_lbl_status, status);
    }

    lv_obj_clear_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_overlay);
}

void screen_cam_preview_hide(void) {
    if (s_overlay != nullptr) {
        lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
    }
}
