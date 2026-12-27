#include "firn/raster.h"
#include "firn/parallel.h"
#include "firn/adjust.h"

#include "firn/mask.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

namespace firn::raster {

// --- Rect --------------------------------------------------------------

Rect Rect::clipped(int w, int h) const {
    return {std::max(x0, 0), std::max(y0, 0), std::min(x1, w), std::min(y1, h)};
}

Rect Rect::united(const Rect& o) const {
    if (empty()) return o;
    if (o.empty()) return *this;
    return {std::min(x0, o.x0), std::min(y0, o.y0), std::max(x1, o.x1), std::max(y1, o.y1)};
}

// --- Pixel blending ----------------------------------------------------

void blend_over(Image& img, int x, int y, Color c, float coverage) {
    uint8_t* d = img.data() + (static_cast<size_t>(y) * img.width() + x) * 4;
    const float sa = (c.a / 255.0f) * std::clamp(coverage, 0.0f, 1.0f);
    if (sa <= 0.0f) return;
    const float da = d[3] / 255.0f;
    const float oa = sa + da * (1.0f - sa);
    const uint8_t src[3] = {c.r, c.g, c.b};
    for (int i = 0; i < 3; ++i) {
        const float oc = (src[i] / 255.0f * sa + d[i] / 255.0f * da * (1.0f - sa)) / oa;
        d[i] = static_cast<uint8_t>(oc * 255.0f + 0.5f);
    }
    d[3] = static_cast<uint8_t>(oa * 255.0f + 0.5f);
}

// --- Stroke ------------------------------------------------------------

Stroke::Stroke(const Image& base, Brush brush, Color color, StrokeMode mode, const Mask* clip)
    : base_(base), brush_(brush), color_(color), mode_(mode), clip_(clip && !clip->empty() ? clip : nullptr),
      mask_(static_cast<size_t>(base.width()) * base.height(), 0.0f) {}

std::shared_ptr<const BrushTip> BrushTip::from_image(const Image& img) {
    auto tip = std::make_shared<BrushTip>();
    tip->width = img.width();
    tip->height = img.height();
    tip->coverage.resize(static_cast<size_t>(img.width()) * img.height());
    for (size_t i = 0; i < tip->coverage.size(); ++i) {
        const uint8_t* p = img.data() + i * 4;
        const float luma = (p[0] * 299 + p[1] * 587 + p[2] * 114) / 255000.0f;
        tip->coverage[i] = (1.0f - luma) * (p[3] / 255.0f);
    }
    return tip;
}

std::shared_ptr<const BrushTip> BrushTip::texture_from_image(const Image& img) {
    auto t = std::make_shared<BrushTip>();
    t->width = img.width();
    t->height = img.height();
    t->coverage.resize(static_cast<size_t>(img.width()) * img.height());
    for (size_t i = 0; i < t->coverage.size(); ++i) {
        const uint8_t* p = img.data() + i * 4;
        t->coverage[i] = (p[0] * 299 + p[1] * 587 + p[2] * 114) / 255000.0f;
    }
    return t;
}

Image BrushTip::to_image() const {
    Image img(width, height);
    for (size_t i = 0; i < coverage.size(); ++i) {
        const uint8_t v = static_cast<uint8_t>(std::lround(std::clamp(coverage[i], 0.0f, 1.0f) * 255.0f));
        uint8_t* p = img.data() + i * 4;
        p[0] = p[1] = p[2] = v;
        p[3] = 255;
    }
    return img;
}

// Texture weight at an image pixel: 1 without a texture.
static inline float texture_weight(const Brush& b, int x, int y) {
    if (!b.texture || b.texture->width <= 0 || b.texture_strength <= 0.0f) return 1.0f;
    const int tx = ((x % b.texture->width) + b.texture->width) % b.texture->width;
    const int ty = ((y % b.texture->height) + b.texture->height) % b.texture->height;
    const float t = b.texture->coverage[static_cast<size_t>(ty) * b.texture->width + tx];
    return 1.0f - b.texture_strength * (1.0f - t);
}

void Stroke::apply_pressure(float p) {
    p = std::clamp(p, 0.0f, 1.0f);
    size_scale_ = pressure_size_ ? std::max(0.05f, p) : 1.0f;
    alpha_scale_ = pressure_alpha_ ? p : 1.0f;
}

std::vector<std::pair<float, float>> Symmetry::points(float x, float y) const {
    std::vector<std::pair<float, float>> out{{x, y}};
    switch (mode) {
        case Mode::None: break;
        case Mode::Horizontal: out.emplace_back(2 * cx - x, y); break;
        case Mode::Vertical: out.emplace_back(x, 2 * cy - y); break;
        case Mode::Both:
            out.emplace_back(2 * cx - x, y);
            out.emplace_back(x, 2 * cy - y);
            out.emplace_back(2 * cx - x, 2 * cy - y);
            break;
        case Mode::Rotational:
        case Mode::Kaleidoscope: {
            const int n = std::max(count, 1);
            const float dx = x - cx, dy = y - cy;
            out.clear();
            for (int k = 0; k < n; ++k) {
                const float a = 6.28318530718f * static_cast<float>(k) / static_cast<float>(n);
                const float c = std::cos(a), s = std::sin(a);
                out.emplace_back(cx + dx * c - dy * s, cy + dx * s + dy * c);
                if (mode == Mode::Kaleidoscope) out.emplace_back(cx + dx * c + dy * s, cy + dx * s - dy * c);
            }
            break;
        }
    }
    return out;
}

void Stroke::stamp(float cx, float cy) {
    if (symmetry_.mode == Symmetry::Mode::None) { stamp_one(cx, cy); return; }
    for (const auto& [x, y] : symmetry_.points(cx, cy)) stamp_one(x, y);
}

void Stroke::stamp_one(float cx, float cy) {
    if (brush_.tip && brush_.tip->width > 0) { stamp_tip(cx, cy); return; }
    const float r = std::max(brush_.size * size_scale_ * 0.5f, 0.5f);
    const float inner = r * std::clamp(brush_.hardness, 0.0f, 1.0f);
    const int w = base_.width(), h = base_.height();
    Rect box{static_cast<int>(std::floor(cx - r)), static_cast<int>(std::floor(cy - r)),
             static_cast<int>(std::ceil(cx + r)) + 1, static_cast<int>(std::ceil(cy + r)) + 1};
    box = box.clipped(w, h);
    if (box.empty()) return;

    for (int y = box.y0; y < box.y1; ++y) {
        for (int x = box.x0; x < box.x1; ++x) {
            const float dx = (x + 0.5f) - cx, dy = (y + 0.5f) - cy;
            const float d = brush_.square ? std::max(std::abs(dx), std::abs(dy)) : std::sqrt(dx * dx + dy * dy);
            float cov;
            if (d <= inner) cov = 1.0f;
            else if (brush_.hardness >= 1.0f || r - inner < 1.0f) cov = std::clamp(r + 0.5f - d, 0.0f, 1.0f);
            else cov = std::clamp((r - d) / (r - inner), 0.0f, 1.0f);
            if (cov <= 0.0f) continue;
            cov *= texture_weight(brush_, x, y) * alpha_scale_;
            float& m = mask_[static_cast<size_t>(y) * w + x];
            m = brush_.accumulate ? std::min(1.0f, m + cov * brush_.flow) : std::max(m, cov);
        }
    }
    if (mode_ == StrokeMode::Heal) heal_box(box);
    pending_ = pending_.united(box);
}

// Custom tip: the tip image scaled so its longer side equals the brush
// size, sampled bilinearly, centered on (cx, cy).
void Stroke::stamp_tip(float cx, float cy) {
    const BrushTip& tip = *brush_.tip;
    const float scale = std::max(brush_.size * size_scale_, 1.0f) / std::max(tip.width, tip.height);
    const float tw = tip.width * scale, th = tip.height * scale;
    const int w = base_.width(), h = base_.height();
    Rect box{static_cast<int>(std::floor(cx - tw * 0.5f)), static_cast<int>(std::floor(cy - th * 0.5f)),
             static_cast<int>(std::ceil(cx + tw * 0.5f)) + 1, static_cast<int>(std::ceil(cy + th * 0.5f)) + 1};
    box = box.clipped(w, h);
    if (box.empty()) return;
    auto sample = [&](float u, float v) {  // tip coords in pixels
        const int x0 = static_cast<int>(std::floor(u)), y0 = static_cast<int>(std::floor(v));
        const float fx = u - x0, fy = v - y0;
        float acc = 0.0f;
        for (int j = 0; j < 2; ++j)
            for (int i = 0; i < 2; ++i) {
                const int px = x0 + i, py = y0 + j;
                if (px < 0 || py < 0 || px >= tip.width || py >= tip.height) continue;
                acc += tip.coverage[static_cast<size_t>(py) * tip.width + px] * (i ? fx : 1 - fx) * (j ? fy : 1 - fy);
            }
        return acc;
    };
    for (int y = box.y0; y < box.y1; ++y)
        for (int x = box.x0; x < box.x1; ++x) {
            const float u = ((x + 0.5f) - (cx - tw * 0.5f)) / scale - 0.5f;
            const float v = ((y + 0.5f) - (cy - th * 0.5f)) / scale - 0.5f;
            const float cov = std::clamp(sample(u, v), 0.0f, 1.0f) * texture_weight(brush_, x, y) * alpha_scale_;
            if (cov <= 0.0f) continue;
            float& m = mask_[static_cast<size_t>(y) * w + x];
            m = brush_.accumulate ? std::min(1.0f, m + cov * brush_.flow) : std::max(m, cov);
        }
    if (mode_ == StrokeMode::Heal) heal_box(box);
    pending_ = pending_.united(box);
}

// Heal: the stamp's box gets seamless-clone pixels computed against the
// untouched base, kept in heal_ for render() to composite by coverage.
void Stroke::heal_box(const Rect& box) {
    if (!clone_) return;
    if (heal_.empty()) heal_ = base_;
    // Widen by one so the ring around the coverage supplies the boundary.
    const Rect padded = Rect{box.x0 - 1, box.y0 - 1, box.x1 + 1, box.y1 + 1}.clipped(base_.width(), base_.height());
    heal(heal_, *clone_, clone_ox_, clone_oy_, mask_, padded);
}

void heal(Image& dst, const Image& src, int ox, int oy, const std::vector<float>& region, const Rect& box) {
    const int w = dst.width(), h = dst.height();
    const Rect r = box.clipped(w, h);
    if (r.empty()) return;
    const int bw = r.x1 - r.x0, bh = r.y1 - r.y0;
    // D = target - source, known on the rim (region == 0), solved inside.
    std::vector<float> d(static_cast<size_t>(bw) * bh * 3, 0.0f);
    std::vector<uint8_t> inside(static_cast<size_t>(bw) * bh, 0), known(inside.size(), 0);
    auto src_at = [&](int x, int y, int c) -> float {
        const int sx = std::clamp(x + ox, 0, src.width() - 1), sy = std::clamp(y + oy, 0, src.height() - 1);
        return src.data()[(static_cast<size_t>(sy) * src.width() + sx) * 4 + c];
    };
    for (int y = 0; y < bh; ++y)
        for (int x = 0; x < bw; ++x) {
            const int gx = r.x0 + x, gy = r.y0 + y;
            const size_t gi = static_cast<size_t>(gy) * w + gx, li = static_cast<size_t>(y) * bw + x;
            const bool in = region[gi] > 0.0f;
            inside[li] = in;
            // Pixels the stroke does not cover hold the boundary values.
            if (!in) {
                known[li] = 1;
                for (int c = 0; c < 3; ++c) d[li * 3 + c] = dst.data()[gi * 4 + c] - src_at(gx, gy, c);
            }
        }
    // Interior starts from the mean of the boundary difference, then Gauss-Seidel with over-relaxation.
    float mean[3] = {0, 0, 0}; int nk = 0;
    for (size_t i = 0; i < known.size(); ++i) if (known[i]) { for (int c = 0; c < 3; ++c) mean[c] += d[i * 3 + c]; ++nk; }
    if (nk) for (float& m : mean) m /= static_cast<float>(nk);
    for (size_t i = 0; i < inside.size(); ++i) if (inside[i]) for (int c = 0; c < 3; ++c) d[i * 3 + c] = mean[c];
    const float omega = 1.8f;
    const int max_iter = std::clamp(bw * bh / 4, 40, 600);
    for (int it = 0; it < max_iter; ++it) {
        float residual = 0.0f;
        for (int parity = 0; parity < 2; ++parity)
            for (int y = 0; y < bh; ++y)
                for (int x = (y + parity) & 1; x < bw; x += 2) {
                    const size_t li = static_cast<size_t>(y) * bw + x;
                    if (!inside[li]) continue;
                    for (int c = 0; c < 3; ++c) {
                        float sum = 0.0f; int n = 0;
                        auto tap = [&](int nx, int ny) { if (nx < 0 || ny < 0 || nx >= bw || ny >= bh) return; sum += d[(static_cast<size_t>(ny) * bw + nx) * 3 + c]; ++n; };
                        tap(x - 1, y); tap(x + 1, y); tap(x, y - 1); tap(x, y + 1);
                        if (!n) continue;
                        const float target = sum / static_cast<float>(n);
                        const float delta = target - d[li * 3 + c];
                        d[li * 3 + c] += omega * delta;
                        residual += delta * delta;
                    }
                }
        if (residual < 0.01f * static_cast<float>(bw * bh)) break;
    }
    for (int y = 0; y < bh; ++y)
        for (int x = 0; x < bw; ++x) {
            const size_t li = static_cast<size_t>(y) * bw + x;
            if (!inside[li]) continue;
            const int gx = r.x0 + x, gy = r.y0 + y;
            const size_t gi = static_cast<size_t>(gy) * w + gx;
            for (int c = 0; c < 3; ++c) dst.data()[gi * 4 + c] = static_cast<uint8_t>(std::clamp(src_at(gx, gy, c) + d[li * 3 + c], 0.0f, 255.0f) + 0.5f);
            dst.data()[gi * 4 + 3] = static_cast<uint8_t>(std::clamp(src_at(gx, gy, 3), 0.0f, 255.0f));
        }
}

void color_to_alpha(Image& img, Color color, float transparency_threshold, float opacity_threshold) {
    const float c[3] = {color.r / 255.0f, color.g / 255.0f, color.b / 255.0f};
    const float t0 = std::clamp(transparency_threshold, 0.0f, 1.0f), t1 = std::clamp(opacity_threshold, t0 + 1e-4f, 1.0f);
    uint8_t* p = img.data();
    for (size_t i = 0; i < img.size_bytes(); i += 4) {
        float v[3] = {p[i] / 255.0f, p[i + 1] / 255.0f, p[i + 2] / 255.0f};
        // How far each channel sits from the reference color, as a fraction of
        // the room it has on that side; the largest fraction is the alpha needed.
        float a = 0.0f;
        for (int k = 0; k < 3; ++k) {
            float r = 0.0f;
            if (v[k] > c[k]) r = (1.0f - c[k]) > 1e-6f ? (v[k] - c[k]) / (1.0f - c[k]) : 1.0f;
            else if (v[k] < c[k]) r = c[k] > 1e-6f ? (c[k] - v[k]) / c[k] : 1.0f;
            a = std::max(a, r);
        }
        float alpha = a <= t0 ? 0.0f : a >= t1 ? 1.0f : (a - t0) / (t1 - t0);
        if (alpha <= 0.0f) { p[i + 3] = 0; continue; }
        for (int k = 0; k < 3; ++k) {
            const float q = (v[k] - c[k]) / alpha + c[k];
            p[i + k] = static_cast<uint8_t>(std::clamp(q, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
        p[i + 3] = static_cast<uint8_t>(std::clamp(alpha * (p[i + 3] / 255.0f), 0.0f, 1.0f) * 255.0f + 0.5f);
    }
}

void Stroke::add_point(float x, float y, float pressure) {
    if (!has_last_) {
        apply_pressure(pressure);
        stamp(x, y);
        has_last_ = true;
        last_x_ = x;
        last_y_ = y;
        last_pressure_ = pressure;
        return;
    }
    const float dx = x - last_x_, dy = y - last_y_;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len <= 0.0f) { last_pressure_ = pressure; return; }
    // Pressure ramps from the previous point to this one; spacing follows the size.
    float t = std::max(brush_.size * size_scale_ * brush_.step, 0.5f) - carry_;
    float spacing = 0.5f;
    while (t <= len) {
        apply_pressure(last_pressure_ + (pressure - last_pressure_) * (t / len));
        stamp(last_x_ + dx * (t / len), last_y_ + dy * (t / len));
        spacing = std::max(brush_.size * size_scale_ * brush_.step, 0.5f);
        t += spacing;
    }
    carry_ = len - (t - spacing);
    last_x_ = x;
    last_y_ = y;
    last_pressure_ = pressure;
}

Rect Stroke::render(Image& dst) {
    const Rect r = pending_;
    pending_ = {};
    if (r.empty()) return r;
    const int w = base_.width();
    const float op = std::clamp(brush_.opacity, 0.0f, 1.0f);
    for (int y = r.y0; y < r.y1; ++y) {
        for (int x = r.x0; x < r.x1; ++x) {
            const size_t i = static_cast<size_t>(y) * w + x;
            float m = mask_[i] * op;
            if (clip_) m *= clip_->data()[i] / 255.0f;
            const uint8_t* b = base_.data() + i * 4;
            uint8_t* d = dst.data() + i * 4;
            if (m <= 0.0f) {
                std::memcpy(d, b, 4);
                continue;
            }
            if (mode_ == StrokeMode::Erase) {
                std::memcpy(d, b, 3);
                d[3] = static_cast<uint8_t>(b[3] * (1.0f - m) + 0.5f);
            } else if (mode_ == StrokeMode::Heal) {
                if (!heal_.empty()) blend_over(dst, x, y, heal_.get(x, y), m);
            } else if (mode_ == StrokeMode::Clone) {
                std::memcpy(d, b, 4);
                const int sx = x + clone_ox_, sy = y + clone_oy_;
                if (clone_ && sx >= 0 && sy >= 0 && sx < clone_->width() && sy < clone_->height())
                    blend_over(dst, x, y, clone_->get(sx, sy), m);
            } else if (mode_ == StrokeMode::Filter) {
                const Color before{b[0], b[1], b[2], b[3]};
                const Color after = area_filter_ ? area_filter_(base_, x, y) : filter_ ? filter_(before) : before;
                d[0] = static_cast<uint8_t>(b[0] + (after.r - b[0]) * m + 0.5f);
                d[1] = static_cast<uint8_t>(b[1] + (after.g - b[1]) * m + 0.5f);
                d[2] = static_cast<uint8_t>(b[2] + (after.b - b[2]) * m + 0.5f);
                d[3] = static_cast<uint8_t>(b[3] + (after.a - b[3]) * m + 0.5f);
            } else {
                std::memcpy(d, b, 4);
                blend_over(dst, x, y, color_, m);
            }
        }
    }
    return r;
}

// --- Flood fill --------------------------------------------------------

Rect flood_fill(Image& img, int x, int y, Color color, int tolerance, float opacity, const Mask* clip) {
    const int w = img.width(), h = img.height();
    if (x < 0 || y < 0 || x >= w || y >= h) return {};
    if (clip && clip->empty()) clip = nullptr;
    if (clip && clip->at(x, y) == 0) return {};
    const Color seed = img.get(x, y);
    auto matches = [&](int px, int py) {
        const Color c = img.get(px, py);
        const int d = std::max({std::abs(c.r - seed.r), std::abs(c.g - seed.g),
                                std::abs(c.b - seed.b), std::abs(c.a - seed.a)});
        return d <= tolerance;
    };

    // Two passes: find the region first (so blending doesn't change what
    // "matches" mid-fill), then paint it.
    std::vector<uint8_t> in(static_cast<size_t>(w) * h, 0);
    std::vector<std::pair<int, int>> stack{{x, y}};
    in[static_cast<size_t>(y) * w + x] = 1;
    Rect bounds{x, y, x + 1, y + 1};
    while (!stack.empty()) {
        auto [px, py] = stack.back();
        stack.pop_back();
        // Scanline: walk left and right from (px,py).
        int lx = px;
        while (lx > 0 && !in[static_cast<size_t>(py) * w + lx - 1] && matches(lx - 1, py)) --lx;
        int rx = px;
        while (rx + 1 < w && !in[static_cast<size_t>(py) * w + rx + 1] && matches(rx + 1, py)) ++rx;
        for (int i = lx; i <= rx; ++i) in[static_cast<size_t>(py) * w + i] = 1;
        bounds = bounds.united({lx, py, rx + 1, py + 1});
        for (int ny : {py - 1, py + 1}) {
            if (ny < 0 || ny >= h) continue;
            bool run = false;
            for (int i = lx; i <= rx; ++i) {
                const size_t idx = static_cast<size_t>(ny) * w + i;
                if (!in[idx] && matches(i, ny)) {
                    if (!run) { stack.emplace_back(i, ny); run = true; }
                } else {
                    run = false;
                }
            }
        }
    }
    for (int py = bounds.y0; py < bounds.y1; ++py)
        for (int px = bounds.x0; px < bounds.x1; ++px)
            if (in[static_cast<size_t>(py) * w + px])
                blend_over(img, px, py, color, opacity * (clip ? clip->at(px, py) / 255.0f : 1.0f));
    return bounds;
}

void paint_mask(Image& dst, const Mask& shape, Color color, const Mask* clip) {
    if (clip && clip->empty()) clip = nullptr;
    const raster::Rect b = shape.bounds();
    for (int y = b.y0; y < b.y1; ++y)
        for (int x = b.x0; x < b.x1; ++x) {
            float cov = shape.at(x, y) / 255.0f;
            if (clip) cov *= clip->at(x, y) / 255.0f;
            if (cov > 0.0f) blend_over(dst, x, y, color, cov);
        }
}

void apply_through_mask(Image& dst, const Image& before, const Mask& mask) {
    if (mask.empty()) return;
    const size_t n = static_cast<size_t>(dst.width()) * dst.height();
    uint8_t* d = dst.data();
    const uint8_t* b = before.data();
    const uint8_t* m = mask.data();
    for (size_t i = 0; i < n; ++i) {
        const int k = m[i];
        if (k == 255) continue;
        for (int c = 0; c < 4; ++c) {
            const int v = (d[i * 4 + c] * k + b[i * 4 + c] * (255 - k) + 127) / 255;
            d[i * 4 + c] = static_cast<uint8_t>(v);
        }
    }
}

void restore_clear_pixels(Image& dst, const Image& before) {
    if (dst.width() != before.width() || dst.height() != before.height()) return;
    uint8_t* d = dst.data();
    const uint8_t* b = before.data();
    for (size_t i = 0; i < dst.size_bytes(); i += 4)
        if (b[i + 3] == 0) std::memcpy(d + i, b + i, 4);
}

// --- Whole-image ops ---------------------------------------------------

void grayscale(Image& img) {
    uint8_t* p = img.data();
    const size_t n = img.size_bytes();
    for (size_t i = 0; i < n; i += 4) {
        // Rec.601 luma, matching the original's Grayscale command.
        const int y = (p[i] * 299 + p[i + 1] * 587 + p[i + 2] * 114 + 500) / 1000;
        p[i] = p[i + 1] = p[i + 2] = static_cast<uint8_t>(y);
    }
}

void brightness_contrast(Image& img, int brightness, int contrast) {
    // Contrast scales about mid-gray; brightness is a plain offset.
    const float c = std::clamp(contrast, -100, 100) / 100.0f;
    const float k = c >= 0.0f ? 1.0f / std::max(1.0f - c, 0.01f) : 1.0f + c;
    uint8_t lut[256];
    for (int i = 0; i < 256; ++i) {
        float v = (i - 128) * k + 128 + brightness;
        lut[i] = static_cast<uint8_t>(std::clamp(v, 0.0f, 255.0f) + 0.5f);
    }
    uint8_t* p = img.data();
    const size_t n = img.size_bytes();
    for (size_t i = 0; i < n; i += 4) {
        p[i] = lut[p[i]];
        p[i + 1] = lut[p[i + 1]];
        p[i + 2] = lut[p[i + 2]];
    }
}

void gaussian_blur(Image& img, float radius) {
    const int w = img.width(), h = img.height();
    if (radius <= 0.0f || w == 0 || h == 0) return;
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

    // Blur premultiplied so transparent pixels don't bleed their color in.
    // Premultiply into a per-worker row buffer during the horizontal pass to
    // avoid allocating a second full-image float buffer, then run the vertical
    // pass row-major so every tap is a contiguous vector FMA across the row.
    const size_t stride = static_cast<size_t>(w) * 4;
    std::unique_ptr<float[]> tmp_buf(new float[static_cast<size_t>(h) * stride]);
    float* tmp = tmp_buf.get();
    const uint8_t* src = img.data();
    const size_t per_row = static_cast<size_t>(w) * static_cast<size_t>(2 * extent + 1);
    const int left_end = std::min(extent, w);
    const int right_start = std::max(left_end, w - extent);

    parallel::rows(h, per_row, [&](int y0, int y1) {
        std::vector<float> row_pre(stride);
        float* rp = row_pre.data();
        for (int y = y0; y < y1; ++y) {
            const uint8_t* srow = src + static_cast<size_t>(y) * stride;
            for (int x = 0; x < w; ++x) {
                const uint8_t* s = srow + static_cast<size_t>(x) * 4;
                float* p = rp + static_cast<size_t>(x) * 4;
                const float a = s[3] * (1.0f / 255.0f);
                p[0] = s[0] * a;
                p[1] = s[1] * a;
                p[2] = s[2] * a;
                p[3] = static_cast<float>(s[3]);
            }
            float* drow = tmp + static_cast<size_t>(y) * stride;
            auto blur_border = [&](int x) {
                const float* c = rp + static_cast<size_t>(x) * 4;
                float a0 = c[0] * k0, a1 = c[1] * k0, a2 = c[2] * k0, a3 = c[3] * k0;
                for (int k = 1; k <= extent; ++k) {
                    const float kw = hk[static_cast<size_t>(k)];
                    const float* l = rp + static_cast<size_t>(std::max(0, x - k)) * 4;
                    const float* r = rp + static_cast<size_t>(std::min(w - 1, x + k)) * 4;
                    a0 += (l[0] + r[0]) * kw;
                    a1 += (l[1] + r[1]) * kw;
                    a2 += (l[2] + r[2]) * kw;
                    a3 += (l[3] + r[3]) * kw;
                }
                float* d = drow + static_cast<size_t>(x) * 4;
                d[0] = a0; d[1] = a1; d[2] = a2; d[3] = a3;
            };
            for (int x = 0; x < left_end; ++x) blur_border(x);
            if (left_end < right_start) {
                constexpr size_t kTile = 512;
                float acc[kTile];
                const size_t i0 = static_cast<size_t>(left_end) * 4;
                const size_t total = static_cast<size_t>(right_start - left_end) * 4;
                for (size_t base = 0; base < total; base += kTile) {
                    const size_t len = std::min(kTile, total - base);
                    const float* c_in = rp + i0 + base;
                    for (size_t i = 0; i < len; ++i) acc[i] = c_in[i] * k0;
                    int k = 1;
                    for (; k + 3 <= extent; k += 4) {
                        const float w0 = hk[static_cast<size_t>(k)];
                        const float w1 = hk[static_cast<size_t>(k + 1)];
                        const float w2 = hk[static_cast<size_t>(k + 2)];
                        const float w3 = hk[static_cast<size_t>(k + 3)];
                        const size_t off = static_cast<size_t>(k) * 4;
                        const float* l0 = c_in - off;      const float* r0 = c_in + off;
                        const float* l1 = l0 - 4;          const float* r1 = r0 + 4;
                        const float* l2 = l0 - 8;          const float* r2 = r0 + 8;
                        const float* l3 = l0 - 12;         const float* r3 = r0 + 12;
                        for (size_t i = 0; i < len; ++i)
                            acc[i] += (l0[i] + r0[i]) * w0 + (l1[i] + r1[i]) * w1
                                    + (l2[i] + r2[i]) * w2 + (l3[i] + r3[i]) * w3;
                    }
                    for (; k <= extent; ++k) {
                        const float kw = hk[static_cast<size_t>(k)];
                        const size_t off = static_cast<size_t>(k) * 4;
                        const float* l = c_in - off;
                        const float* r = c_in + off;
                        for (size_t i = 0; i < len; ++i) acc[i] += (l[i] + r[i]) * kw;
                    }
                    float* dst_in = drow + i0 + base;
                    for (size_t i = 0; i < len; ++i) dst_in[i] = acc[i];
                }
            }
            for (int x = right_start; x < w; ++x) blur_border(x);
        }
    });

    uint8_t* out = img.data();
    parallel::rows(h, per_row, [&](int y0, int y1) {
        constexpr size_t kTile = 512;
        float acc[kTile];
        for (int y = y0; y < y1; ++y) {
            const float* crow = tmp + static_cast<size_t>(y) * stride;
            uint8_t* drow = out + static_cast<size_t>(y) * stride;
            for (size_t base = 0; base < stride; base += kTile) {
                const size_t len = std::min(kTile, stride - base);
                const float* ctile = crow + base;
                for (size_t i = 0; i < len; ++i) acc[i] = ctile[i] * k0;
                int k = 1;
                for (; k + 3 <= extent; k += 4) {
                    const float w0 = hk[static_cast<size_t>(k)];
                    const float w1 = hk[static_cast<size_t>(k + 1)];
                    const float w2 = hk[static_cast<size_t>(k + 2)];
                    const float w3 = hk[static_cast<size_t>(k + 3)];
                    const float* a0 = tmp + static_cast<size_t>(std::max(0, y - k)) * stride + base;
                    const float* b0 = tmp + static_cast<size_t>(std::min(h - 1, y + k)) * stride + base;
                    const float* a1 = tmp + static_cast<size_t>(std::max(0, y - k - 1)) * stride + base;
                    const float* b1 = tmp + static_cast<size_t>(std::min(h - 1, y + k + 1)) * stride + base;
                    const float* a2 = tmp + static_cast<size_t>(std::max(0, y - k - 2)) * stride + base;
                    const float* b2 = tmp + static_cast<size_t>(std::min(h - 1, y + k + 2)) * stride + base;
                    const float* a3 = tmp + static_cast<size_t>(std::max(0, y - k - 3)) * stride + base;
                    const float* b3 = tmp + static_cast<size_t>(std::min(h - 1, y + k + 3)) * stride + base;
                    for (size_t i = 0; i < len; ++i)
                        acc[i] += (a0[i] + b0[i]) * w0 + (a1[i] + b1[i]) * w1
                                + (a2[i] + b2[i]) * w2 + (a3[i] + b3[i]) * w3;
                }
                for (; k <= extent; ++k) {
                    const float kw = hk[static_cast<size_t>(k)];
                    const float* r0 = tmp + static_cast<size_t>(std::max(0, y - k)) * stride + base;
                    const float* r1 = tmp + static_cast<size_t>(std::min(h - 1, y + k)) * stride + base;
                    for (size_t i = 0; i < len; ++i) acc[i] += (r0[i] + r1[i]) * kw;
                }
                uint8_t* dtile = drow + base;
                for (size_t i = 0; i < len; i += 4) {
                    const float a_val = acc[i + 3];
                    if (a_val > 0.0f) {
                        const float inv_a = 255.0f / a_val;
                        dtile[i + 0] = static_cast<uint8_t>(std::clamp(acc[i + 0] * inv_a, 0.0f, 255.0f) + 0.5f);
                        dtile[i + 1] = static_cast<uint8_t>(std::clamp(acc[i + 1] * inv_a, 0.0f, 255.0f) + 0.5f);
                        dtile[i + 2] = static_cast<uint8_t>(std::clamp(acc[i + 2] * inv_a, 0.0f, 255.0f) + 0.5f);
                    } else {
                        dtile[i + 0] = dtile[i + 1] = dtile[i + 2] = 0;
                    }
                    dtile[i + 3] = static_cast<uint8_t>(std::clamp(a_val, 0.0f, 255.0f) + 0.5f);
                }
            }
        }
    });
}

// Separable box blur on all four channels. Straight-alpha blur is not
// color-correct at transparent edges; premultiplied comes later.
void box_blur(Image& img, int radius) {
    const int w = img.width(), h = img.height(), r = std::max(0, radius);
    if (r == 0 || w == 0 || h == 0) return;

    // A running sum: each step adds the sample entering the window and drops
    // the one leaving it, so the cost per pixel does not grow with the
    // radius. Out-of-range samples clamp to the edge, which is what the
    // straightforward version did by clamping its index, so the result is
    // identical to the byte.
    const int span = 2 * r + 1;
    const bool fast_div = span <= 65535;
    const uint64_t mul = fast_div
        ? ((uint64_t{1} << 40) + static_cast<uint32_t>(span) - 1) / static_cast<uint32_t>(span)
        : 0;
    const size_t stride = static_cast<size_t>(w) * 4;
    std::unique_ptr<uint8_t[]> tmp_buf(new uint8_t[img.size_bytes()]);
    const uint8_t* src = img.data();
    uint8_t* mid = tmp_buf.get();

    const int left_end = std::min(r, w);
    const int right_start = std::max(left_end, w - r - 1);

    auto run_h = [&](auto div_fn) {
        parallel::rows(h, stride, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                const uint8_t* row = src + static_cast<size_t>(y) * stride;
                uint8_t* out = mid + static_cast<size_t>(y) * stride;
                int sum[4] = {0, 0, 0, 0};
                for (int k = -r; k <= r; ++k) {
                    const uint8_t* s = row + static_cast<size_t>(std::clamp(k, 0, w - 1)) * 4;
                    for (int c = 0; c < 4; ++c) sum[c] += s[c];
                }
                for (int x = 0; x < left_end; ++x) {
                    for (int c = 0; c < 4; ++c) out[static_cast<size_t>(x) * 4 + c] = div_fn(sum[c]);
                    const uint8_t* add = row + static_cast<size_t>(std::min(x + r + 1, w - 1)) * 4;
                    const uint8_t* drop = row;
                    for (int c = 0; c < 4; ++c) sum[c] += add[c] - drop[c];
                }
                for (int x = left_end; x < right_start; ++x) {
                    for (int c = 0; c < 4; ++c) out[static_cast<size_t>(x) * 4 + c] = div_fn(sum[c]);
                    const uint8_t* add = row + static_cast<size_t>(x + r + 1) * 4;
                    const uint8_t* drop = row + static_cast<size_t>(x - r) * 4;
                    for (int c = 0; c < 4; ++c) sum[c] += add[c] - drop[c];
                }
                for (int x = right_start; x < w; ++x) {
                    for (int c = 0; c < 4; ++c) out[static_cast<size_t>(x) * 4 + c] = div_fn(sum[c]);
                    const uint8_t* add = row + static_cast<size_t>(std::min(x + r + 1, w - 1)) * 4;
                    const uint8_t* drop = row + static_cast<size_t>(std::max(x - r, 0)) * 4;
                    for (int c = 0; c < 4; ++c) sum[c] += add[c] - drop[c];
                }
            }
        });
    };

    // Row-major vertical pass: each band keeps a contiguous w*4 running sum
    // row in cache and streams sequentially through `mid` and `out_img`.
    uint8_t* out_img = img.data();
    auto run_v = [&](auto div_fn) {
        parallel::rows(h, stride, [&](int y0, int y1) {
            std::vector<int32_t> col_sum(stride, 0);
            int32_t* cs = col_sum.data();
            for (int k = -r; k <= r; ++k) {
                const uint8_t* row = mid + static_cast<size_t>(std::clamp(y0 + k, 0, h - 1)) * stride;
                for (size_t i = 0; i < stride; ++i) cs[i] += row[i];
            }
            for (int y = y0; y < y1; ++y) {
                uint8_t* dst = out_img + static_cast<size_t>(y) * stride;
                for (size_t i = 0; i < stride; ++i) dst[i] = div_fn(cs[i]);
                if (y + 1 < y1) {
                    const uint8_t* add = mid + static_cast<size_t>(std::min(y + r + 1, h - 1)) * stride;
                    const uint8_t* drop = mid + static_cast<size_t>(std::max(y - r, 0)) * stride;
                    for (size_t i = 0; i < stride; ++i) cs[i] += static_cast<int32_t>(add[i]) - static_cast<int32_t>(drop[i]);
                }
            }
        });
    };

    if (fast_div) {
        auto div_fast = [mul](int32_t s) -> uint8_t {
            return static_cast<uint8_t>((static_cast<uint64_t>(s) * mul) >> 40);
        };
        run_h(div_fast);
        run_v(div_fast);
    } else {
        auto div_slow = [span](int32_t s) -> uint8_t { return static_cast<uint8_t>(s / span); };
        run_h(div_slow);
        run_v(div_slow);
    }
}

void flip_vertical(Image& img) {
    const int w = img.width(), h = img.height();
    const size_t row = static_cast<size_t>(w) * 4;
    std::vector<uint8_t> tmp(row);
    for (int y = 0; y < h / 2; ++y) {
        uint8_t* a = img.data() + y * row;
        uint8_t* b = img.data() + (h - 1 - y) * row;
        std::memcpy(tmp.data(), a, row);
        std::memcpy(a, b, row);
        std::memcpy(b, tmp.data(), row);
    }
}

void mirror_horizontal(Image& img) {
    const int w = img.width(), h = img.height();
    for (int y = 0; y < h; ++y) {
        uint8_t* r = img.data() + static_cast<size_t>(y) * w * 4;
        for (int x = 0; x < w / 2; ++x) {
            uint8_t* a = r + x * 4;
            uint8_t* b = r + (w - 1 - x) * 4;
            for (int c = 0; c < 4; ++c) std::swap(a[c], b[c]);
        }
    }
}

}  // namespace firn::raster

