#include "firn/layerstyle.h"
#include "firn/parallel.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

namespace firn {

namespace {

bool same(Color a, Color b) { return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a; }

json::Value color_json(Color c) {
    json::Value v = json::Value::array();
    v.push(json::Value::number(c.r)); v.push(json::Value::number(c.g)); v.push(json::Value::number(c.b)); v.push(json::Value::number(c.a));
    return v;
}
Color color_from(const json::Value& v, Color def) {
    if (v.size() < 3) return def;
    return {static_cast<uint8_t>(v[0].as_number()), static_cast<uint8_t>(v[1].as_number()), static_cast<uint8_t>(v[2].as_number()), static_cast<uint8_t>(v.size() > 3 ? v[3].as_number(255) : 255)};
}

// Direct 1-channel separable Gaussian blur on alpha (0..1) over a padded rect.
// Matches raster::gaussian_blur's sigma = radius, extent = ceil(3 * sigma).
std::vector<float> blurred(const std::vector<float>& a, int w, int h, float radius) {
    if (radius <= 0.05f || w <= 0 || h <= 0) return a;
    const float sigma = radius;
    const int extent = std::max(1, static_cast<int>(std::ceil(sigma * 3.0f)));
    std::vector<float> hk(static_cast<size_t>(extent) + 1);
    hk[0] = 1.0f;
    float sum = 1.0f;
    const float inv_2s2 = -0.5f / (sigma * sigma);
    for (int i = 1; i <= extent; ++i) {
        const float v = std::exp(static_cast<float>(i * i) * inv_2s2);
        hk[static_cast<size_t>(i)] = v;
        sum += 2.0f * v;
    }
    const float inv_sum = 1.0f / sum;
    for (float& k : hk) k *= inv_sum;
    const float k0 = hk[0];

    std::unique_ptr<float[]> tmp_buf(new float[a.size()]);
    float* tmp = tmp_buf.get();
    std::vector<float> out(a.size());
    const size_t per_row = static_cast<size_t>(w) * static_cast<size_t>(2 * extent + 1);
    const int left_end = std::min(extent, w);
    const int right_start = std::max(left_end, w - extent);

    parallel::rows(h, per_row, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const float* srow = a.data() + static_cast<size_t>(y) * w;
            float* drow = tmp + static_cast<size_t>(y) * w;
            for (int x = 0; x < left_end; ++x) {
                float acc = srow[x] * k0;
                for (int k = 1; k <= extent; ++k)
                    acc += (srow[std::max(0, x - k)] + srow[std::min(w - 1, x + k)]) * hk[static_cast<size_t>(k)];
                drow[x] = acc;
            }
            if (left_end < right_start) {
                constexpr int kTile = 512;
                float acc[kTile];
                const int total = right_start - left_end;
                for (int base = 0; base < total; base += kTile) {
                    const int len = std::min(kTile, total - base);
                    const float* c_in = srow + left_end + base;
                    for (int i = 0; i < len; ++i) acc[i] = c_in[i] * k0;
                    int k = 1;
                    for (; k + 3 <= extent; k += 4) {
                        const float w0 = hk[static_cast<size_t>(k)];
                        const float w1 = hk[static_cast<size_t>(k + 1)];
                        const float w2 = hk[static_cast<size_t>(k + 2)];
                        const float w3 = hk[static_cast<size_t>(k + 3)];
                        const float* l0 = c_in - k;     const float* r0 = c_in + k;
                        const float* l1 = l0 - 1;       const float* r1 = r0 + 1;
                        const float* l2 = l0 - 2;       const float* r2 = r0 + 2;
                        const float* l3 = l0 - 3;       const float* r3 = r0 + 3;
                        for (int i = 0; i < len; ++i)
                            acc[i] += (l0[i] + r0[i]) * w0 + (l1[i] + r1[i]) * w1
                                    + (l2[i] + r2[i]) * w2 + (l3[i] + r3[i]) * w3;
                    }
                    for (; k <= extent; ++k) {
                        const float kw = hk[static_cast<size_t>(k)];
                        const float* l = c_in - k;
                        const float* r = c_in + k;
                        for (int i = 0; i < len; ++i) acc[i] += (l[i] + r[i]) * kw;
                    }
                    float* dst_in = drow + left_end + base;
                    for (int i = 0; i < len; ++i) dst_in[i] = acc[i];
                }
            }
            for (int x = right_start; x < w; ++x) {
                float acc = srow[x] * k0;
                for (int k = 1; k <= extent; ++k)
                    acc += (srow[std::max(0, x - k)] + srow[std::min(w - 1, x + k)]) * hk[static_cast<size_t>(k)];
                drow[x] = acc;
            }
        }
    });

