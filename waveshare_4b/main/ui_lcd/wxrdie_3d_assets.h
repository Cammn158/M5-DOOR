#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "esp_heap_caps.h"
#include "lvgl.h"

namespace wxrdie3d {

struct Assets {
    bool ready = false;
    lv_img_dsc_t hair = {};
    lv_img_dsc_t nose_norm = {};
    lv_img_dsc_t nose_devil = {};
    lv_img_dsc_t sclera = {};
    lv_img_dsc_t iris_emerald = {};
    lv_img_dsc_t iris_ruby = {};
    lv_img_dsc_t heart = {};
    lv_img_dsc_t dollar = {};
    lv_img_dsc_t pacifier = {};
};

inline float clamp01(float v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

inline float smoothstep(float e0, float e1, float x) {
    float t = clamp01((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

// Ordered 2x2 Bayer dither (-1.5 .. +1.5) eliminates RGB565 banding on smooth 3D spheres
inline void write_rgb565_dithered(uint8_t* dst, int x, int y, float r, float g, float b) {
    static constexpr float kBayer[4] = {-1.5f, 0.5f, 1.0f, -0.5f};
    float d = kBayer[((y & 1) << 1) | (x & 1)];
    uint8_t ri = static_cast<uint8_t>(std::clamp(static_cast<int>(r + d * 1.4f + 0.5f), 0, 255));
    uint8_t gi = static_cast<uint8_t>(std::clamp(static_cast<int>(g + d * 0.8f + 0.5f), 0, 255));
    uint8_t bi = static_cast<uint8_t>(std::clamp(static_cast<int>(b + d * 1.4f + 0.5f), 0, 255));
    lv_color_t c = lv_color_make(ri, gi, bi);
    std::memcpy(dst, &c, sizeof(lv_color_t));
}

inline void write_rgba5658_dithered(uint8_t* dst, int x, int y, float r, float g, float b, float a) {
    write_rgb565_dithered(dst, x, y, r, g, b);
    dst[2] = static_cast<uint8_t>(std::clamp(static_cast<int>(a + 0.5f), 0, 255));
}

inline uint8_t* alloc_psram_img(lv_img_dsc_t& dsc, int w, int h, bool has_alpha) {
    const size_t px_bytes = has_alpha ? LV_IMG_PX_SIZE_ALPHA_BYTE : sizeof(lv_color_t);
    const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h) * px_bytes;
    uint8_t* buf = static_cast<uint8_t*>(
        heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) return nullptr;
    dsc = {};
    dsc.header.always_zero = 0;
    dsc.header.w = static_cast<uint32_t>(w);
    dsc.header.h = static_cast<uint32_t>(h);
    dsc.header.cf = has_alpha ? LV_IMG_CF_TRUE_COLOR_ALPHA : LV_IMG_CF_TRUE_COLOR;
    dsc.data_size = static_cast<uint32_t>(total);
    dsc.data = buf;
    return buf;
}

// Rounded box Signed Distance Field (center at 0,0, half-extents bx, by)
inline float sd_round_box(float px, float py, float bx, float by, float r) {
    float qx = std::fabs(px) - bx + r;
    float qy = std::fabs(py) - by + r;
    float out_d = std::hypotf(std::max(qx, 0.0f), std::max(qy, 0.0f));
    float in_d = std::min(std::max(qx, qy), 0.0f);
    return out_d + in_d - r;
}

// Asymmetric Arch / D-shape eye socket SDF (rounder dome on top, fuller cheek-supported bottom)
inline float sd_arch_socket(float px, float py, float hw, float hh) {
    float r = (py < 0.0f) ? std::min(hw, hh) * 0.96f : std::min(hw, hh) * 0.54f;
    float qx = std::fabs(px) - (hw - r);
    float qy = std::fabs(py) - (hh - r);
    return std::hypotf(std::max(qx, 0.0f), std::max(qy, 0.0f)) +
           std::min(std::max(qx, qy), 0.0f) - r;
}

// 1. Bake 64x52 Raytraced 3D Button Nose + Soft Cast Shadow (zero full-screen PSRAM bandwidth!)
inline bool bake_nose(lv_img_dsc_t& dsc, bool devil_mode) {
    constexpr int W = 64, H = 52;
    uint8_t* buf = alloc_psram_img(dsc, W, H, true);
    if (!buf) return false;

    const float cx = W * 0.5f, cy = 22.0f;
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            float dx = static_cast<float>(x) - cx;
            float dy = static_cast<float>(y) - cy;
            float ndx = dx / 22.0f;
            float ndy = dy / 15.0f;
            float nr2 = ndx * ndx + ndy * ndy;

            if (nr2 < 1.0f) {
                float nnz = std::sqrt(1.0f - nr2);
                float ndiff = std::max(0.0f, -ndx * 0.30f - ndy * 0.46f + nnz * 0.83f);
                float nh = std::max(0.0f, -ndx * 0.25f - ndy * 0.42f + nnz * 0.87f);
                float nspec = std::pow(nh, 18.0f) * 0.65f;
                float edge = clamp01((1.0f - nr2) * 5.0f);
                float R = (devil_mode ? 236.0f : 252.0f) * (0.86f + 0.16f * ndiff) + 255.0f * nspec;
                float G = (devil_mode ? 78.0f : 190.0f) * (0.82f + 0.22f * ndiff) + 255.0f * nspec;
                float B = (devil_mode ? 68.0f : 158.0f) * (0.80f + 0.24f * ndiff) + 255.0f * nspec;
                write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, R, G, B, edge * 255.0f);
            } else {
                // Soft warm cast shadow directly underneath the 3D nose
                float sdx = dx / 22.0f;
                float sdy = (static_cast<float>(y) - 35.0f) / 10.0f;
                float sh = std::exp(-(sdx * sdx + sdy * sdy)) * 68.0f;
                if (sh > 2.0f) {
                    write_rgba5658_dithered(buf + (y * W + x) * 3, x, y,
                                            devil_mode ? 130.0f : 168.0f,
                                            devil_mode ? 22.0f : 96.0f,
                                            devil_mode ? 20.0f : 68.0f, sh);
                } else {
                    write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, 0, 0, 0, 0);
                }
            }
        }
    }
    return true;
}

