#pragma once
#include "app_model.h"
#include <cstdint>

namespace pulse::app {

// Session layout stores one signed integer per window. Keep the original low bits
// for full mode and use a separate, positive range for explicit additions to Lite.
// Old sessions have no additions. Switching modes must not change either choice.
inline constexpr unsigned kLiteShownShift = 16;
static_assert(kSidebarSectionCount <= 15);
inline constexpr uint32_t kSidebarSectionMask = (1u << kSidebarSectionCount) - 1u;
inline constexpr uint32_t kLiteOmittedSections =
    (1u << static_cast<int>(SidebarSectionId::Workspaces)) |
    (1u << static_cast<int>(SidebarSectionId::SavedSearches)) |
    (1u << static_cast<int>(SidebarSectionId::Tags));

constexpr uint32_t LiteShownSections(uint32_t stored) {
    return (stored >> kLiteShownShift) & kLiteOmittedSections;
}

constexpr uint32_t SidebarVisibilityState(uint32_t hidden, uint32_t lite_shown) {
    return (hidden & kSidebarSectionMask) | ((lite_shown & kLiteOmittedSections) << kLiteShownShift);
}

constexpr uint32_t EffectiveSidebarHidden(uint32_t stored, bool lite) {
    const uint32_t hidden = stored & kSidebarSectionMask;
    if (!lite) return hidden;
    return (hidden & ~kLiteOmittedSections) | (kLiteOmittedSections & ~LiteShownSections(stored));
}

constexpr uint32_t ToggleSidebarVisibility(uint32_t stored, bool lite, int section) {
    if (section < 0 || section >= kSidebarSectionCount) return stored;
    const uint32_t bit = 1u << section;
    return stored ^ (lite && (bit & kLiteOmittedSections) ? bit << kLiteShownShift : bit);
}

} // namespace pulse::app