    parallel::rows(h, per_row, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const float* crow = tmp + static_cast<size_t>(y) * w;
            float* drow = out.data() + static_cast<size_t>(y) * w;
            for (int x = 0; x < w; ++x) drow[x] = crow[x] * k0;
            for (int k = 1; k <= extent; ++k) {
                const float kw = hk[static_cast<size_t>(k)];
                const float* r0 = tmp + static_cast<size_t>(std::max(0, y - k)) * w;
                const float* r1 = tmp + static_cast<size_t>(std::min(h - 1, y + k)) * w;
                for (int x = 0; x < w; ++x) drow[x] += (r0[x] + r1[x]) * kw;
            }
            for (int x = 0; x < w; ++x)
                drow[x] = std::floor(std::clamp(drow[x], 0.0f, 1.0f) * 255.0f + 0.5f) * (1.0f / 255.0f);
        }
    });
    return out;
}

// Grows the shape by `radius` pixels (separable max filter via van Herk / Gil-Werman, O(1)/px).
std::vector<float> dilated(const std::vector<float>& a, int w, int h, int radius) {
    if (radius <= 0 || w <= 0 || h <= 0) return a;
    const int r = std::min(radius, std::max(w, h));
    const int B = 2 * r + 1;
    std::vector<float> tmp(a.size()), out(a.size());

    parallel::rows(h, static_cast<size_t>(w) * 4, [&](int y0, int y1) {
        std::vector<float> pref(static_cast<size_t>(w)), suff(static_cast<size_t>(w));
        for (int y = y0; y < y1; ++y) {
            const float* row = a.data() + static_cast<size_t>(y) * w;
            float* drow = tmp.data() + static_cast<size_t>(y) * w;
            for (int b = 0; b < w; b += B) {
                const int end = std::min(w, b + B);
                pref[static_cast<size_t>(b)] = row[b];
                for (int x = b + 1; x < end; ++x)
                    pref[static_cast<size_t>(x)] = std::max(pref[static_cast<size_t>(x) - 1], row[x]);
                suff[static_cast<size_t>(end - 1)] = row[end - 1];
                for (int x = end - 2; x >= b; --x)
                    suff[static_cast<size_t>(x)] = std::max(suff[static_cast<size_t>(x) + 1], row[x]);
            }
            for (int x = 0; x < w; ++x) {
                const int lo = std::max(0, x - r);
                const int hi = std::min(w - 1, x + r);
                const int blo = lo / B, bhi = hi / B;
                if (blo < bhi) drow[x] = std::max(suff[static_cast<size_t>(lo)], pref[static_cast<size_t>(hi)]);
                else if (lo == blo * B) drow[x] = pref[static_cast<size_t>(hi)];
                else drow[x] = suff[static_cast<size_t>(lo)];
            }
        }
    });

    const int nblocks = (h + B - 1) / B;
    std::vector<float> vpref(a.size()), vsuff(a.size());
    parallel::rows(nblocks, static_cast<size_t>(B) * static_cast<size_t>(w) * 2, [&](int b0, int b1) {
        for (int blk = b0; blk < b1; ++blk) {
            const int r0 = blk * B;
            const int rend = std::min(h, r0 + B);
            std::memcpy(vpref.data() + static_cast<size_t>(r0) * w,
                        tmp.data() + static_cast<size_t>(r0) * w,
                        static_cast<size_t>(w) * sizeof(float));
            for (int y = r0 + 1; y < rend; ++y) {
                const float* prev = vpref.data() + static_cast<size_t>(y - 1) * w;
                const float* cur = tmp.data() + static_cast<size_t>(y) * w;
                float* dst = vpref.data() + static_cast<size_t>(y) * w;
                for (int x = 0; x < w; ++x) dst[x] = std::max(prev[x], cur[x]);
            }
            std::memcpy(vsuff.data() + static_cast<size_t>(rend - 1) * w,
                        tmp.data() + static_cast<size_t>(rend - 1) * w,
                        static_cast<size_t>(w) * sizeof(float));
            for (int y = rend - 2; y >= r0; --y) {
                const float* next = vsuff.data() + static_cast<size_t>(y + 1) * w;
                const float* cur = tmp.data() + static_cast<size_t>(y) * w;
                float* dst = vsuff.data() + static_cast<size_t>(y) * w;
                for (int x = 0; x < w; ++x) dst[x] = std::max(next[x], cur[x]);
            }
        }
    });
    parallel::rows(h, static_cast<size_t>(w) * 2, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const int lo = std::max(0, y - r);
            const int hi = std::min(h - 1, y + r);
            const int blo = lo / B, bhi = hi / B;
            float* drow = out.data() + static_cast<size_t>(y) * w;
            if (blo < bhi) {
                const float* srow = vsuff.data() + static_cast<size_t>(lo) * w;
                const float* prow = vpref.data() + static_cast<size_t>(hi) * w;
                for (int x = 0; x < w; ++x) drow[x] = std::max(srow[x], prow[x]);
            } else if (lo == blo * B) {
                std::memcpy(drow, vpref.data() + static_cast<size_t>(hi) * w, static_cast<size_t>(w) * sizeof(float));
            } else {
                std::memcpy(drow, vsuff.data() + static_cast<size_t>(lo) * w, static_cast<size_t>(w) * sizeof(float));
            }
        }
    });
    return out;
}

