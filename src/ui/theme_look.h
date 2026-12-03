// theme_look.h — 主题弹窗 › 微调's look options, process-wide (every window draws
// the same look). Set from AppPrefs on each view-model build; read while painting.
#pragma once
#include <algorithm>
#include <atomic>
#include <array>
#include <cstdint>
#include <optional>

namespace pulse::ui {

// 对比度: text and hairlines stepped back (soft) or forward (high).
enum class LookContrast : int { Soft = 0, Standard = 1, High = 2 };
// 选中样式: accent bar with the gradient wash, a plain fill, or an accent outline.
enum class LookSelection : int { Bar = 0, Fill = 1, Outline = 2 };
// 标签页: the tab joined to the sheet, an underlined line, or a floating pill.
enum class LookTabs : int { Card = 0, Line = 1, Pill = 2 };

// A theme pack's look (manifest contributes.themes[].appearance): the defaults
// 微调 starts from while the pack is active. Values are LookContrast /
// LookSelection / LookTabs ordinals; the stroke in hundredths of a DIP.
struct ThemeAppearance {
    std::optional<int> contrast;
    std::optional<int> selection;
    std::optional<int> tabs;
    std::optional<bool> icon_two_tone;
    std::optional<int> icon_stroke;
    // icons.tones: a command category's accent-part colour, 0xRRGGBB or -1 for
    // Pulse's own; indexed by command_icons::Tone (Nav .. Place, 1..7).
    std::array<int32_t, 8> icon_tones{-1, -1, -1, -1, -1, -1, -1, -1};

    bool AnyTone() const noexcept {
        for (const int32_t tone : icon_tones) if (tone >= 0) return true;
        return false;
    }
    bool Any() const noexcept {
        return contrast.has_value() || selection.has_value() || tabs.has_value() ||
               icon_two_tone.has_value() || icon_stroke.has_value() || AnyTone();
    }
};

// The manifest names for icons.tones, in command_icons::Tone order from Nav.
inline constexpr const char* kLookToneNames[7] = {"nav", "clip", "new", "edit", "danger", "view", "place"};

inline constexpr float kLookIconStrokeDefault = 1.75f;
inline constexpr int kLookIconStrokeMin = 125;  // hundredths of a DIP on the 24-unit canvas
inline constexpr int kLookIconStrokeMax = 225;
inline constexpr int kLookIconStrokeStep = 25;

namespace look_detail {
inline std::atomic<int> contrast{1};
inline std::atomic<int> selection{0};
inline std::atomic<int> tabs{0};
inline std::atomic<bool> icon_two_tone{true};
inline std::atomic<int> icon_stroke{175};
// icons.tones in effect (ThemeAppearance::icon_tones): 0xRRGGBB, or -1 for Pulse's own.
inline std::atomic<int32_t> icon_tones[8]{-1, -1, -1, -1, -1, -1, -1, -1};
}  // namespace look_detail

inline int NormalizeLookIconStroke(int hundredths) noexcept {
    const int clamped = std::clamp(hundredths, kLookIconStrokeMin, kLookIconStrokeMax);
    return kLookIconStrokeMin + (clamped - kLookIconStrokeMin + kLookIconStrokeStep / 2) /
                                    kLookIconStrokeStep * kLookIconStrokeStep;
}

inline LookContrast CurrentLookContrast() noexcept {
    return static_cast<LookContrast>(look_detail::contrast.load(std::memory_order_relaxed));
}
inline LookSelection CurrentLookSelection() noexcept {
    return static_cast<LookSelection>(look_detail::selection.load(std::memory_order_relaxed));
}
inline LookTabs CurrentLookTabs() noexcept {
    return static_cast<LookTabs>(look_detail::tabs.load(std::memory_order_relaxed));
}
inline bool CurrentLookIconTwoTone() noexcept { return look_detail::icon_two_tone.load(std::memory_order_relaxed); }
// The icon line width relative to the default (1 = 1.75).
inline float CurrentLookIconStrokeScale() noexcept {
    return static_cast<float>(look_detail::icon_stroke.load(std::memory_order_relaxed)) / 175.0f;
}

// A command category's accent-part colour from the theme pack (0xRRGGBB), or -1
// for Pulse's own; tone is a command_icons::Tone ordinal.
inline int32_t CurrentLookIconTone(size_t tone) noexcept {
    return tone < 8 ? look_detail::icon_tones[tone].load(std::memory_order_relaxed) : -1;
}
// True when a tone changed.
inline bool SetLookIconTones(const std::array<int32_t, 8>& tones) noexcept {
    bool changed = false;
    for (size_t i = 0; i < tones.size(); ++i) changed |= look_detail::icon_tones[i].exchange(tones[i]) != tones[i];
    return changed;
}

// True when anything changed (the caller rebuilds its theme and repaints).
inline bool SetLook(int contrast, int selection, int tabs, bool icon_two_tone, int icon_stroke) noexcept {
    using namespace look_detail;
    contrast = std::clamp(contrast, 0, 2);
    selection = std::clamp(selection, 0, 2);
    tabs = std::clamp(tabs, 0, 2);
    icon_stroke = NormalizeLookIconStroke(icon_stroke);
    bool changed = false;
    changed |= look_detail::contrast.exchange(contrast) != contrast;
    changed |= look_detail::selection.exchange(selection) != selection;
    changed |= look_detail::tabs.exchange(tabs) != tabs;
    changed |= look_detail::icon_two_tone.exchange(icon_two_tone) != icon_two_tone;
    changed |= look_detail::icon_stroke.exchange(icon_stroke) != icon_stroke;
    return changed;
}

}  // namespace pulse::ui