// --- Geometry -----------------------------------------------------------
namespace firn::raster {
namespace {

float catmull_rom(float x) {
    x = std::abs(x);
    if (x < 1.0f) return 1.5f * x * x * x - 2.5f * x * x + 1.0f;
    if (x < 2.0f) return -0.5f * x * x * x + 2.5f * x * x - 4.0f * x + 2.0f;
    return 0.0f;
}
float triangle(float x) { x = std::abs(x); return x < 1.0f ? 1.0f - x : 0.0f; }

// Precomputed per-output-pixel taps for a 1-D pass.
// sinc(x) windowed by sinc(x/3): the sharpest of the three, with a little
// ringing either side of a hard edge.
float lanczos3(float x) {
    x = std::abs(x);
    if (x < 1e-6f) return 1.0f;
    if (x >= 3.0f) return 0.0f;
    const float pix = 3.14159265358979f * x;
    return 3.0f * std::sin(pix) * std::sin(pix / 3.0f) / (pix * pix);
}

// Mitchell-Netravali with B = C = 1/3: no ringing, slightly soft.
float mitchell(float x) {
    x = std::abs(x);
    const float b = 1.0f / 3.0f, c = 1.0f / 3.0f;
    const float x2 = x * x, x3 = x2 * x;
    if (x < 1.0f)
        return ((12 - 9 * b - 6 * c) * x3 + (-18 + 12 * b + 6 * c) * x2 + (6 - 2 * b)) / 6.0f;
    if (x < 2.0f)
        return ((-b - 6 * c) * x3 + (6 * b + 30 * c) * x2 + (-12 * b - 48 * c) * x + (8 * b + 24 * c)) / 6.0f;
    return 0.0f;
}

struct Taps {
    std::vector<int> start;       // first source index per output index
    std::vector<int> count;       // number of taps
    std::vector<float> weights;   // count taps per output, normalized
    int max_count = 0;
};

Taps make_taps(int src_n, int dst_n, Filter filter) {
    Taps t;
    const float scale = static_cast<float>(src_n) / dst_n;
    const float blur = std::max(1.0f, scale);  // widen support when shrinking
    const float support = (filter == Filter::Lanczos ? 3.0f
                           : filter == Filter::Bicubic || filter == Filter::Mitchell ? 2.0f
                           : filter == Filter::Bilinear ? 1.0f : 0.5f) * blur;
    t.start.resize(dst_n); t.count.resize(dst_n);
    std::vector<float> w;
    for (int i = 0; i < dst_n; ++i) {
        const float center = (i + 0.5f) * scale;
        int lo = static_cast<int>(std::floor(center - support)), hi = static_cast<int>(std::ceil(center + support));
        lo = std::max(lo, 0); hi = std::min(hi, src_n - 1);
        if (hi < lo) { lo = hi = std::clamp(static_cast<int>(center), 0, src_n - 1); }
        float sum = 0.0f;
        w.clear();
        for (int j = lo; j <= hi; ++j) {
            const float x = ((j + 0.5f) - center) / blur;
            float k;
            if (filter == Filter::Bicubic) k = catmull_rom(x);
            else if (filter == Filter::Lanczos) k = lanczos3(x);
            else if (filter == Filter::Mitchell) k = mitchell(x);
            else if (filter == Filter::Bilinear) k = triangle(x);
            else k = std::abs(x) < 0.5f ? 1.0f : 0.0f;
            w.push_back(k);
            sum += k;
        }
        if (sum == 0.0f) {  // nearest: pick the closest tap
            int best = std::clamp(static_cast<int>(center), lo, hi);
            std::fill(w.begin(), w.end(), 0.0f);
            w[best - lo] = 1.0f;
            sum = 1.0f;
        }
        t.start[i] = lo; t.count[i] = hi - lo + 1;
        t.max_count = std::max(t.max_count, t.count[i]);
        for (float v : w) t.weights.push_back(v / sum);
    }
    return t;
}

}  // namespace

Image resample_edge_directed(const Image& src, int w, int h);

Image resample(const Image& src, int w, int h, Filter filter) {
    if (filter == Filter::Smart) {
        const bool shrinking = w < src.width() || h < src.height();
        const bool big_enlargement = w >= src.width() * 2 && h >= src.height() * 2;
        filter = shrinking || !big_enlargement ? Filter::Lanczos : Filter::EdgeDirected;
    }
    if (filter == Filter::EdgeDirected) {
        // Only enlargement benefits; shrinking wants the area average.
        if (w > src.width() && h > src.height()) return resample_edge_directed(src, w, h);
        filter = Filter::Bicubic;
    }
    const int sw = src.width(), sh = src.height();
    if (w <= 0 || h <= 0 || sw == 0 || sh == 0) return Image(std::max(w, 0), std::max(h, 0));
    // Horizontal pass: sw x sh -> w x sh. Premultiply each source row into a
    // per-worker row buffer so we avoid a full-image float premultiply buffer.
    const Taps tx = make_taps(sw, w, filter);
    const size_t sstride = static_cast<size_t>(sw) * 4;
    const size_t dstride = static_cast<size_t>(w) * 4;
    std::unique_ptr<float[]> mid_buf(new float[static_cast<size_t>(sh) * dstride]);
    float* mid = mid_buf.get();
    const uint8_t* src_data = src.data();
    parallel::rows(sh, dstride * static_cast<size_t>(std::max(1, tx.max_count)), [&](int y0, int y1) {
        std::vector<float> row_pre(sstride);
        float* rp = row_pre.data();
        for (int y = y0; y < y1; ++y) {
            const uint8_t* srow = src_data + static_cast<size_t>(y) * sstride;
            for (int x = 0; x < sw; ++x) {
                const uint8_t* s = srow + static_cast<size_t>(x) * 4;
                float* p = rp + static_cast<size_t>(x) * 4;
                const float a = s[3] * (1.0f / 255.0f);
                p[0] = s[0] * a; p[1] = s[1] * a; p[2] = s[2] * a; p[3] = static_cast<float>(s[3]);
            }
            float* drow = mid + static_cast<size_t>(y) * dstride;
            size_t wi = 0;
            for (int x = 0; x < w; ++x) {
                const int cnt = tx.count[static_cast<size_t>(x)];
                const float* s = rp + static_cast<size_t>(tx.start[static_cast<size_t>(x)]) * 4;
                float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
                for (int k = 0; k < cnt; ++k, ++wi, s += 4) {
                    const float wt = tx.weights[wi];
                    a0 += s[0] * wt; a1 += s[1] * wt; a2 += s[2] * wt; a3 += s[3] * wt;
                }
                float* d = drow + static_cast<size_t>(x) * 4;
                d[0] = a0; d[1] = a1; d[2] = a2; d[3] = a3;
            }
        }
    });
    // Vertical pass: w x sh -> w x h, row-major so each tap streams
    // contiguously across the row into a cache-resident accumulator.
    const Taps ty = make_taps(sh, h, filter);
    std::vector<size_t> row_offset(static_cast<size_t>(h) + 1, 0);
    for (int y = 0; y < h; ++y) row_offset[static_cast<size_t>(y) + 1] = row_offset[static_cast<size_t>(y)] + static_cast<size_t>(ty.count[static_cast<size_t>(y)]);
    Image out(w, h);
    uint8_t* out_data = out.data();
    parallel::rows(h, dstride * static_cast<size_t>(std::max(1, ty.max_count)), [&](int y0, int y1) {
        std::vector<float> acc_buf(dstride);
        float* acc = acc_buf.data();
        for (int y = y0; y < y1; ++y) {
            const int y_start = ty.start[static_cast<size_t>(y)];
            const int y_cnt = ty.count[static_cast<size_t>(y)];
            const size_t wi0 = row_offset[static_cast<size_t>(y)];
            const float* r0 = mid + static_cast<size_t>(y_start) * dstride;
            const float w0 = ty.weights[wi0];
            for (size_t i = 0; i < dstride; ++i) acc[i] = r0[i] * w0;
            for (int k = 1; k < y_cnt; ++k) {
                const float* rk = mid + static_cast<size_t>(y_start + k) * dstride;
                const float wt = ty.weights[wi0 + static_cast<size_t>(k)];
                for (size_t i = 0; i < dstride; ++i) acc[i] += rk[i] * wt;
            }
            uint8_t* drow = out_data + static_cast<size_t>(y) * dstride;
            for (int x = 0; x < w; ++x) {
                const float* p = acc + static_cast<size_t>(x) * 4;
                uint8_t* d = drow + static_cast<size_t>(x) * 4;
                const float a = std::clamp(p[3], 0.0f, 255.0f);
                if (a > 0.0f) {
                    const float inv_a = 255.0f / a;
                    d[0] = static_cast<uint8_t>(std::clamp(p[0] * inv_a, 0.0f, 255.0f) + 0.5f);
                    d[1] = static_cast<uint8_t>(std::clamp(p[1] * inv_a, 0.0f, 255.0f) + 0.5f);
                    d[2] = static_cast<uint8_t>(std::clamp(p[2] * inv_a, 0.0f, 255.0f) + 0.5f);
                } else {
                    d[0] = d[1] = d[2] = 0;
                }
                d[3] = static_cast<uint8_t>(a + 0.5f);
            }
        }
    });
    return out;
}

void resample_mask(const uint8_t* src, int sw, int sh, uint8_t* dst, int dw, int dh) {
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    const Taps tx = make_taps(sw, dw, Filter::Bilinear);
    std::unique_ptr<float[]> mid_buf(new float[static_cast<size_t>(dw) * static_cast<size_t>(sh)]);
    float* mid = mid_buf.get();
    parallel::rows(sh, static_cast<size_t>(dw) * static_cast<size_t>(std::max(1, tx.max_count)), [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const uint8_t* srow = src + static_cast<size_t>(y) * static_cast<size_t>(sw);
            float* drow = mid + static_cast<size_t>(y) * static_cast<size_t>(dw);
            size_t wi = 0;
            for (int x = 0; x < dw; ++x) {
                const int cnt = tx.count[static_cast<size_t>(x)];
                const uint8_t* s = srow + tx.start[static_cast<size_t>(x)];
                float acc = 0.0f;
                for (int k = 0; k < cnt; ++k, ++wi) acc += static_cast<float>(s[k]) * tx.weights[wi];
                drow[x] = acc;
            }
        }
    });
    const Taps ty = make_taps(sh, dh, Filter::Bilinear);
    std::vector<size_t> row_offset(static_cast<size_t>(dh) + 1, 0);
    for (int y = 0; y < dh; ++y) row_offset[static_cast<size_t>(y) + 1] = row_offset[static_cast<size_t>(y)] + static_cast<size_t>(ty.count[static_cast<size_t>(y)]);
    parallel::rows(dh, static_cast<size_t>(dw) * static_cast<size_t>(std::max(1, ty.max_count)), [&](int y0, int y1) {
        std::vector<float> acc_buf(static_cast<size_t>(dw));
        float* acc = acc_buf.data();
        for (int y = y0; y < y1; ++y) {
            const int y_start = ty.start[static_cast<size_t>(y)];
            const int y_cnt = ty.count[static_cast<size_t>(y)];
            const size_t wi0 = row_offset[static_cast<size_t>(y)];
            const float* r0 = mid + static_cast<size_t>(y_start) * static_cast<size_t>(dw);
            const float w0 = ty.weights[wi0];
            for (int x = 0; x < dw; ++x) acc[x] = r0[x] * w0;
            for (int k = 1; k < y_cnt; ++k) {
                const float* rk = mid + static_cast<size_t>(y_start + k) * static_cast<size_t>(dw);
                const float wt = ty.weights[wi0 + static_cast<size_t>(k)];
                for (int x = 0; x < dw; ++x) acc[x] += rk[x] * wt;
            }
            uint8_t* drow = dst + static_cast<size_t>(y) * static_cast<size_t>(dw);
            for (int x = 0; x < dw; ++x) drow[x] = static_cast<uint8_t>(std::clamp(acc[x], 0.0f, 255.0f) + 0.5f);
        }
    });
}