inline void over(float* d, Color c, float cov) {   // straight-alpha "over" on a float RGBA pixel (0..1)
    const float sa = (c.a * (1.0f / 255.0f)) * std::clamp(cov, 0.0f, 1.0f);
    if (sa <= 0.0f) return;
    const float da = d[3];
    const float dw = da * (1.0f - sa);
    const float oa = sa + dw;
    const float inv_oa = 1.0f / oa;
    const float k = sa * (1.0f / 255.0f);
    d[0] = (c.r * k + d[0] * dw) * inv_oa;
    d[1] = (c.g * k + d[1] * dw) * inv_oa;
    d[2] = (c.b * k + d[2] * dw) * inv_oa;
    d[3] = oa;
}

}  // namespace

int LayerStyle::reach() const {
    int r = 0;
    if (drop_shadow) r = std::max(r, static_cast<int>(std::ceil(shadow_blur * 3.0f + std::max(std::abs(shadow_offset_x), std::abs(shadow_offset_y)))) + 1);
    if (outer_glow) r = std::max(r, static_cast<int>(std::ceil(glow_size * 3.0f)) + 1);
    if (inner_glow) r = std::max(r, static_cast<int>(std::ceil(inner_glow_size * 3.0f)) + 1);
    if (stroke) r = std::max(r, stroke_width + 1);
    if (bevel) r = std::max(r, static_cast<int>(std::ceil(bevel_size * 3.0f)) + 1);
    return r;
}

bool LayerStyle::operator==(const LayerStyle& o) const {
    return drop_shadow == o.drop_shadow && same(shadow_color, o.shadow_color) && shadow_opacity == o.shadow_opacity && shadow_offset_x == o.shadow_offset_x && shadow_offset_y == o.shadow_offset_y && shadow_blur == o.shadow_blur &&
           outer_glow == o.outer_glow && same(glow_color, o.glow_color) && glow_size == o.glow_size && glow_opacity == o.glow_opacity &&
           inner_glow == o.inner_glow && same(inner_glow_color, o.inner_glow_color) && inner_glow_size == o.inner_glow_size && inner_glow_opacity == o.inner_glow_opacity &&
           stroke == o.stroke && same(stroke_color, o.stroke_color) && stroke_width == o.stroke_width && stroke_opacity == o.stroke_opacity &&
           bevel == o.bevel && bevel_size == o.bevel_size && bevel_depth == o.bevel_depth && bevel_angle == o.bevel_angle;
}

void LayerStyle::scale(float sx, float sy) {
    if (sx <= 0.0f || sy <= 0.0f || (sx == 1.0f && sy == 1.0f)) return;
    const float mean = (sx + sy) * 0.5f;
    shadow_offset_x *= sx;
    shadow_offset_y *= sy;
    shadow_blur *= mean;
    glow_size *= mean;
    inner_glow_size *= mean;
    bevel_size *= mean;
    // A stroke is whole pixels, and must not vanish on a big reduction:
    // a hairline is still a line.
    stroke_width = std::max(1, static_cast<int>(std::lround(stroke_width * mean)));
}

