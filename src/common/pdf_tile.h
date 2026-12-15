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
// A border cell may omit up to three offscreen quarters on either axis.
// Its separate tag makes each cut a distinct wire and display cache key.
// Very long documents can always address an uncropped cell.
inline constexpr uint32_t kBorderTag = 0xe0000000u;
inline constexpr uint32_t kMaxBorderPage = 0x7ffu;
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
    // 0 is the full cell. 1..3 skip leading quarters, 4..6 skip trailing ones.
    uint32_t cut_x = 0, cut_y = 0;

    constexpr uint32_t Token() const {
        const uint32_t tag = (cut_x || cut_y) ? kBorderTag | (cut_y << 14) | (cut_x << 11) : kTag;
        return tag | (level << 25) | (y << 21) | (x << 17) | page;
    }
    constexpr Tile Whole() const { return {page, level, x, y}; }
    constexpr uint32_t Edge() const { return kLevels[level]; }
    static constexpr uint32_t Offset(uint32_t cut) { return cut <= 3 ? cut * (kStep / 4) : 0; }
    static constexpr uint32_t Span(uint32_t cut) { return kStep - (cut <= 3 ? cut : cut - 3) * (kStep / 4); }
    constexpr uint32_t X() const { return x * kStep + Offset(cut_x); }
    constexpr uint32_t Y() const { return y * kStep + Offset(cut_y); }
    constexpr uint32_t Width() const { return Span(cut_x) + 2 * kBleed; }
    constexpr uint32_t Height() const { return Span(cut_y) + 2 * kBleed; }
    constexpr int Left() const { return static_cast<int>(X()) - static_cast<int>(kBleed); }
    constexpr int Top() const { return static_cast<int>(Y()) - static_cast<int>(kBleed); }
};

inline constexpr bool IsRequest(uint32_t token, uint32_t edge) {
    const auto tag = token & 0xf0000000u;
    return edge == kRequestEdge && (tag == kTag || tag == kBorderTag);
}

inline constexpr Tile Decode(uint32_t token) {
    const bool border = (token & 0xf0000000u) == kBorderTag;
    return {token & (border ? kMaxBorderPage : kMaxPage), (token >> 25) & 7u,
            (token >> 17) & 15u, (token >> 21) & 15u,
            border ? (token >> 11) & 7u : 0u, border ? (token >> 14) & 7u : 0u};
}

inline uint32_t LevelFor(float edge) {
    uint32_t level = 0;
    while (level + 1 < kLevels.size() && edge > static_cast<float>(kLevels[level])) ++level;
    return level;
}

} // namespace pulse::pdf_tile