Image shifted(const Image& src, int dx, int dy) {
    return crop(src, {-dx, -dy, src.width() - dx, src.height() - dy});
}

Image crop(const Image& src, Rect r) {
    const int w = r.x1 - r.x0, h = r.y1 - r.y0;
    if (w <= 0 || h <= 0) return Image();
    Image out(w, h, {0, 0, 0, 0});
    const Rect c = r.clipped(src.width(), src.height());
    for (int y = c.y0; y < c.y1; ++y)
        std::memcpy(out.data() + (static_cast<size_t>(y - r.y0) * w + (c.x0 - r.x0)) * 4,
                    src.data() + (static_cast<size_t>(y) * src.width() + c.x0) * 4, static_cast<size_t>(c.x1 - c.x0) * 4);
    return out;
}

Image rotate_quarter(const Image& src, int quarter_turns) {
    const int q = ((quarter_turns % 4) + 4) % 4;
    const int sw = src.width(), sh = src.height();
    if (q == 0) return src;
    if (q == 2) {
        Image out = src;
        flip_vertical(out);
        mirror_horizontal(out);
        return out;
    }
    Image out(sh, sw);
    for (int y = 0; y < sh; ++y)
        for (int x = 0; x < sw; ++x) {
            const int dx = q == 1 ? sh - 1 - y : y;
            const int dy = q == 1 ? x : sw - 1 - x;
            std::memcpy(out.data() + (static_cast<size_t>(dy) * sh + dx) * 4, src.data() + (static_cast<size_t>(y) * sw + x) * 4, 4);
        }
    return out;
}

