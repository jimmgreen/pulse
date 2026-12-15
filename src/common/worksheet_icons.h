#pragma once

#include <cstdint>
#include <string_view>

namespace pulse::preview {

// Worksheet records carry the OOXML set name and the final zero-based
// icon index. The host applies the rule's thresholds and reverse flag.
enum class WorksheetIcon : uint8_t {
    None,
    Arrows3, ArrowsGray3, TrafficLights3, RimmedLights3, Symbols3, PlainSymbols3,
    Arrows4, ArrowsGray4, Arrows5, ArrowsGray5, Rating4, Rating5, Quarters5,
    Flags3, Signs3, RedToBlack4, TrafficLights4, Stars3, Triangles3, Boxes5, NoIcons
};

inline constexpr std::string_view kWorksheetIconNames[]{
    "", "3Arrows", "3ArrowsGray", "3TrafficLights1", "3TrafficLights2", "3Symbols", "3Symbols2",
    "4Arrows", "4ArrowsGray", "5Arrows", "5ArrowsGray", "4Rating", "5Rating", "5Quarters",
    "3Flags", "3Signs", "4RedToBlack", "4TrafficLights", "3Stars", "3Triangles", "5Boxes", "NoIcons"
};

constexpr WorksheetIcon ParseWorksheetIcon(std::string_view name) noexcept {
    for (unsigned i = 1; i <= static_cast<unsigned>(WorksheetIcon::NoIcons); ++i) {
        if (name == kWorksheetIconNames[i]) return static_cast<WorksheetIcon>(i);
    }
    return WorksheetIcon::None;
}

constexpr unsigned WorksheetIconCount(WorksheetIcon icon) noexcept {
    if (icon == WorksheetIcon::None || icon > WorksheetIcon::NoIcons) return 0;
    if (icon == WorksheetIcon::NoIcons) return 1; // A custom slot with no glyph.
    return static_cast<unsigned>(kWorksheetIconNames[static_cast<unsigned>(icon)].front() - '0');
}

} // namespace pulse::preview