json::Value LayerStyle::to_json() const {
    json::Value v = json::Value::object();
    v.set("drop_shadow", json::Value::boolean(drop_shadow)); v.set("shadow_color", color_json(shadow_color));
    v.set("shadow_opacity", json::Value::number(shadow_opacity)); v.set("shadow_offset_x", json::Value::number(shadow_offset_x)); v.set("shadow_offset_y", json::Value::number(shadow_offset_y)); v.set("shadow_blur", json::Value::number(shadow_blur));
    v.set("outer_glow", json::Value::boolean(outer_glow)); v.set("glow_color", color_json(glow_color)); v.set("glow_size", json::Value::number(glow_size)); v.set("glow_opacity", json::Value::number(glow_opacity));
    v.set("inner_glow", json::Value::boolean(inner_glow)); v.set("inner_glow_color", color_json(inner_glow_color)); v.set("inner_glow_size", json::Value::number(inner_glow_size)); v.set("inner_glow_opacity", json::Value::number(inner_glow_opacity));
    v.set("stroke", json::Value::boolean(stroke)); v.set("stroke_color", color_json(stroke_color)); v.set("stroke_width", json::Value::number(stroke_width)); v.set("stroke_opacity", json::Value::number(stroke_opacity));
    v.set("bevel", json::Value::boolean(bevel)); v.set("bevel_size", json::Value::number(bevel_size)); v.set("bevel_depth", json::Value::number(bevel_depth)); v.set("bevel_angle", json::Value::number(bevel_angle));
    return v;
}

LayerStyle LayerStyle::from_json(const json::Value& v) {
    LayerStyle s;
    auto num = [&](const char* k, float def) { return static_cast<float>(v.get(k).as_number(def)); };
    s.drop_shadow = v.get("drop_shadow").as_bool(); s.shadow_color = color_from(v.get("shadow_color"), s.shadow_color);
    s.shadow_opacity = num("shadow_opacity", s.shadow_opacity); s.shadow_offset_x = num("shadow_offset_x", s.shadow_offset_x); s.shadow_offset_y = num("shadow_offset_y", s.shadow_offset_y); s.shadow_blur = num("shadow_blur", s.shadow_blur);
    s.outer_glow = v.get("outer_glow").as_bool(); s.glow_color = color_from(v.get("glow_color"), s.glow_color); s.glow_size = num("glow_size", s.glow_size); s.glow_opacity = num("glow_opacity", s.glow_opacity);
    s.inner_glow = v.get("inner_glow").as_bool(); s.inner_glow_color = color_from(v.get("inner_glow_color"), s.inner_glow_color); s.inner_glow_size = num("inner_glow_size", s.inner_glow_size); s.inner_glow_opacity = num("inner_glow_opacity", s.inner_glow_opacity);
    s.stroke = v.get("stroke").as_bool(); s.stroke_color = color_from(v.get("stroke_color"), s.stroke_color); s.stroke_width = static_cast<int>(num("stroke_width", static_cast<float>(s.stroke_width))); s.stroke_opacity = num("stroke_opacity", s.stroke_opacity);
    s.bevel = v.get("bevel").as_bool(); s.bevel_size = num("bevel_size", s.bevel_size); s.bevel_depth = num("bevel_depth", s.bevel_depth); s.bevel_angle = num("bevel_angle", s.bevel_angle);
    return s;
}

