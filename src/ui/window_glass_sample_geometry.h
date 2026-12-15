// Keeps the source and the luma grid in the same client coordinate space.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <d2d1.h>

namespace pulse::ui::detail {

inline constexpr size_t kGlassSampleSide = 32;
using GlassSampleGrid = std::array<uint32_t, kGlassSampleSide * kGlassSampleSide>;

// A full, opaque CPU wallpaper crop is already in client coordinates.
// Stratify 16 samples in each cell with a different offset in each row
// and column, so thin bands don't all land between the same two taps.
inline void SampleOpaqueWallpaper(const uint32_t* pixels, UINT width, UINT height,
                                  GlassSampleGrid& out) noexcept {
    constexpr UINT side = static_cast<UINT>(kGlassSampleSide);
    if (!pixels || !width || !height) { out.fill(0); return; }
    // At exactly 32 pixels per cell all taps would otherwise hit odd
    // pixels. Pair neighbours on the undersampled axes to reject stripes.
    const UINT dx = width >= 32 * side ? 1u : 0u;
    const UINT dy = height >= 32 * side ? 1u : 0u;
    UINT columns[side][16];
    const auto sample = [](UINT cell, UINT offset, UINT extent) noexcept {
        return ((32u * cell + 2u * offset + 1u) * extent) / (32u * side);
    };
    for (UINT x = 0; x < side; ++x) {
        for (UINT i = 0; i < 16; ++i)
            columns[x][i] = sample(x, 4u * (i % 4u) + i / 4u, width) - dx;
    }
    for (UINT y = 0; y < side; ++y) {
        const uint32_t* rows[16];
        for (UINT i = 0; i < 16; ++i) {
            const UINT sub = 4u * (i / 4u) + ((i + i / 4u) % 4u);
            rows[i] = pixels + size_t(sample(y, sub, height) - dy) * width;
        }
        for (UINT x = 0; x < side; ++x) {
            uint32_t rb = 0x00200020u, g = 0x00002000u;
            for (UINT i = 0; i < 16; ++i) {
                const auto* p = rows[i] + columns[x][i];
                const auto* q = p + dy * width;
                const auto add = [&](uint32_t v) {
                    rb += v & 0x00ff00ffu;
                    g += v & 0x0000ff00u;
                };
                add(*p); add(p[dx]); add(*q); add(q[dx]);
            }
            out[y * side + x] = 0xff000000u | ((rb >> 6) & 0x00ff00ffu) | ((g >> 6) & 0x0000ff00u);
        }
    }
}

struct GlassLumaCrop {
    D2D1_RECT_F source{};
    D2D1_RECT_F grid{};
    bool valid = false;
};

inline GlassLumaCrop MapGlassLumaCrop(D2D1_RECT_F client_in_source, float source_w, float source_h,
                                    float grid_side) noexcept {
    GlassLumaCrop out{};
    const auto c = client_in_source;
    const float w = c.right - c.left, h = c.bottom - c.top;
    if (!(w > 0 && h > 0 && source_w > 0 && source_h > 0 && grid_side > 0)) return out;
    out.source = {std::clamp(c.left, 0.f, source_w), std::clamp(c.top, 0.f, source_h),
                  std::clamp(c.right, 0.f, source_w), std::clamp(c.bottom, 0.f, source_h)};
    if (out.source.right <= out.source.left || out.source.bottom <= out.source.top) return out;
    const auto to_grid = [grid_side](float v, float start, float extent) {
        return std::clamp((v - start) / extent, 0.f, 1.f) * grid_side;
    };
    out.grid = {to_grid(out.source.left, c.left, w), to_grid(out.source.top, c.top, h),
                to_grid(out.source.right, c.left, w), to_grid(out.source.bottom, c.top, h)};
    out.valid = true;
    return out;
}

template<size_t N>
bool GlassLumaCellChanged(const uint32_t (&previous)[N], const uint32_t (&current)[N]) noexcept {
    const auto perceived = [](uint32_t px) {
        return (54 * int((px >> 16) & 255u) + 183 * int((px >> 8) & 255u) + 19 * int(px & 255u)) >> 8;
    };
    for (size_t i = 0; i < N; ++i)
        if (std::abs(perceived(previous[i]) - perceived(current[i])) >= 6) return true;
    return false;
}

}  // namespace pulse::ui::detail
