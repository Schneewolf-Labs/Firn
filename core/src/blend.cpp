#include "firn/blend.h"

#include "firn/json.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>

#if defined(_MSC_VER)
#define FIRN_RESTRICT __restrict
#else
#define FIRN_RESTRICT __restrict__
#endif

namespace firn {

namespace {
json::Value range_json(const BlendRange& r) {
    json::Value a = json::Value::array();
    for (uint8_t v : {r.low0, r.low1, r.high1, r.high0}) a.push(json::Value::number(v));
    return a;
}
BlendRange range_from(const json::Value& v, const BlendRange& def) {
    if (!v.is_array() || v.size() < 4) return def;
    BlendRange r;
    r.low0 = static_cast<uint8_t>(std::clamp(static_cast<int>(v[0].as_number(0)), 0, 255));
    r.low1 = static_cast<uint8_t>(std::clamp(static_cast<int>(v[1].as_number(0)), 0, 255));
    r.high1 = static_cast<uint8_t>(std::clamp(static_cast<int>(v[2].as_number(255)), 0, 255));
    r.high0 = static_cast<uint8_t>(std::clamp(static_cast<int>(v[3].as_number(255)), 0, 255));
    return r;
}
}  // namespace

json::Value blend_ranges_json(const BlendRanges& b) {
    json::Value v = json::Value::object();
    v.set("channel", json::Value::number(static_cast<int>(b.channel)));
    v.set("source", range_json(b.source));
    v.set("under", range_json(b.under));
    return v;
}

BlendRanges blend_ranges_from_json(const json::Value& v) {
    BlendRanges b;
    b.channel = static_cast<BlendRanges::Channel>(std::clamp(static_cast<int>(v.get("channel").as_number(0)), 0, 3));
    b.source = range_from(v.get("source"), b.source);
    b.under = range_from(v.get("under"), b.under);
    return b;
}

const char* blend_channel_name(BlendRanges::Channel c) {
    switch (c) {
        case BlendRanges::Channel::Red: return "Red";
        case BlendRanges::Channel::Green: return "Green";
        case BlendRanges::Channel::Blue: return "Blue";
        default: break;
    }
    return "Gray";
}

const char* blend_mode_name(BlendMode m) {
    static const char* names[] = {"Normal", "Darken", "Lighten", "Hue", "Saturation", "Color", "Luminance",
                                  "Multiply", "Screen", "Dissolve", "Overlay", "Hard Light", "Soft Light",
                                  "Difference", "Dodge", "Burn", "Exclusion"};
    const auto i = static_cast<size_t>(m);
    return i < static_cast<size_t>(BlendMode::Count) ? names[i] : "?";
}

namespace blend {
namespace {

constexpr float kInv255 = 1.0f / 255.0f;

// Exact 24-bit fixed-point reciprocals for integer division by d in [1, 255]:
// for all 0 <= n <= 65025 and 1 <= d <= 255, (n * kRecip24[d]) >> 24 == n / d.
constexpr std::array<uint32_t, 256> make_recip24() {
    std::array<uint32_t, 256> t{};
    t[0] = 0;
    for (uint32_t d = 1; d < 256; ++d) {
        t[d] = ((1u << 24) + d - 1u) / d;
    }
    return t;
}
constexpr std::array<uint32_t, 256> kRecip24 = make_recip24();

// Exact truncating division by 255 for all 0 <= n <= 65025 (255 * 255).
inline uint32_t div255_floor(uint32_t n) {
    return (n + 1u + (n >> 8)) >> 8;
}

// Exact rounded division by 255 for all 0 <= n <= 65025: equals (n + 127) / 255.
inline uint32_t div255_round(uint32_t n) {
    const uint32_t t = n + 128u;
    return (t + (t >> 8)) >> 8;
}

inline uint8_t clamp_u8_01(float v) {
    return static_cast<uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
}

inline uint8_t clamp_u8_255(float v) {
    return static_cast<uint8_t>(std::clamp(v, 0.0f, 255.0f) + 0.5f);
}

struct RGB { float r, g, b; };

// Non-separable helpers, per the PDF/W3C compositing spec.
inline float lum(RGB c) { return 0.3f * c.r + 0.59f * c.g + 0.11f * c.b; }

inline RGB clip_color(RGB c) {
    const float l = lum(c);
    const float n = std::min({c.r, c.g, c.b}), x = std::max({c.r, c.g, c.b});
    if (n < 0.0f) {
        const float k = l / (l - n);
        c.r = l + (c.r - l) * k;
        c.g = l + (c.g - l) * k;
        c.b = l + (c.b - l) * k;
    }
    if (x > 1.0f) {
        const float k = (1.0f - l) / (x - l);
        c.r = l + (c.r - l) * k;
        c.g = l + (c.g - l) * k;
        c.b = l + (c.b - l) * k;
    }
    return c;
}

inline RGB set_lum(RGB c, float l) {
    const float d = l - lum(c);
    return clip_color({c.r + d, c.g + d, c.b + d});
}

inline float sat(RGB c) { return std::max({c.r, c.g, c.b}) - std::min({c.r, c.g, c.b}); }

inline RGB set_sat(RGB c, float s) {
    float* a = &c.r;
    float* b = &c.g;
    float* d = &c.b;
    if (*a > *b) std::swap(a, b);
    if (*b > *d) std::swap(b, d);
    if (*a > *b) std::swap(a, b);
    const float mn = *a, mx = *d;
    if (mx > mn) {
        *b = (*b - mn) * s / (mx - mn);
        *d = s;
    } else {
        *b = *d = 0.0f;
    }
    *a = 0.0f;
    return c;
}

template <BlendMode M>
inline float sep_ch(float cb, float cs) {
    if constexpr (M == BlendMode::Darken) {
        return std::min(cb, cs);
    } else if constexpr (M == BlendMode::Lighten) {
        return std::max(cb, cs);
    } else if constexpr (M == BlendMode::Multiply) {
        return cb * cs;
    } else if constexpr (M == BlendMode::Screen) {
        return cb + cs - cb * cs;
    } else if constexpr (M == BlendMode::Overlay) {
        return cb <= 0.5f ? cs * 2.0f * cb : (cs + (2.0f * cb - 1.0f) - cs * (2.0f * cb - 1.0f));
    } else if constexpr (M == BlendMode::HardLight) {
        return cs <= 0.5f ? cb * 2.0f * cs : (cb + (2.0f * cs - 1.0f) - cb * (2.0f * cs - 1.0f));
    } else if constexpr (M == BlendMode::SoftLight) {
        if (cs <= 0.5f) return cb - (1.0f - 2.0f * cs) * cb * (1.0f - cb);
        const float d = cb <= 0.25f ? ((16.0f * cb - 12.0f) * cb + 4.0f) * cb : std::sqrt(cb);
        return cb + (2.0f * cs - 1.0f) * (d - cb);
    } else if constexpr (M == BlendMode::Difference) {
        return std::abs(cb - cs);
    } else if constexpr (M == BlendMode::Exclusion) {
        return cb + cs - 2.0f * cb * cs;
    } else if constexpr (M == BlendMode::Dodge) {
        return cb <= 0.0f ? 0.0f : cs >= 1.0f ? 1.0f : std::min(1.0f, cb / (1.0f - cs));
    } else if constexpr (M == BlendMode::Burn) {
        return cb >= 1.0f ? 1.0f : cs <= 0.0f ? 0.0f : 1.0f - std::min(1.0f, (1.0f - cb) / cs);
    } else {
        return cs;
    }
}

template <BlendMode M>
inline RGB apply_mode(RGB cb, RGB cs) {
    if constexpr (M == BlendMode::Hue) {
        return set_lum(set_sat(cs, sat(cb)), lum(cb));
    } else if constexpr (M == BlendMode::Saturation) {
        return set_lum(set_sat(cb, sat(cs)), lum(cb));
    } else if constexpr (M == BlendMode::Color) {
        return set_lum(cs, lum(cb));
    } else if constexpr (M == BlendMode::Luminance) {
        return set_lum(cb, lum(cs));
    } else {
        return {sep_ch<M>(cb.r, cs.r), sep_ch<M>(cb.g, cs.g), sep_ch<M>(cb.b, cs.b)};
    }
}

// SWAR Normal blend over opaque destination span (d[3] == 255 for all pixels).
// Truncating /255: bit-for-bit identical to original integer fast path.
inline void swar_normal_opaque_floor(uint8_t* FIRN_RESTRICT d, const uint8_t* FIRN_RESTRICT s, int n) {
    for (int k = 0; k < n; ++k) {
        uint32_t sv, dv;
        std::memcpy(&sv, s + k * 4, 4);
        std::memcpy(&dv, d + k * 4, 4);
        const uint32_t sa = sv >> 24;
        const uint32_t inv_sa = 255u - sa;
        const uint32_t s_rb = sv & 0x00FF00FFu;
        const uint32_t d_rb = dv & 0x00FF00FFu;
        const uint32_t rb = s_rb * sa + d_rb * inv_sa;
        const uint32_t out_rb = ((rb + 0x00010001u + ((rb >> 8) & 0x00FF00FFu)) >> 8) & 0x00FF00FFu;
        const uint32_t s_g = (sv >> 8) & 0x000000FFu;
        const uint32_t d_g = (dv >> 8) & 0x000000FFu;
        const uint32_t g = s_g * sa + d_g * inv_sa;
        const uint32_t out_g = ((g + 1u + (g >> 8)) >> 8) << 8;
        const uint32_t out = out_rb | out_g | 0xFF000000u;
        std::memcpy(d + k * 4, &out, 4);
    }
}

// 64-bit SWAR Normal blend over opaque destination span (d[3] == 255) with
// 12-bit fractional alpha weight (0..4096) across 20-bit R/G/B lanes.
// Max per-lane value: 255 * 4096 + 2048 = 1,046,528 < 2^20 (no cross-lane bleed).
inline void swar_normal_opaque_round(uint8_t* FIRN_RESTRICT d, const uint8_t* FIRN_RESTRICT s,
                                     const uint8_t* FIRN_RESTRICT mr, int n, uint32_t op_q20_div255) {
    constexpr uint64_t kRound = (2048ULL) | (2048ULL << 20) | (2048ULL << 40);
    if (mr) {
        for (int k = 0; k < n; ++k) {
            uint32_t sv, dv;
            std::memcpy(&sv, s + k * 4, 4);
            std::memcpy(&dv, d + k * 4, 4);
            const uint32_t eff = div255_round((sv >> 24) * mr[k]);
            const uint32_t w = (eff * op_q20_div255 + 128u) >> 8;
            const uint32_t inv_w = 4096u - w;
            const uint64_t s64 = static_cast<uint64_t>(sv & 0xFFu)
                               | (static_cast<uint64_t>((sv >> 8) & 0xFFu) << 20)
                               | (static_cast<uint64_t>((sv >> 16) & 0xFFu) << 40);
            const uint64_t d64 = static_cast<uint64_t>(dv & 0xFFu)
                               | (static_cast<uint64_t>((dv >> 8) & 0xFFu) << 20)
                               | (static_cast<uint64_t>((dv >> 16) & 0xFFu) << 40);
            const uint64_t acc = s64 * w + d64 * inv_w + kRound;
            const uint32_t out = static_cast<uint32_t>((acc >> 12) & 0xFFu)
                               | (static_cast<uint32_t>((acc >> 32) & 0xFFu) << 8)
                               | (static_cast<uint32_t>((acc >> 52) & 0xFFu) << 16)
                               | 0xFF000000u;
            std::memcpy(d + k * 4, &out, 4);
        }
    } else {
        for (int k = 0; k < n; ++k) {
            uint32_t sv, dv;
            std::memcpy(&sv, s + k * 4, 4);
            std::memcpy(&dv, d + k * 4, 4);
            const uint32_t w = ((sv >> 24) * op_q20_div255 + 128u) >> 8;
            const uint32_t inv_w = 4096u - w;
            const uint64_t s64 = static_cast<uint64_t>(sv & 0xFFu)
                               | (static_cast<uint64_t>((sv >> 8) & 0xFFu) << 20)
                               | (static_cast<uint64_t>((sv >> 16) & 0xFFu) << 40);
            const uint64_t d64 = static_cast<uint64_t>(dv & 0xFFu)
                               | (static_cast<uint64_t>((dv >> 8) & 0xFFu) << 20)
                               | (static_cast<uint64_t>((dv >> 16) & 0xFFu) << 40);
            const uint64_t acc = s64 * w + d64 * inv_w + kRound;
            const uint32_t out = static_cast<uint32_t>((acc >> 12) & 0xFFu)
                               | (static_cast<uint32_t>((acc >> 32) & 0xFFu) << 8)
                               | (static_cast<uint32_t>((acc >> 52) & 0xFFu) << 16)
                               | 0xFF000000u;
            std::memcpy(d + k * 4, &out, 4);
        }
    }
}

// Fast integer Normal over at full opacity, no mask, no blend ranges.
// Exact match to the original integer Porter-Duff math, without hardware divisions.
void row_normal_fast(uint8_t* FIRN_RESTRICT d, const uint8_t* FIRN_RESTRICT s, int count) {
    int x = 0;
    if constexpr (std::endian::native == std::endian::little) {
        for (; x + 32 <= count; x += 32, d += 128, s += 128) {
            uint32_t and_da = 0xFF000000u;
            uint32_t and_sa = 0xFF000000u;
            uint32_t or_sa = 0u;
            for (int k = 0; k < 32; ++k) {
                uint32_t dv, sv;
                std::memcpy(&dv, d + k * 4, 4);
                std::memcpy(&sv, s + k * 4, 4);
                and_da &= dv;
                and_sa &= sv;
                or_sa |= sv;
            }
            if ((or_sa & 0xFF000000u) == 0u) continue;
            if ((and_sa & 0xFF000000u) == 0xFF000000u) {
                std::memcpy(d, s, 128);
                continue;
            }
            if ((and_da & 0xFF000000u) == 0xFF000000u) {
                swar_normal_opaque_floor(d, s, 32);
                continue;
            }
            for (int k = 0; k < 32; ++k) {
                uint8_t* dp = d + k * 4;
                const uint8_t* sp = s + k * 4;
                const uint32_t sa = sp[3];
                if (sa == 0) continue;
                const uint32_t da = dp[3];
                if (sa == 255u || da == 0) {
                    std::memcpy(dp, sp, 4);
                    continue;
                }
                const uint32_t inv_sa = 255u - sa;
                if (da == 255u) {
                    dp[0] = static_cast<uint8_t>(div255_floor(sp[0] * sa + dp[0] * inv_sa));
                    dp[1] = static_cast<uint8_t>(div255_floor(sp[1] * sa + dp[1] * inv_sa));
                    dp[2] = static_cast<uint8_t>(div255_floor(sp[2] * sa + dp[2] * inv_sa));
                    continue;
                }
                const uint32_t da_inv = da * inv_sa;
                const uint32_t oa = sa + div255_floor(da_inv);
                if (oa == 0) continue;
                const uint32_t inv_oa = kRecip24[oa];
                const uint32_t r0 = static_cast<uint32_t>((static_cast<uint64_t>(dp[0] * da_inv) * 0x80808081ULL) >> 39);
                const uint32_t r1 = static_cast<uint32_t>((static_cast<uint64_t>(dp[1] * da_inv) * 0x80808081ULL) >> 39);
                const uint32_t r2 = static_cast<uint32_t>((static_cast<uint64_t>(dp[2] * da_inv) * 0x80808081ULL) >> 39);
                dp[0] = static_cast<uint8_t>(((sp[0] * sa + r0) * inv_oa) >> 24);
                dp[1] = static_cast<uint8_t>(((sp[1] * sa + r1) * inv_oa) >> 24);
                dp[2] = static_cast<uint8_t>(((sp[2] * sa + r2) * inv_oa) >> 24);
                dp[3] = static_cast<uint8_t>(oa);
            }
        }
    }
    for (; x < count; ++x, d += 4, s += 4) {
        const uint32_t sa = s[3];
        if (sa == 0) continue;
        const uint32_t da = d[3];
        if (sa == 255u || da == 0) {
            std::memcpy(d, s, 4);
            continue;
        }
        const uint32_t inv_sa = 255u - sa;
        if (da == 255u) {
            d[0] = static_cast<uint8_t>(div255_floor(s[0] * sa + d[0] * inv_sa));
            d[1] = static_cast<uint8_t>(div255_floor(s[1] * sa + d[1] * inv_sa));
            d[2] = static_cast<uint8_t>(div255_floor(s[2] * sa + d[2] * inv_sa));
            continue;
        }
        const uint32_t da_inv = da * inv_sa;
        const uint32_t oa = sa + div255_floor(da_inv);
        if (oa == 0) continue;
        const uint32_t inv_oa = kRecip24[oa];
        const uint32_t r0 = static_cast<uint32_t>((static_cast<uint64_t>(d[0] * da_inv) * 0x80808081ULL) >> 39);
        const uint32_t r1 = static_cast<uint32_t>((static_cast<uint64_t>(d[1] * da_inv) * 0x80808081ULL) >> 39);
        const uint32_t r2 = static_cast<uint32_t>((static_cast<uint64_t>(d[2] * da_inv) * 0x80808081ULL) >> 39);
        d[0] = static_cast<uint8_t>(((s[0] * sa + r0) * inv_oa) >> 24);
        d[1] = static_cast<uint8_t>(((s[1] * sa + r1) * inv_oa) >> 24);
        d[2] = static_cast<uint8_t>(((s[2] * sa + r2) * inv_oa) >> 24);
        d[3] = static_cast<uint8_t>(oa);
    }
}

// Fast Normal over with opacity < 1, mask, and/or blend ranges.
void row_normal_general(uint8_t* FIRN_RESTRICT d, const uint8_t* FIRN_RESTRICT s,
                        const uint8_t* FIRN_RESTRICT mask_row, int count,
                        float opacity, const BlendRanges* ranges) {
    const float op_inv255 = opacity * kInv255;
    const bool masked = mask_row != nullptr;
    const bool ranged = ranges != nullptr;
    int x = 0;
    if constexpr (std::endian::native == std::endian::little) {
        if (!ranged) {
            const uint32_t op_q20_div255 = static_cast<uint32_t>(std::clamp(opacity, 0.0f, 1.0f) * (4096.0f * 256.0f / 255.0f) + 0.5f);
            for (; x + 32 <= count; x += 32, d += 128, s += 128) {
                uint32_t or_sa = 0u;
                for (int k = 0; k < 32; ++k) {
                    uint32_t sv;
                    std::memcpy(&sv, s + k * 4, 4);
                    or_sa |= sv;
                }
                if ((or_sa & 0xFF000000u) == 0u) continue;
                const uint8_t* mr = masked ? (mask_row + x) : nullptr;
                if (mr) {
                    uint8_t or_m = 0;
                    for (int k = 0; k < 32; ++k) or_m |= mr[k];
                    if (or_m == 0) continue;
                }
                uint32_t and_da = 0xFF000000u;
                for (int k = 0; k < 32; ++k) {
                    uint32_t dv;
                    std::memcpy(&dv, d + k * 4, 4);
                    and_da &= dv;
                }
                if ((and_da & 0xFF000000u) == 0xFF000000u) {
                    swar_normal_opaque_round(d, s, mr, 32, op_q20_div255);
                    continue;
                }
                for (int k = 0; k < 32; ++k) {
                    uint8_t* dp = d + k * 4;
                    const uint8_t* sp = s + k * 4;
                    const uint8_t sa8 = sp[3];
                    if (sa8 == 0) continue;
                    uint8_t eff_a = sa8;
                    if (mr) {
                        const uint8_t m = mr[k];
                        if (m == 0) continue;
                        eff_a = static_cast<uint8_t>(div255_round(static_cast<uint32_t>(sa8) * m));
                        if (eff_a == 0) continue;
                    }
                    const float as = eff_a * op_inv255;
                    if (as <= 0.0f) continue;
                    const uint8_t da8 = dp[3];
                    if (da8 == 0) {
                        dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
                        dp[3] = static_cast<uint8_t>(as * 255.0f + 0.5f);
                        continue;
                    }
                    const float inv_as = 1.0f - as;
                    if (da8 == 255u) {
                        dp[0] = clamp_u8_255(dp[0] * inv_as + sp[0] * as);
                        dp[1] = clamp_u8_255(dp[1] * inv_as + sp[1] * as);
                        dp[2] = clamp_u8_255(dp[2] * inv_as + sp[2] * as);
                        continue;
                    }
                    const float ad = da8 * kInv255;
                    const float ao = as + ad * inv_as;
                    if (ao <= 0.0f) continue;
                    const float inv_ao = 1.0f / ao;
                    const float ws = as * inv_ao;
                    const float wd = ad * inv_as * inv_ao;
                    dp[0] = clamp_u8_255(dp[0] * wd + sp[0] * ws);
                    dp[1] = clamp_u8_255(dp[1] * wd + sp[1] * ws);
                    dp[2] = clamp_u8_255(dp[2] * wd + sp[2] * ws);
                    dp[3] = static_cast<uint8_t>(ao * 255.0f + 0.5f);
                }
            }
        }
    }
    for (; x < count; ++x, d += 4, s += 4) {
        const uint8_t sa8 = s[3];
        if (sa8 == 0) continue;
        uint8_t eff_a = sa8;
        if (masked || ranged) {
            float cover = 1.0f;
            if (masked) {
                const uint8_t m = mask_row[x];
                if (m == 0) continue;
                cover = m * kInv255;
            }
            if (ranged) {
                cover *= ranges->factor(s, d);
                if (cover <= 0.0f) continue;
            }
            if (cover < 1.0f) {
                eff_a = static_cast<uint8_t>(sa8 * cover + 0.5f);
                if (eff_a == 0) continue;
            }
        }
        const float as = eff_a * op_inv255;
        if (as <= 0.0f) continue;
        const uint8_t da8 = d[3];
        if (da8 == 0) {
            d[0] = s[0];
            d[1] = s[1];
            d[2] = s[2];
            d[3] = static_cast<uint8_t>(as * 255.0f + 0.5f);
            continue;
        }
        const float inv_as = 1.0f - as;
        if (da8 == 255u) {
            d[0] = clamp_u8_255(d[0] * inv_as + s[0] * as);
            d[1] = clamp_u8_255(d[1] * inv_as + s[1] * as);
            d[2] = clamp_u8_255(d[2] * inv_as + s[2] * as);
            continue;
        }
        const float ad = da8 * kInv255;
        const float ao = as + ad * inv_as;
        if (ao <= 0.0f) continue;
        const float inv_ao = 1.0f / ao;
        const float ws = as * inv_ao;
        const float wd = ad * inv_as * inv_ao;
        d[0] = clamp_u8_255(d[0] * wd + s[0] * ws);
        d[1] = clamp_u8_255(d[1] * wd + s[1] * ws);
        d[2] = clamp_u8_255(d[2] * wd + s[2] * ws);
        d[3] = static_cast<uint8_t>(ao * 255.0f + 0.5f);
    }
}

void row_dissolve(uint8_t* FIRN_RESTRICT d, const uint8_t* FIRN_RESTRICT s,
                  const uint8_t* FIRN_RESTRICT mask_row, int count,
                  float opacity, int x0, int y, const BlendRanges* ranges) {
    const float op_inv255 = opacity * kInv255;
    const bool masked = mask_row != nullptr;
    const bool ranged = ranges != nullptr;
    for (int x = 0; x < count; ++x, d += 4, s += 4) {
        const uint8_t sa8 = s[3];
        if (sa8 == 0) continue;
        uint8_t eff_a = sa8;
        if (masked || ranged) {
            float cover = 1.0f;
            if (masked) {
                const uint8_t m = mask_row[x];
                if (m == 0) continue;
                cover = m * kInv255;
            }
            if (ranged) {
                cover *= ranges->factor(s, d);
                if (cover <= 0.0f) continue;
            }
            if (cover < 1.0f) {
                eff_a = static_cast<uint8_t>(sa8 * cover + 0.5f);
                if (eff_a == 0) continue;
            }
        }
        const float as = eff_a * op_inv255;
        if (as <= 0.0f) continue;
        const uint32_t hash = position_hash(x0 + x, y);
        if ((hash & 0xFFFFu) * (1.0f / 65535.0f) >= as) continue;
        d[0] = s[0];
        d[1] = s[1];
        d[2] = s[2];
        d[3] = 255;
    }
}

template <BlendMode M>
void row_mode(uint8_t* FIRN_RESTRICT d, const uint8_t* FIRN_RESTRICT s,
              const uint8_t* FIRN_RESTRICT mask_row, int count,
              float opacity, const BlendRanges* ranges) {
    const float op_inv255 = opacity * kInv255;
    const bool masked = mask_row != nullptr;
    const bool ranged = ranges != nullptr;
    int x = 0;
    if constexpr (std::endian::native == std::endian::little) {
        if (!ranged) {
            for (; x + 32 <= count; x += 32, d += 128, s += 128) {
                uint32_t or_sa = 0u;
                for (int k = 0; k < 32; ++k) {
                    uint32_t sv;
                    std::memcpy(&sv, s + k * 4, 4);
                    or_sa |= sv;
                }
                if ((or_sa & 0xFF000000u) == 0u) continue;
                const uint8_t* mr = masked ? (mask_row + x) : nullptr;
                if (mr) {
                    uint8_t or_m = 0;
                    for (int k = 0; k < 32; ++k) or_m |= mr[k];
                    if (or_m == 0) continue;
                }
                uint32_t and_da = 0xFF000000u;
                for (int k = 0; k < 32; ++k) {
                    uint32_t dv;
                    std::memcpy(&dv, d + k * 4, 4);
                    and_da &= dv;
                }
                if ((and_da & 0xFF000000u) == 0xFF000000u) {
                    for (int k = 0; k < 32; ++k) {
                        const uint32_t sa = s[k * 4 + 3];
                        if (sa == 0u) continue;
                        const uint32_t eff = mr ? div255_round(sa * mr[k]) : sa;
                        if (eff == 0u) continue;
                        const float as = static_cast<float>(eff) * op_inv255;
                        const float inv_as = 1.0f - as;
                        const RGB cb{d[k * 4 + 0] * kInv255, d[k * 4 + 1] * kInv255, d[k * 4 + 2] * kInv255};
                        const RGB cs{s[k * 4 + 0] * kInv255, s[k * 4 + 1] * kInv255, s[k * 4 + 2] * kInv255};
                        const RGB b = apply_mode<M>(cb, cs);
                        d[k * 4 + 0] = clamp_u8_01(inv_as * cb.r + as * b.r);
                        d[k * 4 + 1] = clamp_u8_01(inv_as * cb.g + as * b.g);
                        d[k * 4 + 2] = clamp_u8_01(inv_as * cb.b + as * b.b);
                    }
                    continue;
                }
                for (int k = 0; k < 32; ++k) {
                    uint8_t* dp = d + k * 4;
                    const uint8_t* sp = s + k * 4;
                    const uint8_t sa8 = sp[3];
                    if (sa8 == 0) continue;
                    uint8_t eff_a = sa8;
                    if (mr) {
                        const uint8_t m = mr[k];
                        if (m == 0) continue;
                        eff_a = static_cast<uint8_t>(div255_round(static_cast<uint32_t>(sa8) * m));
                        if (eff_a == 0) continue;
                    }
                    const float as = eff_a * op_inv255;
                    if (as <= 0.0f) continue;
                    const uint8_t da8 = dp[3];
                    if (da8 == 0) {
                        dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
                        dp[3] = static_cast<uint8_t>(as * 255.0f + 0.5f);
                        continue;
                    }
                    const RGB cb{dp[0] * kInv255, dp[1] * kInv255, dp[2] * kInv255};
                    const RGB cs{sp[0] * kInv255, sp[1] * kInv255, sp[2] * kInv255};
                    const RGB b = apply_mode<M>(cb, cs);
                    const float inv_as = 1.0f - as;
                    if (da8 == 255u) {
                        dp[0] = clamp_u8_01(inv_as * cb.r + as * b.r);
                        dp[1] = clamp_u8_01(inv_as * cb.g + as * b.g);
                        dp[2] = clamp_u8_01(inv_as * cb.b + as * b.b);
                        continue;
                    }
                    const float ad = da8 * kInv255;
                    const float ao = as + ad * inv_as;
                    if (ao <= 0.0f) continue;
                    const float inv_ao = 1.0f / ao;
                    const float wb = inv_as * ad * inv_ao;
                    const float ws = (1.0f - ad) * as * inv_ao;
                    const float wm = as * ad * inv_ao;
                    dp[0] = clamp_u8_01(wb * cb.r + ws * cs.r + wm * b.r);
                    dp[1] = clamp_u8_01(wb * cb.g + ws * cs.g + wm * b.g);
                    dp[2] = clamp_u8_01(wb * cb.b + ws * cs.b + wm * b.b);
                    dp[3] = static_cast<uint8_t>(ao * 255.0f + 0.5f);
                }
            }
        }
    }
    for (; x < count; ++x, d += 4, s += 4) {
        const uint8_t sa8 = s[3];
        if (sa8 == 0) continue;
        uint8_t eff_a = sa8;
        if (masked || ranged) {
            float cover = 1.0f;
            if (masked) {
                const uint8_t m = mask_row[x];
                if (m == 0) continue;
                cover = m * kInv255;
            }
            if (ranged) {
                cover *= ranges->factor(s, d);
                if (cover <= 0.0f) continue;
            }
            if (cover < 1.0f) {
                eff_a = static_cast<uint8_t>(sa8 * cover + 0.5f);
                if (eff_a == 0) continue;
            }
        }
        const float as = eff_a * op_inv255;
        if (as <= 0.0f) continue;
        const uint8_t da8 = d[3];
        if (da8 == 0) {
            d[0] = s[0];
            d[1] = s[1];
            d[2] = s[2];
            d[3] = static_cast<uint8_t>(as * 255.0f + 0.5f);
            continue;
        }
        const RGB cb{d[0] * kInv255, d[1] * kInv255, d[2] * kInv255};
        const RGB cs{s[0] * kInv255, s[1] * kInv255, s[2] * kInv255};
        const RGB b = apply_mode<M>(cb, cs);
        const float inv_as = 1.0f - as;
        if (da8 == 255u) {
            d[0] = clamp_u8_01(inv_as * cb.r + as * b.r);
            d[1] = clamp_u8_01(inv_as * cb.g + as * b.g);
            d[2] = clamp_u8_01(inv_as * cb.b + as * b.b);
            continue;
        }
        const float ad = da8 * kInv255;
        const float ao = as + ad * inv_as;
        if (ao <= 0.0f) continue;
        const float inv_ao = 1.0f / ao;
        const float wb = inv_as * ad * inv_ao;
        const float ws = (1.0f - ad) * as * inv_ao;
        const float wm = as * ad * inv_ao;
        d[0] = clamp_u8_01(wb * cb.r + ws * cs.r + wm * b.r);
        d[1] = clamp_u8_01(wb * cb.g + ws * cs.g + wm * b.g);
        d[2] = clamp_u8_01(wb * cb.b + ws * cs.b + wm * b.b);
        d[3] = static_cast<uint8_t>(ao * 255.0f + 0.5f);
    }
}

}  // namespace

void row(uint8_t* dst, const uint8_t* src, const uint8_t* mask_row, int count,
         float opacity, BlendMode mode, int x0, int y, const BlendRanges* ranges) {
    if (count <= 0 || opacity <= 0.0f) return;
    if (mode == BlendMode::Normal) {
        if (!mask_row && !ranges && opacity >= 1.0f) {
            row_normal_fast(dst, src, count);
        } else {
            row_normal_general(dst, src, mask_row, count, opacity, ranges);
        }
        return;
    }
    if (mode == BlendMode::Dissolve) {
        row_dissolve(dst, src, mask_row, count, opacity, x0, y, ranges);
        return;
    }
    switch (mode) {
        case BlendMode::Darken:     row_mode<BlendMode::Darken>(dst, src, mask_row, count, opacity, ranges); break;
        case BlendMode::Lighten:    row_mode<BlendMode::Lighten>(dst, src, mask_row, count, opacity, ranges); break;
        case BlendMode::Hue:        row_mode<BlendMode::Hue>(dst, src, mask_row, count, opacity, ranges); break;
        case BlendMode::Saturation: row_mode<BlendMode::Saturation>(dst, src, mask_row, count, opacity, ranges); break;
        case BlendMode::Color:      row_mode<BlendMode::Color>(dst, src, mask_row, count, opacity, ranges); break;
        case BlendMode::Luminance:  row_mode<BlendMode::Luminance>(dst, src, mask_row, count, opacity, ranges); break;
        case BlendMode::Multiply:   row_mode<BlendMode::Multiply>(dst, src, mask_row, count, opacity, ranges); break;
        case BlendMode::Screen:     row_mode<BlendMode::Screen>(dst, src, mask_row, count, opacity, ranges); break;
        case BlendMode::Overlay:    row_mode<BlendMode::Overlay>(dst, src, mask_row, count, opacity, ranges); break;
        case BlendMode::HardLight:  row_mode<BlendMode::HardLight>(dst, src, mask_row, count, opacity, ranges); break;
        case BlendMode::SoftLight:  row_mode<BlendMode::SoftLight>(dst, src, mask_row, count, opacity, ranges); break;
        case BlendMode::Difference: row_mode<BlendMode::Difference>(dst, src, mask_row, count, opacity, ranges); break;
        case BlendMode::Dodge:      row_mode<BlendMode::Dodge>(dst, src, mask_row, count, opacity, ranges); break;
        case BlendMode::Burn:       row_mode<BlendMode::Burn>(dst, src, mask_row, count, opacity, ranges); break;
        case BlendMode::Exclusion:  row_mode<BlendMode::Exclusion>(dst, src, mask_row, count, opacity, ranges); break;
        default:                    row_normal_general(dst, src, mask_row, count, opacity, ranges); break;
    }
}

void pixel(uint8_t* d, const uint8_t* s, float opacity, BlendMode mode, uint32_t hash) {
    if (mode == BlendMode::Dissolve) {
        const float as = (s[3] * kInv255) * opacity;
        if (as <= 0.0f) return;
        if ((hash & 0xFFFFu) * (1.0f / 65535.0f) >= as) return;
        d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255;
        return;
    }
    row(d, s, nullptr, 1, opacity, mode, 0, 0, nullptr);
}

}  // namespace blend
}  // namespace firn
