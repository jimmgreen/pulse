#pragma once
#include <cstdint>

namespace pulse::folder_card_atlas {
// Square v2 cards retain the old backing and blur strip. A negotiated portrait
// atlas is one row shorter: the backing plane is now a transparent full-photo
// overlay, composed above the flap. The blur strip remains below that plane.
constexpr bool IsPortrait(uint32_t width, uint32_t height) noexcept {
    return width >= 32 && height == width - 1;
}
constexpr uint32_t CoverRows(uint32_t width) noexcept { return (width * 4 + 2) / 5; }
constexpr uint32_t MiniTop(uint32_t width) noexcept { return CoverRows(width) + 2; }
constexpr uint32_t MiniWidth(uint32_t width) noexcept { return width / 4; }
} // namespace pulse::folder_card_atlas
