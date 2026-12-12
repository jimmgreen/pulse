#pragma once
#include <array>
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

} // namespace pulse::ui
