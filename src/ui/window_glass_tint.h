#pragma once
// window_glass_tint.h — the active theme pack's liquid-glass tint (manifest
// contributes.themes[].material.glass.tint). One colour per glass polarity; its
// alpha is how far the neutral ice (light glass) or smoke (dark glass) veil moves
// toward it. Zero alpha everywhere = the stock neutral glass. Set on the UI thread
// with the theme palette; read by any glass painter.

#include <d2d1.h>
#include <algorithm>
#include <atomic>
#include <cstdint>

namespace pulse::ui {

namespace glass_tint_detail {
inline std::atomic<uint32_t> light{0};  // 0xAARRGGBB, for light (porcelain) glass
inline std::atomic<uint32_t> dark{0};   // 0xAARRGGBB, for dark (smoked) glass

inline uint32_t Pack(const D2D1_COLOR_F& c) noexcept {
    const auto q = [](float v) { return static_cast<uint32_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
    return (q(c.a) << 24) | (q(c.r) << 16) | (q(c.g) << 8) | q(c.b);
}

inline D2D1_COLOR_F Unpack(uint32_t v) noexcept {
    return D2D1::ColorF(((v >> 16) & 0xFF) / 255.0f, ((v >> 8) & 0xFF) / 255.0f, (v & 0xFF) / 255.0f,
                        ((v >> 24) & 0xFF) / 255.0f);
}
}  // namespace glass_tint_detail

inline void SetGlassTint(const D2D1_COLOR_F& light_glass, const D2D1_COLOR_F& dark_glass) noexcept {
    glass_tint_detail::light.store(glass_tint_detail::Pack(light_glass), std::memory_order_relaxed);
    glass_tint_detail::dark.store(glass_tint_detail::Pack(dark_glass), std::memory_order_relaxed);
}

inline D2D1_COLOR_F GlassTint(bool dark_glass) noexcept {
    return glass_tint_detail::Unpack((dark_glass ? glass_tint_detail::dark : glass_tint_detail::light)
                                         .load(std::memory_order_relaxed));
}

inline bool GlassTintActive(bool dark_glass) noexcept { return GlassTint(dark_glass).a > 0.0f; }

// A neutral glass colour moved toward the polarity's tint; alpha is kept.
// `weight` scales the tint (capsules and chips take less than veils).
inline D2D1_COLOR_F TintGlass(D2D1_COLOR_F neutral, bool dark_glass, float weight = 1.0f) noexcept {
    const D2D1_COLOR_F t = GlassTint(dark_glass);
    const float k = std::clamp(t.a * weight, 0.0f, 1.0f);
    if (k <= 0.0f) return neutral;
    neutral.r += (t.r - neutral.r) * k;
    neutral.g += (t.g - neutral.g) * k;
    neutral.b += (t.b - neutral.b) * k;
    return neutral;
}

// The veil that blends smoothly from light glass (dark_t 0) to dark glass (dark_t 1), each end tinted.
inline D2D1_COLOR_F TintGlassBlend(D2D1_COLOR_F light_neutral, D2D1_COLOR_F dark_neutral, float dark_t,
                                   float alpha) noexcept {
    const D2D1_COLOR_F l = TintGlass(light_neutral, false), d = TintGlass(dark_neutral, true);
    const float t = std::clamp(dark_t, 0.0f, 1.0f);
    return D2D1::ColorF(l.r + (d.r - l.r) * t, l.g + (d.g - l.g) * t, l.b + (d.b - l.b) * t, alpha);
}

}  // namespace pulse::ui