// 2. Bake 480x96 Cylindrical 3D Glossy Vinyl Dreadlocks + Soft Cast Shadow
inline bool bake_hair(lv_img_dsc_t& dsc) {
    constexpr int W = 480, H = 96;
    uint8_t* buf = alloc_psram_img(dsc, W, H, true);
    if (!buf) return false;

    struct Lock {
        float cx, cy, hw, hh, cos_a, sin_a;
    };
    const Lock locks[4] = {
        {24.0f,  48.0f, 34.0f, 46.0f, std::cos(-0.18f), std::sin(-0.18f)},
        {138.0f, 36.0f, 74.0f, 30.0f, std::cos(0.21f),  std::sin(0.21f)},
        {342.0f, 36.0f, 74.0f, 30.0f, std::cos(-0.21f), std::sin(-0.21f)},
        {456.0f, 48.0f, 34.0f, 46.0f, std::cos(0.18f),  std::sin(0.18f)},
    };

    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            float fx = static_cast<float>(x);
            float fy = static_cast<float>(y);

            // Top bezel crown bar
            float min_d = fy - 34.0f;
            float tube_v = (fy - 17.0f) / 17.0f;

            // Evaluate 4 dreadlock capsules + soft shadow offset
            float sh_d = (fy - 7.0f) - 34.0f;
            for (const auto& l : locks) {
                float dx = fx - l.cx;
                float dy = fy - l.cy;
                float rx = dx * l.cos_a - dy * l.sin_a;
                float ry = dx * l.sin_a + dy * l.cos_a;
                float d = sd_round_box(rx, ry, l.hw, l.hh, 26.0f);
                if (d < min_d) {
                    min_d = d;
                    tube_v = ry / l.hh;
                }
                float sdy = (fy - 8.0f) - l.cy;
                float srx = dx * l.cos_a - sdy * l.sin_a;
                float sry = dx * l.sin_a + sdy * l.cos_a;
                sh_d = std::min(sh_d, sd_round_box(srx, sry, l.hw, l.hh, 26.0f));
            }

            float R = 20.0f, G = 20.0f, B = 24.0f, A = 0.0f;
            if (min_d < 1.0f) {
                float cov = smoothstep(1.0f, -1.0f, min_d);
                // Cylindrical vinyl sheen band near top-middle of each dreadlock
                float sheen = std::exp(-((tube_v + 0.32f) * (tube_v + 0.32f)) / 0.085f);
                float rim = clamp01(-min_d / 10.0f);
                R = 18.0f + sheen * 54.0f * rim;
                G = 19.0f + sheen * 55.0f * rim;
                B = 23.0f + sheen * 64.0f * rim;
                A = cov * 255.0f;
            } else if (sh_d < 10.0f) {
                // Soft warm cast shadow onto forehead
                float sa = smoothstep(10.0f, -2.0f, sh_d) * 72.0f;
                R = 72.0f;
                G = 34.0f;
                B = 20.0f;
                A = sa;
            }

            write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, R, G, B, A);
        }
    }
    return true;
}