void rotated_size(int w, int h, float degrees, int* out_w, int* out_h) {
    const float rad = degrees * 3.14159265358979f / 180.0f;
    const float c = std::abs(std::cos(rad)), s = std::abs(std::sin(rad));
    *out_w = std::max(1, static_cast<int>(std::ceil(w * c + h * s - 1e-3f)));
    *out_h = std::max(1, static_cast<int>(std::ceil(w * s + h * c - 1e-3f)));
}

Image rotate(const Image& src, float degrees) {
    const int sw = src.width(), sh = src.height();
    int w, h;
    rotated_size(sw, sh, degrees, &w, &h);
    const float rad = degrees * 3.14159265358979f / 180.0f;
    const float cs = std::cos(rad), sn = std::sin(rad);
    const float cx = sw * 0.5f, cy = sh * 0.5f, ox = w * 0.5f, oy = h * 0.5f;
    Image out(w, h, {0, 0, 0, 0});
    auto sample = [&](float x, float y, float* rgba) {  // premultiplied bilinear
        const int x0 = static_cast<int>(std::floor(x)), y0 = static_cast<int>(std::floor(y));
        const float fx = x - x0, fy = y - y0;
        for (int c = 0; c < 4; ++c) rgba[c] = 0.0f;
        for (int j = 0; j < 2; ++j)
            for (int i = 0; i < 2; ++i) {
                const int px = x0 + i, py = y0 + j;
                if (px < 0 || py < 0 || px >= sw || py >= sh) continue;
                const float wt = (i ? fx : 1 - fx) * (j ? fy : 1 - fy);
                const uint8_t* s = src.data() + (static_cast<size_t>(py) * sw + px) * 4;
                const float a = s[3] / 255.0f;
                rgba[0] += s[0] * a * wt; rgba[1] += s[1] * a * wt; rgba[2] += s[2] * a * wt; rgba[3] += s[3] * wt;
            }
    };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            // Inverse map: rotate the destination point counter-clockwise back to source space.
            const float dx = (x + 0.5f) - ox, dy = (y + 0.5f) - oy;
            const float sx = cx + dx * cs + dy * sn - 0.5f, sy = cy - dx * sn + dy * cs - 0.5f;
            float v[4];
            sample(sx, sy, v);
            uint8_t* d = out.data() + (static_cast<size_t>(y) * w + x) * 4;
            const float a = std::clamp(v[3], 0.0f, 255.0f);
            for (int c = 0; c < 3; ++c) d[c] = a > 0.0f ? static_cast<uint8_t>(std::clamp(v[c] / (a / 255.0f), 0.0f, 255.0f) + 0.5f) : 0;
            d[3] = static_cast<uint8_t>(a + 0.5f);
        }
    return out;
}


