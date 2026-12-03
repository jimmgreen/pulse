#pragma once
#include <cstdint>

namespace pulse::preview {
inline constexpr uint32_t kSlideBaseEdge = 960;
// Keep the first slide and adjacent prefetch inexpensive. Only a displayed
// slide may use a larger tier; even a square 2048 px target stays at 16 MiB.
inline constexpr uint32_t SlideCanvasTier(float edge) noexcept {
    return edge <= 960.f ? kSlideBaseEdge : edge <= 1536.f ? 1536u : 2048u;
}
inline constexpr uint32_t SlideCanvasToken(uint32_t index, uint32_t edge) noexcept {
    return ((edge == kSlideBaseEdge ? 0u : edge) << 16) | index;
}
}