Image render_layer_style(const Image& src, int sox, int soy, const LayerStyle& st, const raster::Rect& rect) {
    // The source covers this part of the document.
    const raster::Rect bounds{sox, soy, sox + src.width(), soy + src.height()};
    auto clip = [&](const raster::Rect& v) {
        return raster::Rect{std::max(v.x0, bounds.x0), std::max(v.y0, bounds.y0), std::min(v.x1, bounds.x1), std::min(v.y1, bounds.y1)};
    };
    const raster::Rect r = clip(rect);
    Image out(std::max(r.x1 - r.x0, 0), std::max(r.y1 - r.y0, 0), {0, 0, 0, 0});
    if (r.empty()) return out;
    // Work over the rect padded by the reach, clipped to what the source has.
    const int reach = st.reach();
    const raster::Rect rp = clip({r.x0 - reach, r.y0 - reach, r.x1 + reach, r.y1 + reach});
    const int pw = rp.x1 - rp.x0, ph = rp.y1 - rp.y0;
    std::vector<float> A(static_cast<size_t>(pw) * ph);
    const int src_w = src.width();
    const uint8_t* src_data = src.data();
    parallel::rows(ph, static_cast<size_t>(pw), [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const uint8_t* srow = src_data + (static_cast<size_t>(rp.y0 + y - soy) * src_w + (rp.x0 - sox)) * 4;
            float* arow = A.data() + static_cast<size_t>(y) * pw;
            for (int x = 0; x < pw; ++x) arow[x] = srow[static_cast<size_t>(x) * 4 + 3] * (1.0f / 255.0f);
        }
    });

    std::vector<float> shadow, glow, inner, stroked, bevel_blur;
    if (st.drop_shadow) {
        // The shape shifted by the offset, then blurred.
        std::vector<float> shifted(A.size(), 0.0f);
        const int dx = static_cast<int>(std::lround(st.shadow_offset_x)), dy = static_cast<int>(std::lround(st.shadow_offset_y));
        const int x0 = std::max(0, dx), x1 = std::min(pw, pw + dx);
        const int y0_s = std::max(0, dy), y1_s = std::min(ph, ph + dy);
        if (x0 < x1 && y0_s < y1_s) {
            const size_t copy_bytes = static_cast<size_t>(x1 - x0) * sizeof(float);
            for (int y = y0_s; y < y1_s; ++y)
                std::memcpy(shifted.data() + static_cast<size_t>(y) * pw + x0,
                            A.data() + static_cast<size_t>(y - dy) * pw + (x0 - dx), copy_bytes);
        }
        shadow = blurred(shifted, pw, ph, st.shadow_blur);
    }
    if (st.outer_glow) glow = blurred(A, pw, ph, st.glow_size);
    if (st.inner_glow) {
        std::vector<float> inv(A.size());
        parallel::rows(ph, static_cast<size_t>(pw), [&](int y0, int y1) {
            for (size_t i = static_cast<size_t>(y0) * pw; i < static_cast<size_t>(y1) * pw; ++i) inv[i] = 1.0f - A[i];
        });
        inner = blurred(inv, pw, ph, st.inner_glow_size);
    }
    if (st.stroke) stroked = dilated(A, pw, ph, st.stroke_width);
    if (st.bevel) bevel_blur = blurred(A, pw, ph, st.bevel_size);
    const float lx = std::cos(st.bevel_angle * 3.14159265f / 180.0f), ly = -std::sin(st.bevel_angle * 3.14159265f / 180.0f);

    const int out_w = out.width(), out_h = out.height();
    uint8_t* out_data = out.data();
    const size_t a_last = A.size() - 1;
    const size_t pw_sz = static_cast<size_t>(pw);
    const float bevel_scale = st.bevel_size * 2.0f * st.bevel_depth;
    parallel::rows(out_h, static_cast<size_t>(out_w) * 4, [&](int ry0, int ry1) {
        for (int ry = ry0; ry < ry1; ++ry) {
            const int y = r.y0 + ry;
            const int py = y - rp.y0;
            const uint8_t* srow = src_data + (static_cast<size_t>(y - soy) * src_w + (r.x0 - sox)) * 4;
            uint8_t* orow = out_data + static_cast<size_t>(ry) * out_w * 4;
            size_t i = static_cast<size_t>(py) * pw_sz + static_cast<size_t>(r.x0 - rp.x0);
            for (int rx = 0; rx < out_w; ++rx, ++i) {
                const float a = A[i];
                float d[4] = {0, 0, 0, 0};
                if (st.drop_shadow) over(d, st.shadow_color, shadow[i] * st.shadow_opacity);
                if (st.outer_glow) over(d, st.glow_color, glow[i] * (1.0f - a) * st.glow_opacity * 1.5f);
                if (st.stroke) over(d, st.stroke_color, std::max(stroked[i] - a, 0.0f) * st.stroke_opacity);
                const uint8_t* sp = srow + static_cast<size_t>(rx) * 4;
                over(d, {sp[0], sp[1], sp[2], sp[3]}, 1.0f);
                if (st.inner_glow) over(d, st.inner_glow_color, inner[i] * a * st.inner_glow_opacity * 1.5f);
                if (st.bevel && a > 0.0f) {
                    // Lit slope of the blurred shape: highlight facing the light, shadow away from it.
                    const float gx = (bevel_blur[std::min<size_t>(i + 1, a_last)] - bevel_blur[i > 0 ? i - 1 : 0]) * 0.5f;
                    const float gy = (bevel_blur[std::min<size_t>(i + pw_sz, a_last)] - bevel_blur[i >= pw_sz ? i - pw_sz : 0]) * 0.5f;
                    const float lit = (gx * lx + gy * ly) * bevel_scale;
                    if (lit > 0.0f) over(d, {255, 255, 255, 255}, std::min(lit, 1.0f) * a * 0.9f);
                    else if (lit < 0.0f) over(d, {0, 0, 0, 255}, std::min(-lit, 1.0f) * a * 0.9f);
                }
                uint8_t* o = orow + static_cast<size_t>(rx) * 4;
                for (int c = 0; c < 4; ++c) o[c] = static_cast<uint8_t>(std::clamp(d[c], 0.0f, 1.0f) * 255.0f + 0.5f);
            }
        }
    });
    return out;
}

}  // namespace firn
