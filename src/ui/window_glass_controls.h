#pragma once
#include "window_glass_settings.h"

namespace pulse::ui {
inline constexpr int kGlassPresetIds[]{5, 1, 3, 2};
inline constexpr int kGlassRates[]{0, 30, 60, WindowGlassSettings::kFollowDisplay};
inline constexpr int kGlassSliderMin[]{0, 6, 105, 0, 0, -180, 0};
inline constexpr int kGlassSliderMax[]{100, 64, 240, 50, 120, 180, 100};
inline constexpr int kGlassPresetHit = 320, kGlassRateHit = 324, kGlassToggleHit = 328, kGlassSliderHit = 331;
inline constexpr int kGlassAdvancedBit = 14, kGlassSliderDrag = 9;
inline int GlassSliderValue(const WindowGlassSettings& g, int k) {
    const int values[]{g.opacity, g.thickness, static_cast<int>(std::lround(g.ior * 100)), g.dispersion, g.glare, g.angle, g.frost};
    return values[k];
}
} // namespace pulse::ui
