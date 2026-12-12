#pragma once
#include <array>
#include "details_column_set.h"
#include <cstdint>

namespace pulse::ui {

// Profiles 1..4 are photos, music, videos and models. Mask bits are stable
// profile slots, independent of display priority and the main column order.
inline constexpr int kMediaProfileCount = 4;
inline constexpr int kMediaSlots = 10;
using MediaWidths = std::array<float, kMediaSlots>;
using MediaMasks = std::array<uint32_t, kMediaProfileCount>;
inline constexpr MediaMasks kDefaultMediaMasks{7, 15, 7, 3};
inline constexpr MediaMasks kAllowedMediaMasks{31, 1023, 255, 3};
inline constexpr uint32_t kDefaultMediaSelection = UINT32_MAX;

// Order tokens 2..7 name ordinary fields. Tokens from 8 identify a slot
// in the selected profile, independent of the renderer enum.
inline constexpr int kMediaSlotBase = 8;
using MediaOrder = std::array<uint8_t, 6 + kMediaSlots>;
struct MediaLayout {
    uint32_t fields = kDefaultMediaSelection;
    uint32_t standard = kDefaultMediaSelection;
    MediaOrder order{};
    bool operator==(const MediaLayout&) const = default;
};

inline MediaOrder CompleteMediaOrder(const MediaOrder& saved, const DetailsColumnOrder& standard) {
    MediaOrder result{};
    size_t next = 0;
    uint32_t seen = 0;
    auto add = [&](uint8_t id) {
        if (id < 2 || id >= kMediaSlotBase + kMediaSlots || (seen & (1u << id))) return;
        result[next++] = id;
        seen |= 1u << id;
    };
    for (auto id : saved) add(id);
    for (auto id : standard) add(id);
    for (uint8_t i = 2; i < kMediaSlotBase + kMediaSlots; ++i) add(i);
    return result;
}

inline MediaOrder MoveMediaField(MediaOrder order, int from, int target, bool after) {
    if (from == target) return order;
    MediaOrder result{};
    size_t n = 0;
    bool found = false;
    for (auto id : order) {
        if (id == from) { found = true; continue; }
        if (id == target && !after && n < result.size()) result[n++] = static_cast<uint8_t>(from);
        if (n < result.size()) result[n++] = id;
        if (id == target && after && n < result.size()) result[n++] = static_cast<uint8_t>(from);
    }
    return found && n == result.size() ? result : order;
}

} // namespace pulse::ui
