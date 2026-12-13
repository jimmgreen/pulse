#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace pulse::pdf_tile {

// A direct bitmap request (never a text stream) uses a reserved frame token
// and a distinct edge. Ordinary pages keep their zero-based frame numbers.
// The wire bitmap includes bleed for the resampling kernel on all four sides.
inline constexpr uint32_t kTag = 0xd0000000u;
inline constexpr uint32_t kMaxPage = 0x1ffffu;
inline constexpr uint32_t kStep = 1536;
// Wide strokes and text can be clipped by the renderer before resampling.
// Draw them outside the visible cell as well, including signature forms.
inline constexpr uint32_t kBleed = 48;
inline constexpr uint32_t kBitmap = kStep + 2 * kBleed;
inline constexpr uint32_t kRequestEdge = 1664;
inline constexpr std::array<uint32_t, 8> kLevels{4096, 5120, 6144, 8192, 10240, 12288, 16384, 24576};
static_assert(kLevels.back() <= kStep * 16 && kBitmap < kRequestEdge);

struct Tile {
    uint32_t page, level, x, y;
    constexpr uint32_t Token() const {
        return kTag | (level << 25) | (y << 21) | (x << 17) | page;
    }
    constexpr uint32_t Edge() const { return kLevels[level]; }
    constexpr int Left() const { return static_cast<int>(x * kStep) - static_cast<int>(kBleed); }
    constexpr int Top() const { return static_cast<int>(y * kStep) - static_cast<int>(kBleed); }
};

inline constexpr bool IsRequest(uint32_t token, uint32_t edge) {
    return edge == kRequestEdge && (token & 0xf0000000u) == kTag;
}

inline constexpr Tile Decode(uint32_t token) {
    return {token & kMaxPage, (token >> 25) & 7, (token >> 17) & 15, (token >> 21) & 15};
}

inline uint32_t LevelFor(float edge) {
    uint32_t level = 0;
    while (level + 1 < kLevels.size() && edge > static_cast<float>(kLevels[level])) ++level;
    return level;
}

} // namespace pulse::pdf_tile