// 3. Bake 144x152 3D Porcelain Eyeball Dome (Arch D-Shape socket, pearl-blue spherical shading)
inline bool bake_sclera(lv_img_dsc_t& dsc) {
    constexpr int W = 144, H = 152;
    uint8_t* buf = alloc_psram_img(dsc, W, H, true);
    if (!buf) return false;

    const float cx = W * 0.5f, cy = H * 0.5f;
    const float hw = W * 0.5f - 2.0f, hh = H * 0.5f - 2.0f;

    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            float px = static_cast<float>(x) - cx;
            float py = static_cast<float>(y) - cy;
            float d = sd_arch_socket(px, py, hw, hh);
            if (d > 1.2f) {
                write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, 0, 0, 0, 0);
                continue;
            }
            float alpha = smoothstep(1.2f, -0.8f, d) * 255.0f;

            // 3D Porcelain sphere lighting: bright pure white center, translucent ice-pearl rim
            float sx = (px + 10.0f) / hw;
            float sy = (py + 8.0f) / hh;
            float sr = clamp01(std::hypotf(sx, sy));
            float rim_t = sr * sr;

            float R = 255.0f * (1.0f - rim_t) + 206.0f * rim_t;
            float G = 255.0f * (1.0f - rim_t) + 226.0f * rim_t;
            float B = 255.0f * (1.0f - rim_t) + 246.0f * rim_t;

            // Subtle upper eyelid cast shadow across top of eyeball
            float top_sh = clamp01((-(py) - hh * 0.52f) / (hh * 0.48f)) * 0.18f;
            R *= (1.0f - top_sh * 0.7f);
            G *= (1.0f - top_sh * 0.6f);
            B *= (1.0f - top_sh * 0.4f);

            // Crisp warm-cocoa socket outline (3.2px)
            if (d > -3.4f) {
                float bt = smoothstep(-3.4f, -1.2f, d);
                R = R * (1.0f - bt) + 84.0f * bt;
                G = G * (1.0f - bt) + 48.0f * bt;
                B = B * (1.0f - bt) + 34.0f * bt;
            }

            write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, R, G, B, alpha);
        }
    }
    return true;
}