// --- Colors and palettes ---------------------------------------------------------

size_t count_colors(const Image& img) {
    std::vector<uint32_t> seen;
    seen.reserve(4096);
    const uint8_t* p = img.data();
    for (size_t i = 0; i < img.size_bytes(); i += 4) {
        if (p[i + 3] == 0) continue;
        seen.push_back(static_cast<uint32_t>(p[i]) << 16 | static_cast<uint32_t>(p[i + 1]) << 8 | p[i + 2]);
    }
    std::sort(seen.begin(), seen.end());
    return static_cast<size_t>(std::unique(seen.begin(), seen.end()) - seen.begin());
}

std::vector<Color> median_cut_palette(const Image& img, int colors) {
    colors = std::clamp(colors, 2, 256);
    // Histogram at 5 bits per channel keeps the boxes manageable.
    std::vector<uint32_t> counts(32 * 32 * 32, 0);
    const uint8_t* p = img.data();
    for (size_t i = 0; i < img.size_bytes(); i += 4)
        if (p[i + 3]) ++counts[(p[i] >> 3) << 10 | (p[i + 1] >> 3) << 5 | (p[i + 2] >> 3)];
    struct Entry { uint8_t r, g, b; uint32_t n; };
    std::vector<Entry> all;
    for (int i = 0; i < 32 * 32 * 32; ++i)
        if (counts[i]) all.push_back({static_cast<uint8_t>(i >> 10), static_cast<uint8_t>((i >> 5) & 31), static_cast<uint8_t>(i & 31), counts[i]});
    if (all.empty()) return {{0, 0, 0, 255}, {255, 255, 255, 255}};
    struct Box { size_t begin, end; };
    std::vector<Box> boxes{{0, all.size()}};
    while (static_cast<int>(boxes.size()) < colors) {
        // Split the box with the largest extent along its longest axis.
        int best = -1, best_axis = 0, best_range = -1;
        for (size_t bi = 0; bi < boxes.size(); ++bi) {
            const Box& b = boxes[bi];
            if (b.end - b.begin < 2) continue;
            int lo[3] = {32, 32, 32}, hi[3] = {-1, -1, -1};
            for (size_t i = b.begin; i < b.end; ++i) {
                const int v[3] = {all[i].r, all[i].g, all[i].b};
                for (int c = 0; c < 3; ++c) { lo[c] = std::min(lo[c], v[c]); hi[c] = std::max(hi[c], v[c]); }
            }
            for (int c = 0; c < 3; ++c) if (hi[c] - lo[c] > best_range) { best_range = hi[c] - lo[c]; best = static_cast<int>(bi); best_axis = c; }
        }
        if (best < 0) break;
        Box b = boxes[static_cast<size_t>(best)];
        std::sort(all.begin() + static_cast<long>(b.begin), all.begin() + static_cast<long>(b.end), [&](const Entry& x, const Entry& y) {
            return best_axis == 0 ? x.r < y.r : best_axis == 1 ? x.g < y.g : x.b < y.b;
        });
        // Median by pixel count.
        uint64_t total = 0, acc = 0;
        for (size_t i = b.begin; i < b.end; ++i) total += all[i].n;
        size_t mid = b.begin + 1;
        for (size_t i = b.begin; i + 1 < b.end; ++i) { acc += all[i].n; if (acc * 2 >= total) { mid = i + 1; break; } }
        boxes[static_cast<size_t>(best)] = {b.begin, mid};
        boxes.push_back({mid, b.end});
    }
    std::vector<Color> out;
    for (const Box& b : boxes) {
        uint64_t r = 0, g = 0, bl = 0, n = 0;
        for (size_t i = b.begin; i < b.end; ++i) { r += (all[i].r * 8 + 4) * static_cast<uint64_t>(all[i].n); g += (all[i].g * 8 + 4) * static_cast<uint64_t>(all[i].n); bl += (all[i].b * 8 + 4) * static_cast<uint64_t>(all[i].n); n += all[i].n; }
        if (n == 0) continue;
        out.push_back({static_cast<uint8_t>(std::min<uint64_t>(255, r / n)), static_cast<uint8_t>(std::min<uint64_t>(255, g / n)), static_cast<uint8_t>(std::min<uint64_t>(255, bl / n)), 255});
    }
    return out;
}

