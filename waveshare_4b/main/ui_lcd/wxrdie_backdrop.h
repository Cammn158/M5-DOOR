#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "lvgl.h"
#include "wxrdie_3d_assets.h"

// Full-screen pictures behind the WXRDIE face: a chubby clay head lit from behind, one set per mood
// (after the THE WXRDIE artwork). They are symmetric, so only the left half is painted and stored; an
// LVGL image decoder mirrors it line by line.
#pragma GCC push_options
#pragma GCC optimize("O3")
namespace wxrdie3d {

enum class Backdrop : uint8_t {
    Normal = 0,  // green light in a dark room
    Stage,       // the green room without the head, behind the clock and the dashboard
    Sky,         // day sky and clouds
    Devil,       // red skin, ember light
    Love,        // pink light
    Sad,         // red theater curtain
    Night,       // stars
    Count,
};

constexpr int kBackdropSize = 480;
constexpr int kBackdropHalf = kBackdropSize / 2;
constexpr size_t kBackdropBytes = static_cast<size_t>(kBackdropHalf) * kBackdropSize * sizeof(lv_color_t);

// The top of the cheeks is drawn again over the eyes: the cheeks push into them and rise with a smile.
constexpr int kCheekX = 16, kCheekY = 226, kCheekW = 220, kCheekH = 84;
constexpr size_t kCheekBytes = static_cast<size_t>(kCheekW) * kCheekH * LV_IMG_PX_SIZE_ALPHA_BYTE;

struct Rgb {
    float r, g, b;
};

// The library versions take hundreds of cycles; these are exact to about 0.1 %, enough for 5-bit colors.
inline float bits_to_float(uint32_t i) {
    float f;
    std::memcpy(&f, &i, sizeof(f));
    return f;
}

inline float inv_sqrt(float x) {
    uint32_t i;
    std::memcpy(&i, &x, sizeof(i));
    float y = bits_to_float(0x5f3759dfU - (i >> 1));
    y *= 1.5f - 0.5f * x * y * y;
    return y * (1.5f - 0.5f * x * y * y);
}

inline float fast_sqrt(float x) { return x > 1e-12f ? x * inv_sqrt(x) : 0.0f; }
inline float length(float x, float y) { return fast_sqrt(x * x + y * y); }

inline float fast_exp(float x) {
    x *= 1.442695f;  // 2^x from here
    if (x < -24.0f) return 0.0f;
    int n = static_cast<int>(x);
    if (x < 0.0f) --n;
    const float t = x - static_cast<float>(n);
    return bits_to_float(static_cast<uint32_t>(n + 127) << 23) * (1.0f + t * (0.695556f + t * (0.226173f + t * 0.078024f)));
}

inline Rgb mix(Rgb a, Rgb b, float t) {
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}

inline Rgb add(Rgb a, Rgb b, float k) {
    return {a.r + b.r * k, a.g + b.g * k, a.b + b.b * k};
}

inline float gauss(float dx, float dy, float rx, float ry) {
    const float u = dx / rx, v = dy / ry, q = u * u + v * v;
    return q > 9.0f ? 0.0f : fast_exp(-q);
}

struct Palette {
    Rgb lit, shade, blush, rim;
};

inline Palette backdrop_palette(uint32_t cfg_hex, Backdrop kind) {
    if (kind == Backdrop::Devil) {
        return {{238.0f, 66.0f, 44.0f}, {104.0f, 12.0f, 12.0f}, {255.0f, 128.0f, 44.0f}, {255.0f, 150.0f, 60.0f}};
    }
    // Skin under full light: the configured background color, warmed towards clay.
    const Rgb cfg = {static_cast<float>((cfg_hex >> 16) & 0xFFU), static_cast<float>((cfg_hex >> 8) & 0xFFU),
                     static_cast<float>(cfg_hex & 0xFFU)};
    Palette p;
    p.lit = mix(cfg, {250.0f, 178.0f, 136.0f}, 0.62f);
    p.shade = {p.lit.r * 0.70f, p.lit.g * 0.47f, p.lit.b * 0.40f};
    p.blush = {250.0f, 98.0f, 98.0f};
    p.rim = {190.0f, 255.0f, 170.0f};
    if (kind == Backdrop::Love) p.rim = {255.0f, 170.0f, 200.0f};
    if (kind == Backdrop::Sad) p.rim = {255.0f, 150.0f, 120.0f};
    if (kind == Backdrop::Sky) p.rim = {225.0f, 244.0f, 255.0f};
    if (kind == Backdrop::Night) p.rim = {150.0f, 170.0f, 255.0f};
    return p;
}

inline Rgb room_color(Backdrop kind, float x, float y, float head_dist) {
    // Light right behind the head, gone 60 px away; dark next to the hair, which ends at y = 96.
    const float halo = (kind == Backdrop::Stage)
                           ? 0.0f
                           : fast_exp(-std::max(head_dist, 0.0f) / 24.0f) * smoothstep(90.0f, 190.0f, y);
    // Large bright arc rising from the bottom corners.
    const float arc = smoothstep(285.0f, 470.0f, length(x - 240.0f, y - 90.0f)) * smoothstep(150.0f, 420.0f, y);
    Rgb c = {5.0f, 7.0f, 7.0f};
    switch (kind) {
        case Backdrop::Devil:
            c = {14.0f, 3.0f, 3.0f};
            c = add(c, {190.0f, 34.0f, 6.0f}, arc);
            return add(c, {235.0f, 66.0f, 14.0f}, halo * 0.62f);
        case Backdrop::Love:
            c = {13.0f, 4.0f, 10.0f};
            c = add(c, {200.0f, 40.0f, 104.0f}, arc);
            return add(c, {240.0f, 96.0f, 150.0f}, halo * 0.55f);
        case Backdrop::Sad: {
            const float u = std::fabs(x - 240.0f);
            const float fold = 0.5f + 0.5f * std::sin(u * 0.17f + 1.1f * std::sin(u * 0.031f));
            const float light = (0.20f + 0.80f * fold * fold) * (0.30f + 0.70f * smoothstep(0.0f, 330.0f, y)) *
                                (1.0f - 0.65f * smoothstep(410.0f, 480.0f, y));
            c = {8.0f + 118.0f * light, 2.0f + 10.0f * light, 4.0f + 18.0f * light};
            return add(c, {150.0f, 40.0f, 40.0f}, halo * 0.22f);
        }
        case Backdrop::Sky: {
            c = mix({42.0f, 116.0f, 200.0f}, {104.0f, 178.0f, 236.0f}, smoothstep(60.0f, 330.0f, y));
            // Two banks of round clouds, the front one darker for the text on it
            struct Puff {
                float x, y, r;
            };
            static constexpr Puff kBack[] = {{-6.0f, 372.0f, 44.0f}, {52.0f, 398.0f, 40.0f}, {112.0f, 418.0f, 40.0f},
                                             {176.0f, 424.0f, 38.0f}, {236.0f, 420.0f, 40.0f}};
            float back = 1e3f;
            for (const Puff& p : kBack) back = std::min(back, length(x - p.x, y - p.y) - p.r);
            back = std::min(back, 384.0f - y);
            const float up = clamp01((y - 340.0f) / 60.0f);
            c = mix(c, mix({246.0f, 250.0f, 255.0f}, {48.0f, 100.0f, 168.0f}, up),
                    smoothstep(3.0f, -3.0f, back));
            return add(c, {60.0f, 40.0f, 20.0f}, halo * 0.5f);
        }
        case Backdrop::Night: {
            c = mix({7.0f, 8.0f, 26.0f}, {34.0f, 30.0f, 92.0f}, smoothstep(120.0f, 480.0f, y));
            // One star per cell of a 34 px grid, at a pseudo-random place and brightness
            const int gx = static_cast<int>(x / 34.0f), gy = static_cast<int>(y / 34.0f);
            uint32_t h = static_cast<uint32_t>(gx * 73856093) ^ static_cast<uint32_t>(gy * 19349663);
            h = (h ^ (h >> 13)) * 0x5bd1e995U;
            h ^= h >> 15;
            const float dx = x - (gx * 34.0f + 6.0f + static_cast<float>(h % 22U));
            const float dy = y - (gy * 34.0f + 6.0f + static_cast<float>((h >> 8) % 22U));
            const float power = 60.0f + static_cast<float>((h >> 16) % 190U);
            const float star = fast_exp(-(dx * dx + dy * dy) / ((h & 0x1000000U) ? 3.4f : 1.4f));
            c = add(c, {1.0f, 0.97f, 0.86f}, power * star);
            return add(c, {84.0f, 92.0f, 200.0f}, halo * 0.6f);
        }
        default:
            c = add(c, {26.0f, 158.0f, 66.0f}, arc);
            return add(c, {70.0f, 196.0f, 104.0f}, halo * 0.55f);
    }
}

struct Oval {
    float cx, cy, rx, ry;
    float ix = 1.0f / rx, iy = 1.0f / ry;
};
// The head is one smooth ball with full cheeks.
constexpr Oval kSkull = {240.0f, 200.0f, 190.0f, 192.0f};
constexpr Oval kJowl = {240.0f, 290.0f, 200.0f, 102.0f};
constexpr Oval kEar = {40.0f, 226.0f, 27.0f, 36.0f};
constexpr Oval kCheek = {130.0f, 322.0f, 112.0f, 88.0f};  // what covers the bottom of the left eye

struct Surface {
    float dx = 0.0f, dy = 0.0f;  // slope of the height
};

struct Dist {
    float d, gx, gy;  // distance to an outline and its direction
};

inline Dist oval(const Oval& l, float x, float y) {
    const float u = (x - l.cx) * l.ix, v = (y - l.cy) * l.iy;
    const float n = length(u, v), r = std::min(l.rx, l.ry), k = r / std::max(n, 0.01f);
    return {(n - 1.0f) * r, k * u * l.ix, k * v * l.iy};
}

inline float oval_dist(const Oval& l, float x, float y) {
    return (length((x - l.cx) * l.ix, (y - l.cy) * l.iy) - 1.0f) * std::min(l.rx, l.ry);
}

inline Dist head(float x, float y) {
    const Dist a = oval(kSkull, x, y), b = oval(kJowl, x, y);
    constexpr float k = 50.0f;
    const float h = clamp01(0.5f + 0.5f * (a.d - b.d) / k);
    return {a.d + (b.d - a.d) * h - k * h * (1.0f - h), a.gx + (b.gx - a.gx) * h, a.gy + (b.gy - a.gy) * h};
}

// Rounds a flat shape off towards its outline, like a balloon: d is the distance to the outline and
// gx, gy its direction; reach is how far in the rounding goes.
inline Surface inflate(float d, float gx, float gy, float reach) {
    const float t = 1.0f - clamp01(-d / reach);
    const float slope = t / fast_sqrt(std::max(1.0f - t * t, 0.03f));
    return {-gx * slope, -gy * slope};
}

inline Rgb shade_clay(const Palette& p, const Surface& s, float rim_gain) {
    const float inv = 1.0f / fast_sqrt(s.dx * s.dx + s.dy * s.dy + 1.0f);
    const float nx = -s.dx * inv, ny = -s.dy * inv, nz = inv;
    const float key = clamp01(0.16f + 0.84f * (-0.10f * std::fabs(nx) - 0.36f * ny + 0.93f * nz));
    Rgb c = mix(p.shade, p.lit, key * key * (3.0f - 2.0f * key));
    const float gloss = clamp01(-0.16f * nx - 0.46f * ny + 0.87f * nz);
    const float g2 = gloss * gloss, g4 = g2 * g2, g8 = g4 * g4;
    c = add(c, {30.0f, 28.0f, 24.0f}, g8 * g4 * g2);
    const float graze = clamp01(1.0f - nz);
    return add(c, p.rim, rim_gain * graze * graze * graze);
}

// A dreadlock: a tube of radius r along a curve from a over b to c.
struct Lock {
    float ax, ay, bx, by, cx, cy, r;
};
constexpr Lock kLockFront = {211.0f, 20.0f, 142.0f, 14.0f, 104.0f, 78.0f, 29.0f};
constexpr Lock kLockSide = {200.0f, 4.0f, 62.0f, 14.0f, 48.0f, 168.0f, 27.0f};
constexpr Lock kLockBack = {90.0f, 10.0f, 4.0f, 60.0f, 14.0f, 214.0f, 24.0f};

struct TubeHit {
    float d;       // distance to the surface
    float vx, vy;  // from the middle line, in radii
    float t;       // position along the lock
};

inline TubeHit lock_hit(const Lock& l, float x, float y) {
    constexpr int kSteps = 10;
    TubeHit best = {1e9f, 0.0f, 0.0f, 0.0f};
    float px = l.ax, py = l.ay;
    for (int i = 1; i <= kSteps; ++i) {
        const float t = static_cast<float>(i) / kSteps, u = 1.0f - t;
        const float qx = u * u * l.ax + 2.0f * u * t * l.bx + t * t * l.cx;
        const float qy = u * u * l.ay + 2.0f * u * t * l.by + t * t * l.cy;
        const float sx = qx - px, sy = qy - py;
        const float h = clamp01(((x - px) * sx + (y - py) * sy) / (sx * sx + sy * sy));
        const float vx = x - px - sx * h, vy = y - py - sy * h;
        const float d2 = vx * vx + vy * vy;
        if (d2 < best.d) best = {d2, vx / l.r, vy / l.r, (static_cast<float>(i - 1) + h) / kSteps};
        px = qx;
        py = qy;
    }
    best.d = fast_sqrt(best.d) - l.r;
    return best;
}

// Paints a lock over c, with a soft shadow around it.
inline void draw_lock(Rgb& c, const Lock& l, const Palette& p, float x, float y, float shadow) {
    if (shadow > 0.0f) {
        const float d = lock_hit(l, x - 2.0f, y - 7.0f).d;
        c = mix(c, {c.r * 0.52f, c.g * 0.36f, c.b * 0.30f}, shadow * smoothstep(13.0f, -4.0f, d));
    }
    const TubeHit h = lock_hit(l, x, y);
    if (h.d > 1.0f) return;
    const float nz = fast_sqrt(std::max(0.0f, 1.0f - h.vx * h.vx - h.vy * h.vy));
    const float key = clamp01(0.10f - 0.12f * h.vx - 0.40f * h.vy + 0.70f * nz);
    const float grain = 0.94f + 0.06f * std::sin(h.t * 95.0f + 5.0f * h.vx);  // soft rings of the felt
    Rgb hair = mix({17.0f, 16.0f, 18.0f}, {92.0f, 87.0f, 86.0f}, key * key * grain);
    const float graze = 1.0f - nz;
    hair = add(hair, p.rim, 0.13f * graze * graze * smoothstep(70.0f, 150.0f, y));
    c = mix(c, hair, smoothstep(1.0f, -1.0f, h.d));
}

// Color of the head at a point inside its outline.
inline Rgb head_color(const Palette& p, const Dist& hd, float x, float y) {
    Surface s = inflate(hd.d, hd.gx, hd.gy, 150.0f);
    // Soft fullness of the cheek
    const float bx = (x - 112.0f) / 66.0f, by = (y - 296.0f) / 50.0f;
    const float bump = 30.0f * fast_exp(-(bx * bx + by * by));
    s.dx -= 2.0f * bump * bx / 66.0f;
    s.dy -= 2.0f * bump * by / 50.0f;
    Rgb c = shade_clay(p, s, 0.30f * smoothstep(80.0f, 200.0f, y));
    c = mix(c, p.blush, 0.46f * gauss(x - 108.0f, y - 300.0f, 50.0f, 34.0f));
    c = add(c, {46.0f, 42.0f, 38.0f}, gauss(x - 100.0f, y - 262.0f, 26.0f, 11.0f));  // shine on the cheek
    c = mix(c, p.shade, 0.42f * gauss(x - 240.0f, y - 268.0f, 30.0f, 11.0f));  // under the nose
    c = mix(c, p.shade, 0.30f * gauss(x - 240.0f, y - 360.0f, 44.0f, 8.0f));   // the fold above the chin
    return c;
}

inline float bayer4(int x, int y) {
    static constexpr float kBayer4[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
    return (kBayer4[((y & 3) << 2) | (x & 3)] + 0.5f) / 16.0f - 0.5f;
}

inline lv_color_t to_px(int x, int y, const Rgb& c) {
    const float d = bayer4(x, y);
    return lv_color_make(static_cast<uint8_t>(std::clamp(c.r + d * 8.0f, 0.0f, 255.0f)),
                         static_cast<uint8_t>(std::clamp(c.g + d * 4.0f, 0.0f, 255.0f)),
                         static_cast<uint8_t>(std::clamp(c.b + d * 8.0f, 0.0f, 255.0f)));
}

// pause: called after every few rows. The LCD is fed from the same PSRAM, so rows are computed in
// internal memory and written in short bursts.
inline void bake_backdrop(lv_color_t* buf, Backdrop kind, uint32_t cfg_hex, void (*pause)()) {
    lv_color_t row[kBackdropHalf];
    bool near[kBackdropHalf / 8][3] = {};  // which locks can touch this 8x8 block, with their shadow
    const Palette p = backdrop_palette(cfg_hex, kind);
    for (int y = 0; y < kBackdropSize; ++y) {
        for (int b = 0; b < kBackdropHalf / 8 && (y & 7) == 0; ++b) {
            const float bx = static_cast<float>(b * 8 + 4), by = static_cast<float>(y + 4);
            near[b][0] = lock_hit(kLockBack, bx, by).d < 60.0f;  // the light behind the head reaches this far
            near[b][1] = lock_hit(kLockSide, bx, by).d < 28.0f;
            near[b][2] = lock_hit(kLockFront, bx, by).d < 28.0f;
        }
        for (int x = 0; x < kBackdropHalf; ++x) {
            const float fx = static_cast<float>(x) + 0.5f, fy = static_cast<float>(y) + 0.5f;
            Rgb c;
            if (kind == Backdrop::Stage) {
                c = room_color(kind, fx, fy, 0.0f);
            } else {
                const Dist hd = head(fx, fy);
                const float d_head = hd.d;
                const float d_ear = oval_dist(kEar, fx, fy);
                const float d = std::min({d_head, d_ear, near[x >> 3][0] ? lock_hit(kLockBack, fx, fy).d : 1e9f});
                c = (d > -1.0f) ? room_color(kind, fx, fy, d) : Rgb{0.0f, 0.0f, 0.0f};
                if (near[x >> 3][0]) draw_lock(c, kLockBack, p, fx, fy, 0.0f);
                if (const float d_skin = std::min(d_head, d_ear); d_skin < 1.0f) {
                    Rgb s;
                    if (d_head < 1.0f) {
                        s = head_color(p, hd, fx, fy);
                    } else {
                        const float ux = (fx - kEar.cx) / kEar.rx, uy = (fy - kEar.cy) / kEar.ry;
                        const float ul = std::max(length(ux, uy), 0.01f);
                        s = shade_clay(p, inflate(d_ear, ux / ul, uy / ul, 22.0f), 0.4f);
                        s = mix(s, p.shade, 0.7f * gauss(fx - kEar.cx, fy - kEar.cy, 12.0f, 19.0f));
                        s = mix(p.shade, s, clamp01(d_head / 9.0f));  // contact shadow where it meets the head
                    }
                    c = mix(c, s, smoothstep(1.0f, -1.0f, d_skin));
                }
                // The scalp behind the locks, also a dark strip for the status line
                c = mix(c, mix({30.0f, 28.0f, 30.0f}, {15.0f, 14.0f, 16.0f}, clamp01(fy / 34.0f)),
                        smoothstep(36.0f, 32.0f, fy));
                if (near[x >> 3][1]) draw_lock(c, kLockSide, p, fx, fy, 0.75f);
                if (near[x >> 3][2]) draw_lock(c, kLockFront, p, fx, fy, 0.75f);
            }
            row[x] = to_px(x, y, c);
        }
        std::memcpy(buf + y * kBackdropHalf, row, sizeof(row));
        if ((y & 3) == 3) pause();
    }
}

// left and right: kCheekBytes each, pixels with alpha
inline void bake_cheeks(uint8_t* left, uint8_t* right, Backdrop kind, uint32_t cfg_hex) {
    const Palette p = backdrop_palette(cfg_hex, kind);
    for (int j = 0; j < kCheekH; ++j) {
        for (int i = 0; i < kCheekW; ++i) {
            const int x = kCheekX + i, y = kCheekY + j;
            const float fx = static_cast<float>(x) + 0.5f, fy = static_cast<float>(y) + 0.5f;
            // Not up to the outline, where the raised cheek would stick out
            const Dist hd = head(fx, fy);
            const float cover = smoothstep(-6.0f, -26.0f, hd.d) *
                                smoothstep(0.8f, -0.8f, oval_dist(kCheek, fx, fy));
            const lv_color_t c = to_px(x, y, cover > 0.0f ? head_color(p, hd, fx, fy) : Rgb{0.0f, 0.0f, 0.0f});
            const float fade = clamp01(static_cast<float>(kCheekH - j) / 16.0f);  // melts into the picture below
            const auto a = static_cast<uint8_t>(cover * fade * 255.0f);
            for (uint8_t* o : {left + (j * kCheekW + i) * LV_IMG_PX_SIZE_ALPHA_BYTE,
                               right + (j * kCheekW + kCheekW - 1 - i) * LV_IMG_PX_SIZE_ALPHA_BYTE}) {
                std::memcpy(o, &c, sizeof(c));
                o[LV_IMG_PX_SIZE_ALPHA_BYTE - 1] = a;
            }
        }
    }
}

// A plump upper eyelid with a soft crease around it; the UI shows as much of it as the eye is closed.
constexpr int kLidW = 160, kLidH = 164;

inline void bake_lid(uint8_t* buf, Backdrop kind, uint32_t cfg_hex) {
    const Palette p = backdrop_palette(cfg_hex, kind);
    for (int y = 0; y < kLidH; ++y) {
        for (int x = 0; x < kLidW; ++x) {
            const float px = static_cast<float>(x) + 0.5f - kLidW * 0.5f, py = static_cast<float>(y) + 0.5f - kLidH * 0.5f;
            const auto dist = [](float qx, float qy) { return sd_arch_socket(qx, qy, 71.0f, 75.0f); };
            const float d = dist(px, py);
            Rgb c = shade_clay(p, d < 0.0f && d > -60.0f ? inflate(d, dist(px + 1.0f, py) - d, dist(px, py + 1.0f) - d, 60.0f)
                                                         : Surface{}, 0.0f);
            c = mix(c, p.lit, 0.45f);  // gentle, it should not look stuck on
            c = mix(c, p.shade, 0.55f * fast_exp(-std::fabs(d) / 2.6f));
            const float a = (d < 0.0f) ? 1.0f : 0.55f * fast_exp(-d / 2.6f);
            uint8_t* o = buf + (y * kLidW + x) * LV_IMG_PX_SIZE_ALPHA_BYTE;
            const lv_color_t col = to_px(x, y, c);
            std::memcpy(o, &col, sizeof(col));
            o[LV_IMG_PX_SIZE_ALPHA_BYTE - 1] = static_cast<uint8_t>(a * 255.0f);
        }
    }
}

// A closed mouth: one soft line, its ends up (smile) or down.
constexpr int kLipsW = 168, kLipsH = 56;

inline void bake_lips(uint8_t* buf, bool smile) {
    for (int y = 0; y < kLipsH; ++y) {
        for (int x = 0; x < kLipsW; ++x) {
            const float u = (static_cast<float>(x) + 0.5f - kLipsW * 0.5f) / 70.0f;
            const float line = smile ? 34.0f - 17.0f * u * u : 20.0f + 15.0f * u * u;
            const float slope = (smile ? -34.0f : 30.0f) * u / 70.0f;
            const float v = (static_cast<float>(y) + 0.5f - line) / fast_sqrt(1.0f + slope * slope);
            const float over = std::max(std::fabs(u) - 1.0f, 0.0f) * 70.0f;  // rounded ends
            const float d = length(v, over);
            const float half = 3.4f - 1.2f * std::min(u * u, 1.0f);
            const float ink = smoothstep(half + 0.9f, half - 0.9f, d);
            const float dimple = 0.55f * gauss((std::fabs(u) - 1.0f) * 70.0f, static_cast<float>(y) - line, 7.0f, 9.0f);
            const float soft = 0.34f * fast_exp(-d / 5.0f);
            const float glow = 0.42f * gauss(v - 11.0f, 0.0f, 5.0f, 1.0f) * smoothstep(0.95f, 0.45f, std::fabs(u));
            const float dark = std::max({ink, dimple, soft});
            const bool lip = glow > dark;
            uint8_t* o = buf + (y * kLipsW + x) * LV_IMG_PX_SIZE_ALPHA_BYTE;
            const lv_color_t col = lip ? lv_color_make(255, 218, 190)
                                       : (ink > 0.4f ? lv_color_make(96, 40, 28) : lv_color_make(150, 72, 48));
            std::memcpy(o, &col, sizeof(col));
            o[LV_IMG_PX_SIZE_ALPHA_BYTE - 1] = static_cast<uint8_t>(clamp01(lip ? glow : dark) * 255.0f);
        }
    }
}

// ---- LVGL decoder for the mirrored pictures ----
constexpr lv_img_cf_t kMirrorCf = LV_IMG_CF_USER_ENCODED_0;

inline void register_mirror_decoder() {
    static lv_img_decoder_t* dec = nullptr;
    if (dec) return;
    dec = lv_img_decoder_create();
    if (!dec) return;
    lv_img_decoder_set_info_cb(dec, [](lv_img_decoder_t*, const void* src, lv_img_header_t* header) -> lv_res_t {
        if (lv_img_src_get_type(src) != LV_IMG_SRC_VARIABLE) return LV_RES_INV;
        const auto* img = static_cast<const lv_img_dsc_t*>(src);
        if (img->header.cf != kMirrorCf) return LV_RES_INV;
        *header = img->header;
        header->cf = LV_IMG_CF_TRUE_COLOR;
        return LV_RES_OK;
    });
    lv_img_decoder_set_open_cb(dec, [](lv_img_decoder_t*, lv_img_decoder_dsc_t* dsc) -> lv_res_t {
        dsc->img_data = nullptr;  // read line by line
        return LV_RES_OK;
    });
    lv_img_decoder_set_read_line_cb(dec, [](lv_img_decoder_t*, lv_img_decoder_dsc_t* dsc, lv_coord_t x, lv_coord_t y,
                                            lv_coord_t len, uint8_t* buf) -> lv_res_t {
        const auto* img = static_cast<const lv_img_dsc_t*>(dsc->src);
        const lv_color_t* row = reinterpret_cast<const lv_color_t*>(img->data) + static_cast<size_t>(y) * kBackdropHalf;
        auto* out = reinterpret_cast<lv_color_t*>(buf);
        const int left = std::clamp(kBackdropHalf - static_cast<int>(x), 0, static_cast<int>(len));
        if (left > 0) std::memcpy(out, row + x, static_cast<size_t>(left) * sizeof(lv_color_t));
        const lv_color_t* from = row + (kBackdropSize - 1 - (x + left));
        for (int i = left; i < len; ++i) out[i] = *from--;
        return LV_RES_OK;
    });
}

}  // namespace wxrdie3d
#pragma GCC pop_options
