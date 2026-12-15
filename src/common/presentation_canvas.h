#pragma once
#include <cstdint>

namespace pulse::preview {
inline constexpr uint32_t kSlideBaseEdge = 960;
// Prefetch at the base size. Only visible slides request the larger tiers.
inline constexpr uint32_t SlideCanvasTier(float edge) noexcept {
    return edge <= 960.f ? kSlideBaseEdge : edge <= 1536.f ? 1536u :
           edge <= 2048.f ? 2048u : edge <= 3072.f ? 3072u : 4096u;
}
inline constexpr uint32_t SlideCanvasToken(uint32_t index, uint32_t edge) noexcept {
    return ((edge == kSlideBaseEdge ? 0u : edge) << 16) | index;
}
}