void apply_palette(Image& img, const std::vector<Color>& palette, bool dither) {
    if (palette.empty()) return;
    const int w = img.width(), h = img.height();
    auto nearest = [&](int r, int g, int b) {
        int best = 0, bd = 1 << 30;
        for (size_t i = 0; i < palette.size(); ++i) {
            const int dr = r - palette[i].r, dg = g - palette[i].g, db = b - palette[i].b;
            const int d = dr * dr * 2 + dg * dg * 4 + db * db * 3;
            if (d < bd) { bd = d; best = static_cast<int>(i); }
        }
        return palette[static_cast<size_t>(best)];
    };
    if (!dither) {
        uint8_t* p = img.data();
        for (size_t i = 0; i < img.size_bytes(); i += 4) {
            if (!p[i + 3]) continue;
            const Color c = nearest(p[i], p[i + 1], p[i + 2]);
            p[i] = c.r; p[i + 1] = c.g; p[i + 2] = c.b;
        }
        return;
    }
    // Floyd-Steinberg error diffusion.
    std::vector<float> err(static_cast<size_t>(w + 2) * 2 * 3, 0.0f);
    auto E = [&](int row, int x, int c) -> float& { return err[(static_cast<size_t>(row) * (w + 2) + x + 1) * 3 + c]; };
    for (int y = 0; y < h; ++y) {
        const int cur = y & 1, nxt = cur ^ 1;
        for (int x = -1; x <= w; ++x) for (int c = 0; c < 3; ++c) E(nxt, x, c) = 0.0f;
        for (int x = 0; x < w; ++x) {
            uint8_t* p = img.data() + (static_cast<size_t>(y) * w + x) * 4;
            if (!p[3]) continue;
            int v[3];
            for (int c = 0; c < 3; ++c) v[c] = std::clamp(static_cast<int>(std::lround(p[c] + E(cur, x, c))), 0, 255);
            const Color q = nearest(v[0], v[1], v[2]);
            const int e[3] = {v[0] - q.r, v[1] - q.g, v[2] - q.b};
            p[0] = q.r; p[1] = q.g; p[2] = q.b;
            for (int c = 0; c < 3; ++c) {
                E(cur, x + 1, c) += e[c] * 7.0f / 16.0f;
                E(nxt, x - 1, c) += e[c] * 3.0f / 16.0f;
                E(nxt, x, c) += e[c] * 5.0f / 16.0f;
                E(nxt, x + 1, c) += e[c] * 1.0f / 16.0f;
            }
        }
    }
}

void to_monochrome(Image& img, bool dither) {
    grayscale(img);
    apply_palette(img, {{0, 0, 0, 255}, {255, 255, 255, 255}}, dither);
}

void reduce_bit_depth(Image& img, int r_bits, int g_bits, int b_bits, bool dither) {
    if (img.empty()) return;
    const int bits[3] = {std::clamp(r_bits, 1, 8), std::clamp(g_bits, 1, 8), std::clamp(b_bits, 1, 8)};
    uint8_t lut[3][256];
    for (int c = 0; c < 3; ++c) {
        const int max_q = (1 << bits[c]) - 1;
        for (int v = 0; v < 256; ++v) {
            const int q = (v * max_q + 127) / 255;
            lut[c][v] = static_cast<uint8_t>((q * 255 + max_q / 2) / max_q);
        }
    }
    const int w = img.width(), h = img.height();
    if (!dither) {
        uint8_t* p = img.data();
        const size_t n = img.size_bytes();
        for (size_t i = 0; i < n; i += 4) {
            if (!p[i + 3]) continue;
            p[i + 0] = lut[0][p[i + 0]];
            p[i + 1] = lut[1][p[i + 1]];
            p[i + 2] = lut[2][p[i + 2]];
        }
        return;
    }
    std::vector<float> err(static_cast<size_t>(w + 2) * 2 * 3, 0.0f);
    auto E = [&](int row, int x, int c) -> float& { return err[(static_cast<size_t>(row) * (w + 2) + x + 1) * 3 + c]; };
    for (int y = 0; y < h; ++y) {
        const int cur = y & 1, nxt = cur ^ 1;
        for (int x = -1; x <= w; ++x) for (int c = 0; c < 3; ++c) E(nxt, x, c) = 0.0f;
        for (int x = 0; x < w; ++x) {
            uint8_t* p = img.data() + (static_cast<size_t>(y) * w + x) * 4;
            if (!p[3]) continue;
            for (int c = 0; c < 3; ++c) {
                const int v = std::clamp(static_cast<int>(std::lround(p[c] + E(cur, x, c))), 0, 255);
                const uint8_t q = lut[c][v];
                const int e = v - q;
                p[c] = q;
                E(cur, x + 1, c) += e * 7.0f / 16.0f;
                E(nxt, x - 1, c) += e * 3.0f / 16.0f;
                E(nxt, x, c) += e * 5.0f / 16.0f;
                E(nxt, x + 1, c) += e * 1.0f / 16.0f;
            }
        }
    }
}

namespace {
Image gray_plane(int w, int h) { return Image(w, h, {0, 0, 0, 255}); }
void set_gray(Image& img, int x, int y, int v) { uint8_t* p = img.data() + (static_cast<size_t>(y) * img.width() + x) * 4; p[0] = p[1] = p[2] = static_cast<uint8_t>(std::clamp(v, 0, 255)); p[3] = 255; }
int get_gray(const Image& img, int x, int y) { return img.data()[(static_cast<size_t>(y) * img.width() + x) * 4]; }
}  // namespace

std::vector<Image> split_channels(const Image& img, int mode) {
    const int w = img.width(), h = img.height();
    std::vector<Image> out;
    const int n = mode == 2 ? 4 : 3;
    for (int i = 0; i < n; ++i) out.push_back(gray_plane(w, h));
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const Color c = img.get(x, y);
            if (mode == 0) { set_gray(out[0], x, y, c.r); set_gray(out[1], x, y, c.g); set_gray(out[2], x, y, c.b); }
            else if (mode == 1) {
                const adjust::HSL hsl = adjust::rgb_to_hsl(c.r, c.g, c.b);
                set_gray(out[0], x, y, static_cast<int>(hsl.h / 360.0f * 255.0f + 0.5f));
                set_gray(out[1], x, y, static_cast<int>(hsl.s * 255.0f + 0.5f));
                set_gray(out[2], x, y, static_cast<int>(hsl.l * 255.0f + 0.5f));
            } else {
                const int k = 255 - std::max({c.r, c.g, c.b});
                const int den = 255 - k;
                auto ch = [&](int v) { return den > 0 ? (255 - v - k) * 255 / den : 0; };
                set_gray(out[0], x, y, ch(c.r)); set_gray(out[1], x, y, ch(c.g)); set_gray(out[2], x, y, ch(c.b)); set_gray(out[3], x, y, k);
            }
        }
    return out;
}

Image combine_channels(const std::vector<Image>& planes, int mode) {
    const int n = mode == 2 ? 4 : 3;
    if (static_cast<int>(planes.size()) < n) return Image();
    const int w = planes[0].width(), h = planes[0].height();
    for (int i = 1; i < n; ++i) if (planes[static_cast<size_t>(i)].width() != w || planes[static_cast<size_t>(i)].height() != h) return Image();
    Image out(w, h, {0, 0, 0, 255});
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int a = get_gray(planes[0], x, y), b = get_gray(planes[1], x, y), c = get_gray(planes[2], x, y);
            Color col{0, 0, 0, 255};
            if (mode == 0) col = {static_cast<uint8_t>(a), static_cast<uint8_t>(b), static_cast<uint8_t>(c), 255};
            else if (mode == 1) adjust::hsl_to_rgb({a / 255.0f * 360.0f, b / 255.0f, c / 255.0f}, &col.r, &col.g, &col.b);
            else {
                const int k = get_gray(planes[3], x, y);
                col = {static_cast<uint8_t>((255 - a) * (255 - k) / 255), static_cast<uint8_t>((255 - b) * (255 - k) / 255), static_cast<uint8_t>((255 - c) * (255 - k) / 255), 255};
            }
            out.set(x, y, col);
        }
    return out;
}

Image arithmetic(const Image& a, const Image& b, ArithOp op, float divisor, int bias, bool clip, int channel) {
    const int w = std::max(a.width(), b.width()), h = std::max(a.height(), b.height());
    Image out(w, h, {0, 0, 0, 255});
    if (divisor == 0.0f) divisor = 1.0f;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const Color ca = x < a.width() && y < a.height() ? a.get(x, y) : Color{0, 0, 0, 255};
            const Color cb = x < b.width() && y < b.height() ? b.get(x, y) : Color{0, 0, 0, 255};
            const int va[3] = {ca.r, ca.g, ca.b}, vb[3] = {cb.r, cb.g, cb.b};
            uint8_t res[3];
            for (int c = 0; c < 3; ++c) {
                if (channel != 0 && channel - 1 != c) { res[c] = static_cast<uint8_t>(va[c]); continue; }
                int v;
                switch (op) {
                    case ArithOp::Add: v = va[c] + vb[c]; break;
                    case ArithOp::Subtract: v = va[c] - vb[c]; break;
                    case ArithOp::Multiply: v = va[c] * vb[c] / 255; break;
                    case ArithOp::Difference: v = std::abs(va[c] - vb[c]); break;
                    case ArithOp::Lightest: v = std::max(va[c], vb[c]); break;
                    case ArithOp::Darkest: v = std::min(va[c], vb[c]); break;
                    case ArithOp::Average: v = (va[c] + vb[c]) / 2; break;
                    case ArithOp::And: v = va[c] & vb[c]; break;
                    case ArithOp::Or: v = va[c] | vb[c]; break;
                    default: v = va[c] ^ vb[c]; break;
                }
                v = static_cast<int>(v / divisor) + bias;
                res[c] = static_cast<uint8_t>(clip ? std::clamp(v, 0, 255) : ((v % 256) + 256) % 256);
            }
            out.set(x, y, {res[0], res[1], res[2], 255});
        }
    return out;
}