// 4. Bake 98x98 Translucent Caustic Glass Iris (Emerald Crystal or Fiery Ruby-Amber)
inline bool bake_iris(lv_img_dsc_t& dsc, bool ruby_mode) {
    constexpr int W = 98, H = 98;
    uint8_t* buf = alloc_psram_img(dsc, W, H, true);
    if (!buf) return false;

    const float cx = W * 0.5f, cy = H * 0.5f;
    const float R_max = 47.0f;

    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            float dx = static_cast<float>(x) - cx;
            float dy = static_cast<float>(y) - cy;
            float r = std::hypotf(dx, dy);
            if (r > R_max + 1.0f) {
                write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, 0, 0, 0, 0);
                continue;
            }
            float alpha = smoothstep(R_max + 1.0f, R_max - 1.2f, r) * 255.0f;
            float rn = r / R_max;
            float yn = dy / R_max;  // -1 top .. +1 bottom

            // Caustic light pooling in lower iris + subtle radial fibers
            float angle = std::atan2(dy, dx);
            float fibers = 0.5f + 0.5f * std::sin(angle * 22.0f);
            float caustic = clamp01((yn + 0.55f) * 0.72f) + fibers * 0.08f;

            float R, G, B;
            if (ruby_mode) {
                R = 140.0f + caustic * 115.0f;
                G = 22.0f + caustic * 165.0f;
                B = 24.0f + caustic * 85.0f;
            } else {
                // Deep emerald top -> luminous crystal mint & acid-lime bottom!
                R = 8.0f + caustic * 172.0f;
                G = 98.0f + caustic * 152.0f;
                B = 68.0f + caustic * 96.0f;
            }

            // Bright inner caustic crescent ring around r = 0.72..0.82 in lower half
            if (yn > 0.0f && rn > 0.64f && rn < 0.84f) {
                float cr = (1.0f - std::fabs(rn - 0.74f) / 0.10f) * yn * 0.55f;
                R = R * (1.0f - cr) + (ruby_mode ? 255.0f : 236.0f) * cr;
                G = G * (1.0f - cr) + (ruby_mode ? 244.0f : 253.0f) * cr;
                B = B * (1.0f - cr) + (ruby_mode ? 150.0f : 195.0f) * cr;
            }

            // Dark jewel limbal ring on outer edge (rn > 0.86)
            if (rn > 0.85f) {
                float lt = smoothstep(0.85f, 0.98f, rn) * 0.72f;
                R = R * (1.0f - lt) + (ruby_mode ? 96.0f : 6.0f) * lt;
                G = G * (1.0f - lt) + (ruby_mode ? 16.0f : 68.0f) * lt;
                B = B * (1.0f - lt) + (ruby_mode ? 18.0f : 48.0f) * lt;
            }

            // Deep velvet pupil (rn < 0.48) with soft refractive rim
            if (rn < 0.51f) {
                float pt = smoothstep(0.51f, 0.44f, rn);
                R = R * (1.0f - pt) + 10.0f * pt;
                G = G * (1.0f - pt) + 14.0f * pt;
                B = B * (1.0f - pt) + 12.0f * pt;
            }

            // Primary curved studio window specular highlight (top-left)
            float hx1 = (dx + 15.5f) * 0.88f - (dy + 15.5f) * 0.47f;
            float hy1 = (dx + 15.5f) * 0.47f + (dy + 15.5f) * 0.88f;
            float h1 = (hx1 * hx1) / (12.5f * 12.5f) + (hy1 * hy1) / (8.5f * 8.5f);
            if (h1 < 1.2f) {
                float sp = smoothstep(1.2f, 0.65f, h1) * 0.96f;
                R = R * (1.0f - sp) + 255.0f * sp;
                G = G * (1.0f - sp) + 255.0f * sp;
                B = B * (1.0f - sp) + 255.0f * sp;
            }

            // Secondary lower-right glass bounce catchlight
            float h2 = std::hypotf(dx - 14.5f, dy - 14.5f);
            if (h2 < 6.2f) {
                float sp2 = smoothstep(6.2f, 3.6f, h2) * 0.82f;
                R = R * (1.0f - sp2) + 255.0f * sp2;
                G = G * (1.0f - sp2) + 255.0f * sp2;
                B = B * (1.0f - sp2) + 255.0f * sp2;
            }

            write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, R, G, B, alpha);
        }
    }
    return true;
}

// 5. Bake 124x116 3D Glossy Jelly Heart (IMG_3332)
inline bool bake_heart(lv_img_dsc_t& dsc) {
    constexpr int W = 124, H = 116;
    uint8_t* buf = alloc_psram_img(dsc, W, H, true);
    if (!buf) return false;

    auto heart_sdf = [](float px, float py) {
        // Classic 2D exact heart SDF (px in [-1..1], py up)
        px = std::fabs(px);
        if (py + px > 1.0f) {
            return std::hypotf(px - 0.25f, py - 0.75f) - 0.35355339f;
        }
        float d1 = (px) * (px) + (py - 1.0f) * (py - 1.0f);
        float t = 0.5f * std::max(px + py, 0.0f);
        float d2 = (px - t) * (px - t) + (py - t) * (py - t);
        float d = std::sqrt(std::min(d1, d2));
        return (px - py < 0.0f) ? -d : d;
    };

    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            float nx = (static_cast<float>(x) - W * 0.5f) / 52.0f;
            float ny = (H * 0.66f - static_cast<float>(y)) / 52.0f;
            float d = heart_sdf(nx, ny);
            float sh_d = heart_sdf(nx - 0.03f, ny + 0.11f);

            if (d < 0.025f) {
                float cov = smoothstep(0.025f, -0.025f, d);
                float depth = clamp01(-d * 3.1f);
                float nz = std::sqrt(clamp01(2.0f * depth - depth * depth));
                // Translucent strawberry jelly glow in lower belly + specular on lobes
                float sss = clamp01((0.55f - ny) * 0.85f) * nz;
                float R = 195.0f + 60.0f * nz;
                float G = 18.0f + 72.0f * nz + 68.0f * sss;
                float B = 58.0f + 64.0f * nz + 62.0f * sss;

                // Glossy top-left lobe specular
                float sp1 = std::exp(-(((nx + 0.28f) * 4.5f) * ((nx + 0.28f) * 4.5f) +
                                       ((ny - 0.62f) * 6.5f) * ((ny - 0.62f) * 6.5f)));
                float sp2 = std::exp(-(((nx - 0.28f) * 5.8f) * ((nx - 0.28f) * 5.8f) +
                                       ((ny - 0.64f) * 8.0f) * ((ny - 0.64f) * 8.0f))) * 0.65f;
                float sp = clamp01(sp1 + sp2);
                R = R * (1.0f - sp) + 255.0f * sp;
                G = G * (1.0f - sp) + 255.0f * sp;
                B = B * (1.0f - sp) + 255.0f * sp;

                write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, R, G, B, cov * 255.0f);
            } else if (sh_d < 0.08f) {
                float sa = smoothstep(0.08f, -0.04f, sh_d) * 76.0f;
                write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, 165, 28, 68, sa);
            } else {
                write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, 0, 0, 0, 0);
            }
        }
    }
    return true;
}

