// extension_decorator_types.h — Pure view-model and layout types shared by
// pulse.decorators (L2-A), the file-list renderer, and the details panel.
// Header-only with zero Win32/D2D dependencies so both UI rendering code and
// headless registry/arbitration tests can include it directly.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pulse::ui {

inline constexpr uint32_t kDecoratorToneDefault = 0u;
inline constexpr uint32_t kDecoratorToneMuted = 1u;
inline constexpr uint32_t kDecoratorToneAccent = 2u;
inline constexpr uint32_t kDecoratorToneSuccess = 3u;
inline constexpr uint32_t kDecoratorToneWarning = 4u;
inline constexpr uint32_t kDecoratorToneDanger = 5u;
inline constexpr uint32_t kDecoratorToneRgb = 6u;

inline constexpr float kDecoratorRowAlphaMin = 0.04f;
inline constexpr float kDecoratorRowAlphaDefault = 0.08f;
inline constexpr float kDecoratorRowAlphaMax = 0.14f;
inline constexpr float kDecoratorLeftBarWidthDip = 2.5f;

inline constexpr size_t kDecoratorMaxMergedPills = 2;
inline constexpr float kDecoratorPillMaxWidthDip = 96.0f;
inline constexpr float kDecoratorPillGapDip = 4.0f;
inline constexpr float kDecoratorPillsMaxTotalWidthDip = 180.0f;
inline constexpr float kDecoratorPillMinClippedWidthDip = 24.0f;

inline constexpr size_t kDecoratorMaxMergedBadges = 3;
inline constexpr size_t kDecoratorMaxDetailsBadges = 2;
inline constexpr float kDecoratorCompactIconThresholdDip = 20.0f;
inline constexpr float kDecoratorBadgeOverlapStepRatio = 0.72f;

inline constexpr size_t kDecoratorMaxDetailsSections = 4;
inline constexpr size_t kDecoratorMaxDetailsRows = 12;
inline constexpr int kDetailsExtensionSectionIdBase = 100;

enum class DecoratorCorner : uint8_t {
    Auto = 0,
    TopRight = 1,
    TopLeft = 2,
    BottomRight = 3,
    BottomLeft = 4,
};

// Built-in Pulse icon corners already occupied on a given row:
//   bottom_left  = e.is_link (DrawLinkOverlay)
//   bottom_right = IsProtectedSystemEntry (DrawProtectedBadge)
//   top_left     = cloudTopLeft / mtimeMarked (non-Details views)
//   top_right    = mtimeMarked when cloudTopLeft holds top_left
struct IconCornerOccupancy {
    bool bottom_left = false;
    bool bottom_right = false;
    bool top_left = false;
    bool top_right = false;
};

// Name text emphasis precedence:
//   HighContrast > GitMark > ExtensionDecorator > TagTint > DefaultText
enum class NameColorSource : uint8_t {
    DefaultText = 0,
    TagTint = 1,
    ExtensionDecorator = 2,
    GitMark = 3,
    HighContrast = 4,
};

struct ExtensionPillView {
    std::wstring text;
    uint32_t tone = kDecoratorToneDefault; // 0..6 (6 = custom 0x00RRGGBB in rgb)
    uint32_t rgb = 0;
};

struct ExtensionBadgeView {
    uint32_t icon = 0;                     // PulseIconId; 0 = none
    uint32_t tone = kDecoratorToneDefault; // 0..5
    DecoratorCorner corner_hint = DecoratorCorner::Auto;
};

// Resolved badge placement after 4-corner avoidance and icon-size convergence.
struct PlacedExtensionBadge {
    uint32_t icon = 0;
    uint32_t tone = kDecoratorToneDefault;
    DecoratorCorner corner = DecoratorCorner::TopRight; // Always a concrete corner (never Auto)
    uint8_t stack_index = 0;                            // 0..2 within the same corner
    uint8_t stack_count = 1;                            // Total badges sharing this corner
};

struct BadgeCenterPoint {
    float cx = 0.0f;
    float cy = 0.0f;
};

// Merged per-row decoration returned by PaneViewModel::extension_decoration.
struct ExtensionItemDecorationView {
    bool has_row_tint = false;
    bool has_row_left_bar = false;
    uint32_t row_tone = kDecoratorToneDefault;
    uint32_t row_rgb = 0;
    float row_alpha = kDecoratorRowAlphaDefault;

    bool has_name_color = false;
    uint32_t name_tone = kDecoratorToneDefault;
    uint32_t name_rgb = 0;

    uint8_t pill_count = 0;
    std::array<ExtensionPillView, kDecoratorMaxMergedPills> pills{};

    uint8_t badge_count = 0;
    std::array<ExtensionBadgeView, kDecoratorMaxMergedBadges> badges{};

    bool Empty() const noexcept {
        return !has_row_tint && !has_row_left_bar && !has_name_color &&
               pill_count == 0 && badge_count == 0;
    }
};

struct InlinePillLayoutSlot {
    float width_dip = 0.0f;
    bool visible = false;
};

// Progressive inline-pill allocation result for Details rows:
//   System Pill > Extension Pill 1 > Extension Pill 2.
struct InlinePillBudgetResult {
    bool system_visible = false;
    float system_width_dip = 0.0f;
    uint8_t visible_extension_pills = 0;
    std::array<InlinePillLayoutSlot, kDecoratorMaxMergedPills> extension_pills{};
    float total_width_dip = 0.0f;
};

struct DetailsExtensionRowView {
    std::wstring label;
    std::wstring value;
    uint32_t tone = kDecoratorToneDefault; // 0..5
    bool monospace = false;
};

struct DetailsExtensionSectionView {
    int section_id = kDetailsExtensionSectionIdBase; // 100 + index (0..3)
    std::wstring key;                                // Stable collapse key: "<package>/<id>"
    std::wstring title;                              // 1..64 UTF-8 bytes decoded to UTF-16
    bool collapsed = false;
    std::vector<DetailsExtensionRowView> rows;       // 1..12 rows
};

inline float ClampDecoratorRowAlpha(float alpha) noexcept {
    if (!std::isfinite(alpha) || alpha <= 0.0f) return kDecoratorRowAlphaDefault;
    return std::clamp(alpha, kDecoratorRowAlphaMin, kDecoratorRowAlphaMax);
}

inline constexpr bool IsDetailsExtensionSectionId(int section_id) noexcept {
    return section_id >= kDetailsExtensionSectionIdBase;
}

} // namespace pulse::ui