// --- Projective warps -----------------------------------------------------

// Direct linear transform for four point pairs: solves the 8 unknowns of H
// (h33 = 1) by Gaussian elimination.
bool homography(const Quad& from, const Quad& to, float H[9]) {
    double A[8][9];
    for (int i = 0; i < 4; ++i) {
        const double x = from.x[i], y = from.y[i], u = to.x[i], v = to.y[i];
        double* r0 = A[i * 2];
        double* r1 = A[i * 2 + 1];
        r0[0] = x; r0[1] = y; r0[2] = 1; r0[3] = 0; r0[4] = 0; r0[5] = 0; r0[6] = -u * x; r0[7] = -u * y; r0[8] = u;
        r1[0] = 0; r1[1] = 0; r1[2] = 0; r1[3] = x; r1[4] = y; r1[5] = 1; r1[6] = -v * x; r1[7] = -v * y; r1[8] = v;
    }
    for (int col = 0; col < 8; ++col) {
        int piv = col;
        for (int r = col + 1; r < 8; ++r) if (std::abs(A[r][col]) > std::abs(A[piv][col])) piv = r;
        if (std::abs(A[piv][col]) < 1e-9) return false;
        if (piv != col) for (int k = 0; k < 9; ++k) std::swap(A[piv][k], A[col][k]);
        for (int r = 0; r < 8; ++r) {
            if (r == col) continue;
            const double f = A[r][col] / A[col][col];
            for (int k = col; k < 9; ++k) A[r][k] -= f * A[col][k];
        }
    }
    for (int i = 0; i < 8; ++i) H[i] = static_cast<float>(A[i][8] / A[i][i]);
    H[8] = 1.0f;
    return true;
}

bool invert3(const float H[9], float out[9]) {
    const double a = H[0], b = H[1], c = H[2], d = H[3], e = H[4], f = H[5], g = H[6], h = H[7], i = H[8];
    const double det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    if (std::abs(det) < 1e-12) return false;
    const double inv = 1.0 / det;
    out[0] = static_cast<float>((e * i - f * h) * inv); out[1] = static_cast<float>((c * h - b * i) * inv); out[2] = static_cast<float>((b * f - c * e) * inv);
    out[3] = static_cast<float>((f * g - d * i) * inv); out[4] = static_cast<float>((a * i - c * g) * inv); out[5] = static_cast<float>((c * d - a * f) * inv);
    out[6] = static_cast<float>((d * h - e * g) * inv); out[7] = static_cast<float>((b * g - a * h) * inv); out[8] = static_cast<float>((a * e - b * d) * inv);
    return true;
}

void apply_homography(const float H[9], float x, float y, float* ox, float* oy) {
    const float w = H[6] * x + H[7] * y + H[8];
    const float iw = std::abs(w) > 1e-12f ? 1.0f / w : 0.0f;
    *ox = (H[0] * x + H[1] * y + H[2]) * iw;
    *oy = (H[3] * x + H[4] * y + H[5]) * iw;
}

Image warp(const Image& src, const float H[9], int w, int h) {
    Image out(w, h, {0, 0, 0, 0});
    float inv[9];
    if (!invert3(H, inv)) return out;
    const int sw = src.width(), sh = src.height();
    auto sample = [&](float x, float y, float* rgba) {  // premultiplied bilinear
        const int x0 = static_cast<int>(std::floor(x)), y0 = static_cast<int>(std::floor(y));
        const float fx = x - x0, fy = y - y0;
        for (int c = 0; c < 4; ++c) rgba[c] = 0.0f;
        for (int j = 0; j < 2; ++j)
            for (int i = 0; i < 2; ++i) {
                const int px = x0 + i, py = y0 + j;
                if (px < 0 || py < 0 || px >= sw || py >= sh) continue;
                const float wt = (i ? fx : 1 - fx) * (j ? fy : 1 - fy);
                const uint8_t* s = src.data() + (static_cast<size_t>(py) * sw + px) * 4;
                const float a = s[3] / 255.0f;
                rgba[0] += s[0] * a * wt; rgba[1] += s[1] * a * wt; rgba[2] += s[2] * a * wt; rgba[3] += s[3] * wt;
            }
    };
    parallel::rows(h, static_cast<size_t>(w) * 4, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y)
            for (int x = 0; x < w; ++x) {
                float sx, sy;
                apply_homography(inv, x + 0.5f, y + 0.5f, &sx, &sy);
                sx -= 0.5f; sy -= 0.5f;
                if (sx < -1 || sy < -1 || sx > sw || sy > sh) continue;
                float v[4];
                sample(sx, sy, v);
                uint8_t* d = out.data() + (static_cast<size_t>(y) * w + x) * 4;
                const float a = std::clamp(v[3], 0.0f, 255.0f);
                if (a > 0.0f) {
                    const float inv_a = 255.0f / a;
                    for (int c = 0; c < 3; ++c) d[c] = static_cast<uint8_t>(std::clamp(v[c] * inv_a, 0.0f, 255.0f) + 0.5f);
                } else {
                    d[0] = d[1] = d[2] = 0;
                }
                d[3] = static_cast<uint8_t>(a + 0.5f);
            }
    });
    return out;
}

Rect content_bounds(const Image& img) {
    const int w = img.width(), h = img.height();
    int x0 = w, y0 = h, x1 = -1, y1 = -1;
    for (int y = 0; y < h; ++y) {
        const uint8_t* p = img.data() + static_cast<size_t>(y) * w * 4 + 3;
        for (int x = 0; x < w; ++x, p += 4)
            if (*p) { x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y); }
    }
    if (x1 < x0) return {0, 0, w, h};
    return {x0, y0, x1 + 1, y1 + 1};
}


// --- Mesh and displacement warps -------------------------------------------------

namespace {
struct Sampler {
    const Image& src;
    int w, h;
    explicit Sampler(const Image& s) : src(s), w(s.width()), h(s.height()) {}
    void at(float x, float y, uint8_t* d) const {  // premultiplied bilinear, straight result
        const int x0 = static_cast<int>(std::floor(x)), y0 = static_cast<int>(std::floor(y));
        const float fx = x - x0, fy = y - y0;
        float v[4] = {0, 0, 0, 0};
        for (int j = 0; j < 2; ++j)
            for (int i = 0; i < 2; ++i) {
                const int px = std::clamp(x0 + i, 0, w - 1), py = std::clamp(y0 + j, 0, h - 1);
                const float wt = (i ? fx : 1 - fx) * (j ? fy : 1 - fy);
                const uint8_t* s = src.data() + (static_cast<size_t>(py) * w + px) * 4;
                const float a = s[3] / 255.0f;
                v[0] += s[0] * a * wt; v[1] += s[1] * a * wt; v[2] += s[2] * a * wt; v[3] += s[3] * wt;
            }
        const float a = std::clamp(v[3], 0.0f, 255.0f);
        if (a > 0.0f) {
            const float inv_a = 255.0f / a;
            for (int c = 0; c < 3; ++c) d[c] = static_cast<uint8_t>(std::clamp(v[c] * inv_a, 0.0f, 255.0f) + 0.5f);
        } else {
            d[0] = d[1] = d[2] = 0;
        }
        d[3] = static_cast<uint8_t>(a + 0.5f);
    }
};
}  // namespace

Image mesh_warp(const Image& src, int cols, int rows, const std::vector<std::pair<float, float>>& nodes) {
    const int w = src.width(), h = src.height();
    Image out(w, h, {0, 0, 0, 0});
    if (cols < 1 || rows < 1 || nodes.size() != static_cast<size_t>((cols + 1) * (rows + 1))) return src;
    const Sampler sampler(src);
    auto node = [&](int c, int r) { return nodes[static_cast<size_t>(r * (cols + 1) + c)]; };
    auto src_node = [&](int c, int r) { return std::pair<float, float>{static_cast<float>(w) * c / cols, static_cast<float>(h) * r / rows}; };
    // Each cell splits into two triangles; every destination pixel inside a
    // destination triangle takes its barycentric position in the source one.
    auto tri = [&](std::pair<float, float> d0, std::pair<float, float> d1, std::pair<float, float> d2,
                   std::pair<float, float> s0, std::pair<float, float> s1, std::pair<float, float> s2) {
        const int x0 = std::max(0, static_cast<int>(std::floor(std::min({d0.first, d1.first, d2.first}))));
        const int x1 = std::min(w - 1, static_cast<int>(std::ceil(std::max({d0.first, d1.first, d2.first}))));
        const int y0 = std::max(0, static_cast<int>(std::floor(std::min({d0.second, d1.second, d2.second}))));
        const int y1 = std::min(h - 1, static_cast<int>(std::ceil(std::max({d0.second, d1.second, d2.second}))));
        const float det = (d1.first - d0.first) * (d2.second - d0.second) - (d2.first - d0.first) * (d1.second - d0.second);
        if (std::abs(det) < 1e-6f) return;
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const float px = x + 0.5f, py = y + 0.5f;
                const float l1 = ((px - d0.first) * (d2.second - d0.second) - (d2.first - d0.first) * (py - d0.second)) / det;
                const float l2 = ((d1.first - d0.first) * (py - d0.second) - (px - d0.first) * (d1.second - d0.second)) / det;
                const float l0 = 1.0f - l1 - l2;
                const float eps = -0.002f;
                if (l0 < eps || l1 < eps || l2 < eps) continue;
                const float sx = l0 * s0.first + l1 * s1.first + l2 * s2.first - 0.5f;
                const float sy = l0 * s0.second + l1 * s1.second + l2 * s2.second - 0.5f;
                sampler.at(sx, sy, out.data() + (static_cast<size_t>(y) * w + x) * 4);
            }
    };
    for (int r = 0; r < rows; ++r)
        for (int c = 0; c < cols; ++c) {
            tri(node(c, r), node(c + 1, r), node(c, r + 1), src_node(c, r), src_node(c + 1, r), src_node(c, r + 1));
            tri(node(c + 1, r), node(c + 1, r + 1), node(c, r + 1), src_node(c + 1, r), src_node(c + 1, r + 1), src_node(c, r + 1));
        }
    return out;
}

