#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

#include "firn/image.h"
#include "firn/parallel.h"

// Helpers shared by the effects sources (internal to core).
namespace firn::effects::detail {

inline uint8_t clamp8(float v) { return static_cast<uint8_t>(std::clamp(v, 0.0f, 255.0f) + 0.5f); }

// Generic RGB neighborhood pass with edge clamping. `fn(x, y, out)` gets
// a sampler over the *source* copy and writes three channel values.
template <class Fn>
void rgb_pass(Image& img, Fn fn) {
    const Image src = img;
    const int w = img.width(), h = img.height();
    auto at = [&](int x, int y) { return src.data() + (static_cast<size_t>(std::clamp(y, 0, h - 1)) * w + std::clamp(x, 0, w - 1)) * 4; };
    uint8_t* d = img.data();
    // Rows are independent: every one reads the untouched source copy and
    // writes only its own pixels. `fn` must not hold state across pixels,
    // for the same reason.
    parallel::rows(h, static_cast<size_t>(w) * 8, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y)
            for (int x = 0; x < w; ++x) {
                float out[3];
                fn(x, y, at, out);
                uint8_t* p = d + (static_cast<size_t>(y) * w + x) * 4;
                for (int c = 0; c < 3; ++c) p[c] = clamp8(out[c]);
            }
    });
}


// Rebuilds img by sampling src at map(x, y) -> (sx, sy) with premultiplied
// bilinear filtering; samples outside the image are transparent.
template <class Map>
void remap(Image& img, Map map) {
    const Image src = img;
    const int w = img.width(), h = img.height();
    const uint8_t* sdata = src.data();
    uint8_t* d = img.data();
    parallel::rows(h, static_cast<size_t>(w) * 8, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y)
            for (int x = 0; x < w; ++x) {
                float sx, sy;
                map(x + 0.5f, y + 0.5f, sx, sy);
                sx -= 0.5f; sy -= 0.5f;
                const int x0 = static_cast<int>(std::floor(sx)), y0i = static_cast<int>(std::floor(sy));
                const float fx = sx - x0, fy = sy - y0i;
                const float wx0 = 1.0f - fx, wy0 = 1.0f - fy;
                const float w00 = wx0 * wy0, w10 = fx * wy0, w01 = wx0 * fy, w11 = fx * fy;
                const uint8_t* s00;
                const uint8_t* s10;
                const uint8_t* s01;
                const uint8_t* s11;
                if (x0 >= 0 && y0i >= 0 && x0 + 1 < w && y0i + 1 < h) {
                    const size_t base = (static_cast<size_t>(y0i) * w + static_cast<size_t>(x0)) * 4;
                    s00 = sdata + base;
                    s10 = s00 + 4;
                    s01 = s00 + static_cast<size_t>(w) * 4;
                    s11 = s01 + 4;
                } else {
                    const int px0 = std::clamp(x0, 0, w - 1), px1 = std::clamp(x0 + 1, 0, w - 1);
                    const int py0 = std::clamp(y0i, 0, h - 1), py1 = std::clamp(y0i + 1, 0, h - 1);
                    s00 = sdata + (static_cast<size_t>(py0) * w + static_cast<size_t>(px0)) * 4;
                    s10 = sdata + (static_cast<size_t>(py0) * w + static_cast<size_t>(px1)) * 4;
                    s01 = sdata + (static_cast<size_t>(py1) * w + static_cast<size_t>(px0)) * 4;
                    s11 = sdata + (static_cast<size_t>(py1) * w + static_cast<size_t>(px1)) * 4;
                }
                const float k00 = (s00[3] * (1.0f / 255.0f)) * w00;
                const float k10 = (s10[3] * (1.0f / 255.0f)) * w10;
                const float k01 = (s01[3] * (1.0f / 255.0f)) * w01;
                const float k11 = (s11[3] * (1.0f / 255.0f)) * w11;
                const float a = std::clamp(s00[3] * w00 + s10[3] * w10 + s01[3] * w01 + s11[3] * w11, 0.0f, 255.0f);
                uint8_t* p = d + (static_cast<size_t>(y) * w + static_cast<size_t>(x)) * 4;
                if (a > 0.0f) {
                    const float inv_a = 255.0f / a;
                    p[0] = clamp8((s00[0] * k00 + s10[0] * k10 + s01[0] * k01 + s11[0] * k11) * inv_a);
                    p[1] = clamp8((s00[1] * k00 + s10[1] * k10 + s01[1] * k01 + s11[1] * k11) * inv_a);
                    p[2] = clamp8((s00[2] * k00 + s10[2] * k10 + s01[2] * k01 + s11[2] * k11) * inv_a);
                } else {
                    p[0] = p[1] = p[2] = 0;
                }
                p[3] = clamp8(a);
            }
    });
}