// 6. Bake 104x128 3D Glossy Emerald '$' Prop (IMG_3344)
inline bool bake_dollar(lv_img_dsc_t& dsc) {
    constexpr int W = 104, H = 128;
    uint8_t* buf = alloc_psram_img(dsc, W, H, true);
    if (!buf) return false;

    auto dollar_sdf = [](float x, float y) {
        // Balloon 3D '$' composed of vertical spine + top & bottom S-loop arcs
        float d_bar = sd_round_box(x, y, 6.5f, 52.0f, 6.0f);
        // Top loop centered at (0, -18), rx=23, ry=16 (open on right-bottom)
        float ty = (y + 19.0f) * 1.25f;
        float r_top = std::fabs(std::hypotf(x, ty) - 23.0f) - 8.2f;
        if (x > 6.0f && y > -16.0f) r_top = std::hypotf(x - 18.0f, ty - 6.0f) - 8.2f;
        // Bottom loop centered at (0, +19), open on left-top
        float by = (y - 19.0f) * 1.25f;
        float r_bot = std::fabs(std::hypotf(x, by) - 23.0f) - 8.2f;
        if (x < -6.0f && y < 16.0f) r_bot = std::hypotf(x + 18.0f, by + 6.0f) - 8.2f;
        // Diagonal S connector bridge
        float cx = x * 0.55f + y * 0.83f;
        float cy = -x * 0.83f + y * 0.55f;
        float d_mid = sd_round_box(cx, cy, 8.0f, 24.0f, 7.5f);
        return std::min({d_bar, r_top, r_bot, d_mid});
    };

    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            float px = static_cast<float>(x) - W * 0.5f;
            float py = static_cast<float>(y) - H * 0.5f;
            float d = dollar_sdf(px, py);
            float sh = dollar_sdf(px - 2.5f, py - 5.5f);

            if (d < 1.2f) {
                float cov = smoothstep(1.2f, -1.0f, d);
                float h = clamp01(-d / 8.5f);
                float nz = std::sqrt(clamp01(2.0f * h - h * h));
                float vgrad = clamp01((60.0f - py) / 120.0f);
                float R = 10.0f + 95.0f * nz * vgrad;
                float G = 115.0f + 132.0f * nz;
                float B = 75.0f + 105.0f * nz;
                // Specular ridge along tube crest
                float ridge = std::pow(nz, 10.0f) * (0.45f + 0.55f * vgrad);
                R = R * (1.0f - ridge) + 245.0f * ridge;
                G = G * (1.0f - ridge) + 255.0f * ridge;
                B = B * (1.0f - ridge) + 225.0f * ridge;
                write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, R, G, B, cov * 255.0f);
            } else if (sh < 5.0f) {
                float sa = smoothstep(5.0f, -1.0f, sh) * 76.0f;
                write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, 8, 78, 52, sa);
            } else {
                write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, 0, 0, 0, 0);
            }
        }
    }
    return true;
}

