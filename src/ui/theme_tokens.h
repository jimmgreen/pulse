#pragma once
// theme_tokens.h - The color tokens a theme pack (manifest contributes.themes)
// may set, by their public JSON names. One list for the manifest parser, the
// runtime palette (FluentTokens.h ApplyThemePalette, same order) and the JSON
// schema (extension_manifest_test checks the schema against it). New tokens are
// appended; existing names never change, so packs keep working.
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string_view>

namespace pulse::ui {

inline constexpr std::string_view kThemeTokenNames[] = {
    "background",          // window background behind everything
    "text",
    "textSecondary",
    "textDisabled",
    "fillHover",           // rows, buttons and chips under the pointer
    "fillPressed",
    "fillSelected",        // selected sidebar rows, chips and segments
    "fillSelectedInactive",// selection in a split pane without focus
    "listSelectedStart",   // file list selection gradient, beside the indicator
    "listSelectedEnd",     // ... fading toward the row's right edge
    "listSelectedOutline",
    "fillInput",           // text boxes, address bar and search field
    "fillInputHover",
    "fillInputFocus",
    "strokeCard",          // card and control borders
    "strokeDivider",
    "strokeInputBottom",
    "surfaceTitle",        // title bar strip
    "surfaceSheet",        // toolbar, sidebar and status bar sheet
    "surfaceCard",         // panes, details and dialogs
    "surfaceFlyout",       // menus and flyouts
    "danger",
    "iconFolder",          // fallback folder and file glyph colors
    "iconFile",
    "scrollbarThumb",
    "headerBackground",    // list column header
    "tabBackground",
    "tabActiveBackground",
    "statusBackground",
    "addressBackground",
    "surfacePaneInactive", // split pane scrim when unfocused
    "fillInputDisabled",   // disabled input fields
    "accentHover",         // explicit accent hover override (auto-derived if omitted)
    "accentPressed",       // explicit accent pressed override (auto-derived if omitted)
    "accentText",          // explicit text-on-accent override (auto-derived if omitted)
    "success",             // semantic status colors (InfoBar, Badge, etc.)
    "warning",
    "info",
};
inline constexpr size_t kThemeTokenCount = std::size(kThemeTokenNames);

// Optional geometry metrics a theme pack (contributes.themes[].metrics) may set,
// in DIPs at 100% scale. Values outside these ranges are rejected by the manifest
// parser and clamped defensively by ApplyThemePalette.
struct ThemeMetrics {
    std::optional<float> radius_window;    // 0..24 DIP
    std::optional<float> radius_control;   // 0..16 DIP
    std::optional<float> radius_flyout;    // 0..20 DIP
    std::optional<float> focus_ring;       // 1..4 DIP
    std::optional<float> scrollbar_width;  // 2..12 DIP

    constexpr bool Any() const noexcept {
        return radius_window.has_value() || radius_control.has_value() ||
               radius_flyout.has_value() || focus_ring.has_value() ||
               scrollbar_width.has_value();
    }
};

inline constexpr float kThemeMetricRadiusWindowMin = 0.0f;
inline constexpr float kThemeMetricRadiusWindowMax = 24.0f;
inline constexpr float kThemeMetricRadiusControlMin = 0.0f;
inline constexpr float kThemeMetricRadiusControlMax = 16.0f;
inline constexpr float kThemeMetricRadiusFlyoutMin = 0.0f;
inline constexpr float kThemeMetricRadiusFlyoutMax = 20.0f;
inline constexpr float kThemeMetricFocusRingMin = 1.0f;
inline constexpr float kThemeMetricFocusRingMax = 4.0f;
inline constexpr float kThemeMetricScrollbarWidthMin = 2.0f;
inline constexpr float kThemeMetricScrollbarWidthMax = 12.0f;

inline int ThemeTokenIndex(std::string_view name) noexcept {
    for (size_t i = 0; i < kThemeTokenCount; ++i)
        if (kThemeTokenNames[i] == name) return static_cast<int>(i);
    return -1;
}

// "#RRGGBB" or "#RRGGBBAA" (hex, either case) to 0xRRGGBBAA; alpha FF when omitted.
inline bool ParseThemeColor(std::string_view text, uint32_t& rgba) noexcept {
    if ((text.size() != 7 && text.size() != 9) || text[0] != '#') return false;
    uint32_t value = 0;
    for (size_t i = 1; i < text.size(); ++i) {
        const char c = text[i];
        const uint32_t digit = c >= '0' && c <= '9' ? static_cast<uint32_t>(c - '0')
                             : c >= 'a' && c <= 'f' ? static_cast<uint32_t>(c - 'a' + 10)
                             : c >= 'A' && c <= 'F' ? static_cast<uint32_t>(c - 'A' + 10) : 16u;
        if (digit > 15) return false;
        value = (value << 4) | digit;
    }
    rgba = text.size() == 7 ? (value << 8) | 0xFFu : value;
    return true;
}

}  // namespace pulse::ui