Image displace(const Image& src, const std::vector<float>& dx, const std::vector<float>& dy) {
    const int w = src.width(), h = src.height();
    Image out(w, h, {0, 0, 0, 0});
    if (dx.size() != static_cast<size_t>(w) * h || dy.size() != dx.size()) return src;
    const Sampler sampler(src);
    parallel::rows(h, static_cast<size_t>(w) * 4, [&](int ya, int yb) {
        for (int y = ya; y < yb; ++y)
            for (int x = 0; x < w; ++x) {
                const size_t i = static_cast<size_t>(y) * w + x;
                if (dx[i] == 0.0f && dy[i] == 0.0f) { std::memcpy(out.data() + i * 4, src.data() + i * 4, 4); continue; }
                const float sx = x + dx[i], sy = y + dy[i];
                if (sx < -1 || sy < -1 || sx > w || sy > h) continue;
                sampler.at(sx, sy, out.data() + i * 4);
            }
    });
    return out;
}

void scratch_fill(Image& img, float x0, float y0, float x1, float y1, float width) {
    const int w = img.width(), h = img.height();
    float ex = x1 - x0, ey = y1 - y0;
    const float len = std::hypot(ex, ey);
    if (len < 1.0f) return;
    ex /= len; ey /= len;
    const float nx = -ey, ny = ex;
    const float half = std::max(1.0f, width * 0.5f);
    const Image src = img;
    const Sampler sampler(src);
    const int bx0 = std::max(0, static_cast<int>(std::floor(std::min(x0, x1) - half - 1))), bx1 = std::min(w - 1, static_cast<int>(std::ceil(std::max(x0, x1) + half + 1)));
    const int by0 = std::max(0, static_cast<int>(std::floor(std::min(y0, y1) - half - 1))), by1 = std::min(h - 1, static_cast<int>(std::ceil(std::max(y0, y1) + half + 1)));
    for (int y = by0; y <= by1; ++y)
        for (int x = bx0; x <= bx1; ++x) {
            const float px = x + 0.5f - x0, py = y + 0.5f - y0;
            const float along = px * ex + py * ey, across = px * nx + py * ny;
            if (along < 0 || along > len || std::abs(across) > half) continue;
            // Blend the two colors just outside the strip by position across it.
            uint8_t a[4], b[4];
            const float ax = x0 + ex * along + nx * (half + 1.5f), ay = y0 + ey * along + ny * (half + 1.5f);
            const float bx = x0 + ex * along - nx * (half + 1.5f), by = y0 + ey * along - ny * (half + 1.5f);
            sampler.at(ax - 0.5f, ay - 0.5f, a);
            sampler.at(bx - 0.5f, by - 0.5f, b);
            const float t = (across + half) / (2.0f * half);
            uint8_t* d = img.data() + (static_cast<size_t>(y) * w + x) * 4;
            if (!d[3]) continue;
            for (int c = 0; c < 3; ++c) d[c] = static_cast<uint8_t>(b[c] + (a[c] - b[c]) * t + 0.5f);
        }
}


void remove_matte(Image& img, Color matte) {
    uint8_t* p = img.data();
    for (size_t i = 0; i < img.size_bytes(); i += 4) {
        const int a = p[i + 3];
        if (a == 0 || a == 255) continue;
        const float f = a / 255.0f;
        const int m[3] = {matte.r, matte.g, matte.b};
        for (int c = 0; c < 3; ++c) {
            // observed = color * a + matte * (1 - a)
            const float v = (p[i + c] - m[c] * (1.0f - f)) / f;
            p[i + c] = static_cast<uint8_t>(std::clamp(v, 0.0f, 255.0f) + 0.5f);
        }
    }
}

void defringe(Image& img, int width) {
    const int w = img.width(), h = img.height();
    if (width <= 0 || w == 0) return;
    // Grow the opaque region `width` times; each pass gives translucent
    // pixels next to a settled one that pixel's color.
    std::vector<uint8_t> settled(static_cast<size_t>(w) * h, 0);
    const uint8_t* p = img.data();
    for (size_t i = 0; i < settled.size(); ++i) settled[i] = p[i * 4 + 3] == 255;
    for (int pass = 0; pass < width; ++pass) {
        std::vector<uint8_t> next = settled;
        Image src = img;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const size_t i = static_cast<size_t>(y) * w + x;
                if (settled[i] || src.data()[i * 4 + 3] == 0) continue;
                for (int dy = -1; dy <= 1 && !next[i]; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = x + dx, ny = y + dy;
                        if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                        const size_t ni = static_cast<size_t>(ny) * w + nx;
                        if (!settled[ni]) continue;
                        for (int c = 0; c < 3; ++c) img.data()[i * 4 + c] = src.data()[ni * 4 + c];
                        next[i] = 1;
                        break;
                    }
            }
        settled.swap(next);
    }
}

}  // namespace firn::raster

// --- Edge-directed enlargement -------------------------------------------
namespace firn::raster {
namespace {

// Doubles an image by directional cubic convolution. Each new pixel looks at
// the two diagonals (or the two axes) through it, measures how much the
// image changes along each, and interpolates along the quieter one, so an
// edge is continued instead of being averaged across.
Image double_edge_directed(const Image& src) {
    const int sw = src.width(), sh = src.height();
    const int w = sw * 2, h = sh * 2;
    Image out(w, h, {0, 0, 0, 0});
    auto at = [&](int x, int y) { return src.get(std::clamp(x, 0, sw - 1), std::clamp(y, 0, sh - 1)); };
    auto put = [&](int x, int y, const float v[4]) {
        uint8_t* d = out.data() + (static_cast<size_t>(y) * w + x) * 4;
        for (int c = 0; c < 4; ++c) d[c] = static_cast<uint8_t>(std::clamp(v[c], 0.0f, 255.0f) + 0.5f);
    };
    auto chan = [](const Color& c, int i) { return i == 0 ? c.r : i == 1 ? c.g : i == 2 ? c.b : c.a; };
    // Cubic through four samples at -1, 0, 1, 2, evaluated at the midpoint.
    auto cubic_mid = [](float a, float b, float c, float d) { return (-a + 9.0f * b + 9.0f * c - d) / 16.0f; };

    for (int y = 0; y < sh; ++y)
        for (int x = 0; x < sw; ++x) {
            const Color s = src.get(x, y);
            const float v[4] = {static_cast<float>(s.r), static_cast<float>(s.g), static_cast<float>(s.b), static_cast<float>(s.a)};
            put(x * 2, y * 2, v);
        }

    // Pixels at the center of four originals: choose between the two diagonals.
    for (int y = 0; y < sh; ++y)
        for (int x = 0; x < sw; ++x) {
            float d1 = 0.0f, d2 = 0.0f;   // change along the two diagonals
            for (int k = -1; k <= 2; ++k) {
                const Color a1 = at(x + k, y + k), b1 = at(x + k - 1, y + k - 1);
                const Color a2 = at(x + 1 - k, y + k), b2 = at(x + 2 - k, y + k - 1);
                for (int c = 0; c < 3; ++c) {
                    d1 += std::abs(static_cast<float>(chan(a1, c)) - static_cast<float>(chan(b1, c)));
                    d2 += std::abs(static_cast<float>(chan(a2, c)) - static_cast<float>(chan(b2, c)));
                }
            }
            const float w1 = 1.0f / (1.0f + d1 * d1), w2 = 1.0f / (1.0f + d2 * d2);
            const float sum = w1 + w2;
            float v[4];
            for (int c = 0; c < 4; ++c) {
                const float along1 = cubic_mid(static_cast<float>(chan(at(x - 1, y - 1), c)), static_cast<float>(chan(at(x, y), c)),
                                               static_cast<float>(chan(at(x + 1, y + 1), c)), static_cast<float>(chan(at(x + 2, y + 2), c)));
                const float along2 = cubic_mid(static_cast<float>(chan(at(x + 2, y - 1), c)), static_cast<float>(chan(at(x + 1, y), c)),
                                               static_cast<float>(chan(at(x, y + 1), c)), static_cast<float>(chan(at(x - 1, y + 2), c)));
                v[c] = (w1 * along1 + w2 * along2) / sum;
            }
            put(x * 2 + 1, y * 2 + 1, v);
        }

    // The remaining half-pixels, now that the diagonals are known: the same
    // choice between the horizontal and the vertical run through them.
    auto known = [&](int x, int y, int c) {
        const int cx = std::clamp(x, 0, w - 1), cy = std::clamp(y, 0, h - 1);
        return static_cast<float>(out.data()[(static_cast<size_t>(cy) * w + cx) * 4 + c]);
    };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            if (((x + y) & 1) == 0) continue;   // already filled
            float dh = 0.0f, dv = 0.0f;
            for (int k = -2; k <= 2; k += 2) {
                for (int c = 0; c < 3; ++c) {
                    dh += std::abs(known(x + k + 1, y, c) - known(x + k - 1, y, c));
                    dv += std::abs(known(x, y + k + 1, c) - known(x, y + k - 1, c));
                }
            }
            const float wh = 1.0f / (1.0f + dh * dh), wv = 1.0f / (1.0f + dv * dv);
            const float sum = wh + wv;
            float v[4];
            for (int c = 0; c < 4; ++c) {
                const float horiz = cubic_mid(known(x - 3, y, c), known(x - 1, y, c), known(x + 1, y, c), known(x + 3, y, c));
                const float vert = cubic_mid(known(x, y - 3, c), known(x, y - 1, c), known(x, y + 1, c), known(x, y + 3, c));
                v[c] = (wh * horiz + wv * vert) / sum;
            }
            put(x, y, v);
        }
    return out;
}

}  // namespace

namespace {

// Doubling keeps the original samples on even output pixels, which puts the
// picture half an output pixel off the grid the rest of the program uses.
// This shifts it back with a Catmull-Rom kernel.
Image shift_half_pixel(const Image& src) {
    const int w = src.width(), h = src.height();
    Image out(w, h);
    auto at = [&](int x, int y, int c) {
        return static_cast<float>(src.data()[(static_cast<size_t>(std::clamp(y, 0, h - 1)) * w + std::clamp(x, 0, w - 1)) * 4 + c]);
    };
    // Catmull-Rom weights at t = 0.5.
    const float k[4] = {-1.0f / 16.0f, 9.0f / 16.0f, 9.0f / 16.0f, -1.0f / 16.0f};
    std::vector<float> row(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int c = 0; c < 4; ++c) {
                float v = 0;
                for (int i = 0; i < 4; ++i) v += k[i] * at(x - 2 + i, y, c);
                row[(static_cast<size_t>(y) * w + x) * 4 + c] = v;
            }
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int c = 0; c < 4; ++c) {
                float v = 0;
                for (int i = 0; i < 4; ++i) {
                    const int yy = std::clamp(y - 2 + i, 0, h - 1);
                    v += k[i] * row[(static_cast<size_t>(yy) * w + x) * 4 + c];
                }
                out.data()[(static_cast<size_t>(y) * w + x) * 4 + c] = static_cast<uint8_t>(std::clamp(v, 0.0f, 255.0f) + 0.5f);
            }
    return out;
}

}  // namespace

Image resample_edge_directed(const Image& src, int w, int h) {
    if (src.empty() || w <= 0 || h <= 0) return Image(std::max(w, 0), std::max(h, 0));
    // Double until it is at least the target, then land exactly with bicubic.
    Image cur = src;
    while (cur.width() < w && cur.height() < h && cur.width() * 2 <= 1 << 15) {
        cur = shift_half_pixel(double_edge_directed(cur));
        if (cur.width() >= w && cur.height() >= h) break;
    }
    if (cur.width() == w && cur.height() == h) return cur;
    return resample(cur, w, h, Filter::Bicubic);
}

}  // namespace firn::raster