// 7. Bake 168x116 3D Translucent Lime Pacifier Prop (IMG_3349)
inline bool bake_pacifier(lv_img_dsc_t& dsc) {
    constexpr int W = 168, H = 116;
    uint8_t* buf = alloc_psram_img(dsc, W, H, true);
    if (!buf) return false;

    const float cx = W * 0.5f, cy = 48.0f;

    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            float px = static_cast<float>(x) - cx;
            float py = static_cast<float>(y) - cy;

            // Center nipple bulb (ellipse rx=24, ry=19)
            float d_bulb = (std::hypotf(px / 24.0f, (py - 2.0f) / 19.0f) - 1.0f) * 20.0f;

            // Hanging dark-emerald ring (torus centered at (0, 28), R=25, tube=6.5)
            float d_ring = std::fabs(std::hypotf(px, py - 27.0f) - 25.0f) - 6.5f;
            if (py < 12.0f) d_ring = 99.0f;

            // Butterfly shield wings (2 tilted ellipses minus 2 vent holes)
            float lx = (px + 33.0f) * 0.98f - (py + 2.0f) * 0.18f;
            float ly = (px + 33.0f) * 0.18f + (py + 2.0f) * 0.98f;
            float rx = (px - 33.0f) * 0.98f + (py + 2.0f) * 0.18f;
            float ry = -(px - 33.0f) * 0.18f + (py + 2.0f) * 0.98f;
            float d_wing = std::min((std::hypotf(lx / 37.0f, ly / 29.0f) - 1.0f) * 30.0f,
                                    (std::hypotf(rx / 37.0f, ry / 29.0f) - 1.0f) * 30.0f);
            float d_hole = std::min(std::hypotf(px + 37.0f, py + 4.0f) - 8.0f,
                                    std::hypotf(px - 37.0f, py + 4.0f) - 8.0f);
            d_wing = std::max(d_wing, -d_hole);

            if (d_bulb < 1.0f) {
                float cov = smoothstep(1.0f, -1.0f, d_bulb);
                float nz = std::sqrt(clamp01(1.0f - ((px / 24.0f) * (px / 24.0f) + ((py - 2.0f) / 19.0f) * ((py - 2.0f) / 19.0f))));
                float sp = std::exp(-(((px + 7.0f) / 7.5f) * ((px + 7.0f) / 7.5f) + ((py + 5.0f) / 4.5f) * ((py + 5.0f) / 4.5f))) * 0.9f;
                float R = 115.0f + 95.0f * nz;
                float G = 180.0f + 68.0f * nz;
                float B = 24.0f + 72.0f * nz;
                R = R * (1.0f - sp) + 255.0f * sp;
                G = G * (1.0f - sp) + 255.0f * sp;
                B = B * (1.0f - sp) + 255.0f * sp;
                write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, R, G, B, cov * 255.0f);
            } else if (d_ring < 1.0f && py > 18.0f) {
                float cov = smoothstep(1.0f, -1.0f, d_ring);
                float tube = clamp01(1.0f - std::fabs(d_ring + 3.2f) / 3.8f);
                float R = 16.0f + 75.0f * tube;
                float G = 105.0f + 115.0f * tube;
                float B = 52.0f + 70.0f * tube;
                write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, R, G, B, cov * 255.0f);
            } else if (d_wing < 1.2f) {
                float cov = smoothstep(1.2f, -1.0f, d_wing);
                float vgrad = clamp01((32.0f - py) / 64.0f);
                float rim = smoothstep(-5.0f, -1.0f, d_wing) * 0.35f;
                float R = 148.0f + 78.0f * vgrad + 40.0f * rim;
                float G = 212.0f + 40.0f * vgrad + 30.0f * rim;
                float B = 48.0f + 95.0f * vgrad + 50.0f * rim;
                write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, R, G, B, cov * 242.0f);
            } else {
                // Soft drop shadow beneath shield & ring
                float sh = std::min(d_wing, d_ring);
                if (py > 0.0f && sh < 7.0f) {
                    float sa = smoothstep(7.0f, 0.0f, sh) * 62.0f;
                    write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, 120, 72, 42, sa);
                } else {
                    write_rgba5658_dithered(buf + (y * W + x) * 3, x, y, 0, 0, 0, 0);
                }
            }
        }
    }
    return true;
}

inline void ensure_baked(Assets& a) {
    if (a.ready) return;
    bool ok = bake_hair(a.hair) &&
              bake_nose(a.nose_norm, false) &&
              bake_nose(a.nose_devil, true) &&
              bake_sclera(a.sclera) &&
              bake_iris(a.iris_emerald, false) &&
              bake_iris(a.iris_ruby, true) &&
              bake_heart(a.heart) &&
              bake_dollar(a.dollar) &&
              bake_pacifier(a.pacifier);
    a.ready = ok;
}

}  // namespace wxrdie3d