// Edge handling for geometric effects: 0 wrap, 1 repeat (clamp), 2 fill color, 3 transparent.
struct EdgeMode { int mode = 1; Color fill{0, 0, 0, 255}; };

// remap() with edge handling instead of clamping.
template <class Map>
void remap_edges(Image& img, const EdgeMode& edge, Map map) {
    const Image src = img;
    const int w = img.width(), h = img.height();
    const uint8_t* sdata = src.data();
    uint8_t* d = img.data();
    const float fill_a = edge.fill.a * (1.0f / 255.0f);
    const float fill_pr = edge.fill.r * fill_a;
    const float fill_pg = edge.fill.g * fill_a;
    const float fill_pb = edge.fill.b * fill_a;
    auto fetch = [&](int px, int py, const uint8_t*& s, bool& valid) {
        valid = true;
        if (edge.mode == 0) { px = ((px % w) + w) % w; py = ((py % h) + h) % h; }
        else if (edge.mode == 1) { px = std::clamp(px, 0, w - 1); py = std::clamp(py, 0, h - 1); }
        else if (px < 0 || py < 0 || px >= w || py >= h) { valid = false; return; }
        s = sdata + (static_cast<size_t>(py) * w + static_cast<size_t>(px)) * 4;
    };
    parallel::rows(h, static_cast<size_t>(w) * 10, [&](int ry0, int ry1) {
        for (int y = ry0; y < ry1; ++y)
            for (int x = 0; x < w; ++x) {
                float sx, sy;
                map(x + 0.5f, y + 0.5f, sx, sy);
                sx -= 0.5f; sy -= 0.5f;
                const int x0 = static_cast<int>(std::floor(sx)), y0i = static_cast<int>(std::floor(sy));
                const float fx = sx - x0, fy = sy - y0i;
                float acc[4] = {0, 0, 0, 0};
                if (x0 >= 0 && y0i >= 0 && x0 + 1 < w && y0i + 1 < h) {
                    const float wx0 = 1.0f - fx, wy0 = 1.0f - fy;
                    const float w00 = wx0 * wy0, w10 = fx * wy0, w01 = wx0 * fy, w11 = fx * fy;
                    const uint8_t* s00 = sdata + (static_cast<size_t>(y0i) * w + static_cast<size_t>(x0)) * 4;
                    const uint8_t* s10 = s00 + 4;
                    const uint8_t* s01 = s00 + static_cast<size_t>(w) * 4;
                    const uint8_t* s11 = s01 + 4;
                    const float k00 = (s00[3] * (1.0f / 255.0f)) * w00;
                    const float k10 = (s10[3] * (1.0f / 255.0f)) * w10;
                    const float k01 = (s01[3] * (1.0f / 255.0f)) * w01;
                    const float k11 = (s11[3] * (1.0f / 255.0f)) * w11;
                    acc[0] = s00[0] * k00 + s10[0] * k10 + s01[0] * k01 + s11[0] * k11;
                    acc[1] = s00[1] * k00 + s10[1] * k10 + s01[1] * k01 + s11[1] * k11;
                    acc[2] = s00[2] * k00 + s10[2] * k10 + s01[2] * k01 + s11[2] * k11;
                    acc[3] = s00[3] * w00 + s10[3] * w10 + s01[3] * w01 + s11[3] * w11;
                } else {
                    for (int j = 0; j < 2; ++j)
                        for (int i = 0; i < 2; ++i) {
                            const float wt = (i ? fx : 1 - fx) * (j ? fy : 1 - fy);
                            const uint8_t* s = nullptr; bool valid;
                            fetch(x0 + i, y0i + j, s, valid);
                            if (!valid) {
                                if (edge.mode == 2) { acc[0] += fill_pr * wt; acc[1] += fill_pg * wt; acc[2] += fill_pb * wt; acc[3] += edge.fill.a * wt; }
                                continue;
                            }
                            const float k = (s[3] * (1.0f / 255.0f)) * wt;
                            acc[0] += s[0] * k; acc[1] += s[1] * k; acc[2] += s[2] * k; acc[3] += s[3] * wt;
                        }
                }
                uint8_t* p = d + (static_cast<size_t>(y) * w + static_cast<size_t>(x)) * 4;
                const float a = std::clamp(acc[3], 0.0f, 255.0f);
                if (a > 0.0f) {
                    const float inv_a = 255.0f / a;
                    p[0] = clamp8(acc[0] * inv_a);
                    p[1] = clamp8(acc[1] * inv_a);
                    p[2] = clamp8(acc[2] * inv_a);
                } else {
                    p[0] = p[1] = p[2] = 0;
                }
                p[3] = clamp8(a);
            }
    });
}

inline float luma_of(const uint8_t* p) { return 0.299f * p[0] + 0.587f * p[1] + 0.114f * p[2]; }

}  // namespace firn::effects::detail
