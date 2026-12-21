// FluentTokens.h — Win11 Fluent design tokens (ui.md §3).
// Dark / light / high-contrast instances; runtime switches by pointer.
#pragma once
#include <d2d1_3.h>
#include <dwrite_3.h>
#include <windows.h>
#include <dwmapi.h>
#include <cmath>
#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "high_contrast_state.h"
#include "theme_look.h"
#include "theme_tokens.h"
#include "window_effect_support.h"
#include "window_glass_settings.h"
#include "window_glass_tint.h"

namespace pulse::ui {

inline D2D1_COLOR_F HexColor(uint32_t rgb, float a = 1.0f) noexcept {
    return D2D1::ColorF(
        ((rgb >> 16) & 0xFF) / 255.0f,
        ((rgb >> 8) & 0xFF) / 255.0f,
        (rgb & 0xFF) / 255.0f,
        a);
}

inline D2D1_COLOR_F WithAlpha(D2D1_COLOR_F c, float a) noexcept {
    c.a = a;
    return c;
}

inline D2D1_COLOR_F BlendOver(D2D1_COLOR_F src, D2D1_COLOR_F dst) noexcept {
    const float a = std::clamp(src.a, 0.0f, 1.0f);
    const float ia = 1.0f - a;
    D2D1_COLOR_F out;
    out.r = src.r * a + dst.r * ia;
    out.g = src.g * a + dst.g * ia;
    out.b = src.b * a + dst.b * ia;
    out.a = 1.0f;
    return out;
}

// Per-channel mix of two colors; t = 0 gives a, 1 gives b. The result is opaque.
inline D2D1_COLOR_F MixColor(D2D1_COLOR_F a, D2D1_COLOR_F b, float t) noexcept {
    D2D1_COLOR_F out;
    out.r = a.r + (b.r - a.r) * t;
    out.g = a.g + (b.g - a.g) * t;
    out.b = a.b + (b.b - a.b) * t;
    out.a = 1.0f;
    return out;
}

struct AccentShades {
    D2D1_COLOR_F dark3;
    D2D1_COLOR_F dark2;
    D2D1_COLOR_F dark1;
    D2D1_COLOR_F light1;
    D2D1_COLOR_F light2;
    D2D1_COLOR_F light3;
};

inline void RgbToHsv(D2D1_COLOR_F c, float& h, float& s, float& v) noexcept {
    float r = c.r, g = c.g, b = c.b;
    float mx = std::max({r, g, b});
    float mn = std::min({r, g, b});
    float d = mx - mn;
    v = mx;
    s = mx == 0.0f ? 0.0f : d / mx;
    if (d == 0.0f) {
        h = 0.0f;
    } else if (mx == r) {
        h = std::fmod((g - b) / d + 6.0f, 6.0f);
    } else if (mx == g) {
        h = (b - r) / d + 2.0f;
    } else {
        h = (r - g) / d + 4.0f;
    }
    h *= 60.0f;
}

inline D2D1_COLOR_F HsvToRgb(float h, float s, float v) noexcept {
    float c = v * s;
    float x = c * (1.0f - std::abs(std::fmod(h / 60.0f, 2.0f) - 1.0f));
    float m = v - c;
    D2D1_COLOR_F r{};
    r.a = 1.0f;
    if (h < 60.0f)       { r.r = c; r.g = x; r.b = 0; }
    else if (h < 120.0f) { r.r = x; r.g = c; r.b = 0; }
    else if (h < 180.0f) { r.r = 0; r.g = c; r.b = x; }
    else if (h < 240.0f) { r.r = 0; r.g = x; r.b = c; }
    else if (h < 300.0f) { r.r = x; r.g = 0; r.b = c; }
    else                 { r.r = c; r.g = 0; r.b = x; }
    r.r += m; r.g += m; r.b += m;
    return r;
}

inline AccentShades DeriveAccentShades(D2D1_COLOR_F accent) noexcept {
    float h, s, v;
    RgbToHsv(accent, h, s, v);
    AccentShades a{};
    // Darken/lighten by value; keep saturation somewhat.
    a.dark3  = HsvToRgb(h, std::min(1.0f, s * 1.05f), std::max(0.0f, v * 0.55f));
    a.dark2  = HsvToRgb(h, std::min(1.0f, s * 1.02f), std::max(0.0f, v * 0.70f));
    a.dark1  = HsvToRgb(h, s, std::max(0.0f, v * 0.85f));
    a.light1 = HsvToRgb(h, std::max(0.0f, s * 0.95f), std::min(1.0f, v * 1.12f));
    a.light2 = HsvToRgb(h, std::max(0.0f, s * 0.90f), std::min(1.0f, v * 1.25f));
    a.light3 = HsvToRgb(h, std::max(0.0f, s * 0.85f), std::min(1.0f, v * 1.40f));
    return a;
}

inline D2D1_COLOR_F AutoAccentText(D2D1_COLOR_F accent) noexcept {
    // Perceived luminance; return white or black.
    float y = 0.2126f * accent.r + 0.7152f * accent.g + 0.0722f * accent.b;
    return y < 0.5f ? HexColor(0xFFFFFF) : HexColor(0x000000);
}

// Layout metrics in DIPs at 100% scale. Scaled at use (SetScale, etc.).
inline constexpr float kTitleBarHeight = 48.0f;
inline constexpr float kTabRowHeight = 44.0f;
// Dialogs and secondary windows: one title bar height, and caption buttons
// (close, minimize) of one size that fill it. Headers taller than this (a
// toolbar in the header) keep the buttons this size, at the top.
inline constexpr float kDialogTitleBarHeight = 40.0f;
inline constexpr float kCaptionButtonWidth = 46.0f;

// ---------------------------------------------------------------------------
// Resolved runtime theme (colors already premultiplied by desired alpha).
// ---------------------------------------------------------------------------
struct Theme {
    D2D1_COLOR_F bg;
    D2D1_COLOR_F text;
    D2D1_COLOR_F text_secondary;
    D2D1_COLOR_F text_disabled;

    D2D1_COLOR_F fill_hover;
    D2D1_COLOR_F fill_pressed;
    D2D1_COLOR_F fill_selected;
    // Selection in a split pane that does not have focus: neutral, so only the
    // focused pane carries the accent.
    D2D1_COLOR_F fill_selected_inactive;
    // File list selection in the focused pane (#78): an accent gradient that is
    // strongest beside the indicator bar and fades toward the row's right edge,
    // plus the stroke for Settings > File list > Outline selected items.
    D2D1_COLOR_F list_selected_start;
    D2D1_COLOR_F list_selected_end;
    D2D1_COLOR_F list_selected_outline;
    D2D1_COLOR_F fill_input;
    D2D1_COLOR_F fill_input_hover;
    D2D1_COLOR_F fill_input_focus;
    D2D1_COLOR_F fill_input_disabled;

    D2D1_COLOR_F stroke_card;
    D2D1_COLOR_F stroke_divider;
    D2D1_COLOR_F stroke_input_bottom;

    D2D1_COLOR_F surface_flyout;
    D2D1_COLOR_F surface_pane_inactive;
    // Window layers: the title strip, one sheet shared by the active tab,
    // toolbar, sidebar and status bar, and cards for panes and details.
    D2D1_COLOR_F surface_title;
    D2D1_COLOR_F surface_sheet;
    D2D1_COLOR_F surface_card;

    D2D1_COLOR_F accent;
    D2D1_COLOR_F accent_hover;
    D2D1_COLOR_F accent_pressed;
    D2D1_COLOR_F accent_text;

    D2D1_COLOR_F danger;
    D2D1_COLOR_F danger_hover;
    D2D1_COLOR_F success;
    D2D1_COLOR_F warning;
    D2D1_COLOR_F info;

    // Legacy convenience aliases used by older code paths.
    D2D1_COLOR_F header_bg;
    D2D1_COLOR_F header_sep;
    D2D1_COLOR_F hover_bg;
    D2D1_COLOR_F selection_bg;
    D2D1_COLOR_F scrollbar_thumb;
    D2D1_COLOR_F tab_bg;
    D2D1_COLOR_F tab_active_bg;
    D2D1_COLOR_F address_bg;
    D2D1_COLOR_F status_bg;
    D2D1_COLOR_F icon_folder;
    D2D1_COLOR_F icon_file;
    D2D1_COLOR_F fps_bg;
    D2D1_COLOR_F fps_text;

    // Geometric tokens (DIPs at 100% scale).
    float radius_window = 12.0f;
    float radius_flyout = 12.0f;
    float radius_control = 8.0f;
    float spacing_unit = 4.0f;
    float row_list = 28.0f;
    float row_header = 32.0f;
    float row_menu = 36.0f;
    float padding_cell = 12.0f;
    float titlebar_height = kTitleBarHeight;
    float toolbar_height = 40.0f;
    float statusbar_height = 24.0f;
    float sidebar_width = 224.0f;
    float scrollbar_silent = 2.0f;
    float scrollbar_hover = 6.0f;
    float focus_ring = 2.0f;
};

// ---------------------------------------------------------------------------
// Theme packs (manifest contributes.themes): the chosen theme's colors, laid
// over every MakeTheme result. Set on the UI thread; any thread may read it.
// Palettes are immutable and kept for the process lifetime, so a reader that
// loaded the old pointer keeps a valid one (a few hundred bytes per change).
// ---------------------------------------------------------------------------
// Optional wallpaper and window-material recipe carried by an active theme pack
// (manifest contributes.themes[].wallpaper / material). Never mutates AppPrefs:
// when the theme is deactivated, user wallpaper/material preferences restore
// losslessly.
// A theme pack's liquid-glass recipe (manifest material.glass). Optics override
// the user's 液态玻璃 settings while the theme is active; rate, menus, pointer,
// battery and sync stay the user's. The tints colour the glass (window_glass_tint.h).
struct ThemeGlassOverride {
    std::optional<int> preset;  // WindowGlassSettings preset id: 5 clear, 1 balanced, 3 frosted, 2 prism
    std::optional<int> opacity;  // 0..100
    std::optional<int> thickness, dispersion, glare, angle, frost;
    std::optional<double> ior;
    D2D1_COLOR_F tint_light{0, 0, 0, 0};  // for light glass; alpha = strength
    D2D1_COLOR_F tint_dark{0, 0, 0, 0};   // for dark glass; alpha = strength

    bool HasOptics() const noexcept {
        return thickness.has_value() || ior.has_value() || dispersion.has_value() || glare.has_value() ||
               angle.has_value() || frost.has_value();
    }
    bool Any() const noexcept {
        return preset.has_value() || opacity.has_value() || HasOptics() || tint_light.a > 0.0f ||
               tint_dark.a > 0.0f;
    }
    // The user's settings with this recipe on top.
    void ApplyTo(WindowGlassSettings& g) const {
        if (preset.has_value()) g.ApplyPreset(*preset);
        if (opacity.has_value()) g.opacity = *opacity;
        if (HasOptics()) {
            g.custom = true;
            if (thickness.has_value()) g.thickness = *thickness;
            if (ior.has_value()) g.ior = *ior;
            if (dispersion.has_value()) g.dispersion = *dispersion;
            if (glare.has_value()) g.glare = *glare;
            if (angle.has_value()) g.angle = *angle;
            if (frost.has_value()) g.frost = *frost;
        }
        g.Normalize();
    }
};

struct ThemeMaterialOverride {
    // Verified absolute local paths inside the package directory; empty when unset or rejected.
    std::wstring wallpaper_light;
    std::wstring wallpaper_dark;
    std::optional<WindowEffect> effect;
    std::optional<int> panel_transparency;  // 0..90 (AppPrefs::wallpaper_look)
    std::optional<int> wallpaper_blur;      // 0..40 (AppPrefs::wallpaper_blur)
    std::optional<int> frame_transparency;  // 0..100 (AppPrefs::frame_transparency)
    ThemeGlassOverride glass;               // liquid-glass recipe
    uint64_t generation = 0;                // bumps on theme switch / dev reload

    bool HasWallpaper(bool dark) const noexcept {
        return !(dark ? wallpaper_dark : wallpaper_light).empty();
    }
    const std::wstring& WallpaperFor(bool dark) const noexcept {
        return dark ? wallpaper_dark : wallpaper_light;
    }
    bool Any() const noexcept {
        return !wallpaper_light.empty() || !wallpaper_dark.empty() ||
               effect.has_value() || panel_transparency.has_value() ||
               wallpaper_blur.has_value() || frame_transparency.has_value() || glass.Any();
    }
};

struct EffectiveMaterialConfig {
    WindowEffect effect = WindowEffect::MicaAlt;
    std::wstring background_image;
    int panel_transparency = 50;  // 0..90 (AppPrefs::wallpaper_look)
    int wallpaper_blur = 14;      // 0..40 (AppPrefs::wallpaper_blur)
    int frame_transparency = 10;  // 0..100 (AppPrefs::frame_transparency)
    bool frame_from_theme = false;  // frame_transparency is the theme pack's own (material.frameTransparency)
    WindowGlassSettings glass;    // AppPrefs::window_glass, or the theme's recipe on top
    uint64_t theme_generation = 0;
    bool from_theme_pack = false;
    bool user_effect_override = false;
};

struct ThemePalette {
    std::wstring key;  // "package.id/theme.id"
    bool has_accent = false;
    D2D1_COLOR_F accent{};
    bool has_accent_dark = false;  // accentDark; else the dark look uses accent too
    D2D1_COLOR_F accent_dark{};
    std::array<bool, kThemeTokenCount> light_set{}, dark_set{};
    std::array<D2D1_COLOR_F, kThemeTokenCount> light{}, dark{};
    ThemeMetrics metrics{};
    ThemeMaterialOverride material{};
    ThemeAppearance appearance{};  // 微调's starting look (theme_look.h)
};

// Single source of truth for effective window effect: a theme pack's
// material.effect applies unless the user explicitly overrode it.
inline WindowEffect ResolveEffectiveWindowEffect(
    WindowEffect user_effect,
    bool user_effect_override,
    const ThemePalette* palette) noexcept {
    if (!user_effect_override && palette && palette->material.effect.has_value()) {
        return *palette->material.effect;
    }
    return user_effect;
}

// Overlays an active theme pack's ThemeMaterialOverride on top of user prefs
// without mutating AppPrefs. When palette is null or has no material override,
// user_config is returned untouched (lossless restoration on switch-back).
inline EffectiveMaterialConfig ResolveEffectiveMaterial(
    const EffectiveMaterialConfig& user_config,
    const ThemePalette* palette,
    bool dark) noexcept {
    EffectiveMaterialConfig out = user_config;
    out.from_theme_pack = false;
    out.theme_generation = 0;
    if (!palette || !palette->material.Any()) return out;
    const ThemeMaterialOverride& ov = palette->material;
    out.theme_generation = ov.generation;
    const WindowEffect resolved_effect =
        ResolveEffectiveWindowEffect(user_config.effect, user_config.user_effect_override, palette);
    if (!user_config.user_effect_override && ov.effect.has_value()) {
        out.effect = resolved_effect;
        out.from_theme_pack = true;
    }
    if (ov.HasWallpaper(dark)) {
        out.background_image = ov.WallpaperFor(dark);
        out.from_theme_pack = true;
    }
    if (ov.panel_transparency.has_value()) {
        out.panel_transparency = std::clamp(*ov.panel_transparency, 0, 90);
        out.from_theme_pack = true;
    }
    if (ov.wallpaper_blur.has_value()) {
        out.wallpaper_blur = std::clamp(*ov.wallpaper_blur, 0, 40);
        out.from_theme_pack = true;
    }
    if (ov.frame_transparency.has_value()) {
        out.frame_transparency = std::clamp(*ov.frame_transparency, 0, 100);
        out.frame_from_theme = true;
        out.from_theme_pack = true;
    }
    if (ov.glass.preset.has_value() || ov.glass.opacity.has_value() || ov.glass.HasOptics()) {
        ov.glass.ApplyTo(out.glass);
        out.from_theme_pack = true;
    }
    return out;
}

namespace theme_palette_detail {
inline std::atomic<const ThemePalette*> active{nullptr};
inline std::mutex& Lock() { static std::mutex m; return m; }
inline std::vector<std::unique_ptr<const ThemePalette>>& Retained() {
    static std::vector<std::unique_ptr<const ThemePalette>> kept;
    return kept;
}
}  // namespace theme_palette_detail

inline const ThemePalette* ActiveThemePalette() noexcept {
    return theme_palette_detail::active.load(std::memory_order_acquire);
}
// nullptr returns to Pulse's own colors.
inline void SetActiveThemePalette(std::unique_ptr<ThemePalette> palette) {
    std::lock_guard<std::mutex> guard(theme_palette_detail::Lock());
    const ThemePalette* raw = palette.get();
    if (palette) theme_palette_detail::Retained().push_back(std::move(palette));
    SetGlassTint(raw ? raw->material.glass.tint_light : D2D1_COLOR_F{},
                 raw ? raw->material.glass.tint_dark : D2D1_COLOR_F{});
    theme_palette_detail::active.store(raw, std::memory_order_release);
}

// Theme's colors in kThemeTokenNames order.
inline constexpr D2D1_COLOR_F Theme::* kThemeTokenMembers[] = {
    &Theme::bg, &Theme::text, &Theme::text_secondary, &Theme::text_disabled,
    &Theme::fill_hover, &Theme::fill_pressed, &Theme::fill_selected, &Theme::fill_selected_inactive,
    &Theme::list_selected_start, &Theme::list_selected_end, &Theme::list_selected_outline, &Theme::fill_input,
    &Theme::fill_input_hover, &Theme::fill_input_focus, &Theme::stroke_card, &Theme::stroke_divider,
    &Theme::stroke_input_bottom, &Theme::surface_title, &Theme::surface_sheet, &Theme::surface_card,
    &Theme::surface_flyout, &Theme::danger, &Theme::icon_folder, &Theme::icon_file,
    &Theme::scrollbar_thumb, &Theme::header_bg, &Theme::tab_bg, &Theme::tab_active_bg,
    &Theme::status_bg, &Theme::address_bg,
    &Theme::surface_pane_inactive, &Theme::fill_input_disabled, &Theme::accent_hover, &Theme::accent_pressed,
    &Theme::accent_text, &Theme::success, &Theme::warning, &Theme::info,
};
static_assert(std::size(kThemeTokenMembers) == kThemeTokenCount, "one Theme member per theme token");

inline D2D1_COLOR_F ThemeColorFromRgba(uint32_t rgba) noexcept {
    return HexColor(rgba >> 8, static_cast<float>(rgba & 0xFFu) / 255.0f);
}

// The set tokens replace Pulse's colors (accentHover/accentPressed/accentText
// override the auto-derived accent shades only when explicitly set); aliases
// older code reads follow the tokens they stand for unless the theme sets them
// too. Optional geometry metrics are clamped before overriding Theme defaults.
inline void ApplyThemePalette(Theme& t, const ThemePalette& palette, bool dark) noexcept {
    const auto& set = dark ? palette.dark_set : palette.light_set;
    const auto& colors = dark ? palette.dark : palette.light;
    const auto token = [](std::string_view name) noexcept { return static_cast<size_t>(ThemeTokenIndex(name)); };
    for (size_t i = 0; i < kThemeTokenCount; ++i)
        if (set[i]) t.*kThemeTokenMembers[i] = colors[i];
    if (set[token("fillHover")]) t.hover_bg = t.fill_hover;
    if (set[token("fillSelected")]) t.selection_bg = t.fill_selected;
    if (set[token("strokeDivider")]) t.header_sep = t.stroke_divider;
    if (set[token("danger")]) t.danger_hover = WithAlpha(t.danger, t.danger.a * 0.85f);

    const auto clamp_metric = [](float value, float lo, float hi, float fallback) noexcept {
        return std::isfinite(value) ? std::clamp(value, lo, hi) : fallback;
    };
    if (palette.metrics.radius_window) {
        t.radius_window = clamp_metric(*palette.metrics.radius_window,
            kThemeMetricRadiusWindowMin, kThemeMetricRadiusWindowMax, t.radius_window);
    }
    if (palette.metrics.radius_control) {
        t.radius_control = clamp_metric(*palette.metrics.radius_control,
            kThemeMetricRadiusControlMin, kThemeMetricRadiusControlMax, t.radius_control);
    }
    if (palette.metrics.radius_flyout) {
        t.radius_flyout = clamp_metric(*palette.metrics.radius_flyout,
            kThemeMetricRadiusFlyoutMin, kThemeMetricRadiusFlyoutMax, t.radius_flyout);
    }
    if (palette.metrics.focus_ring) {
        t.focus_ring = clamp_metric(*palette.metrics.focus_ring,
            kThemeMetricFocusRingMin, kThemeMetricFocusRingMax, t.focus_ring);
    }
    if (palette.metrics.scrollbar_width) {
        t.scrollbar_hover = clamp_metric(*palette.metrics.scrollbar_width,
            kThemeMetricScrollbarWidthMin, kThemeMetricScrollbarWidthMax, t.scrollbar_hover);
    }
}

enum class ThemeMode { Auto, Light, Dark };

inline bool ShouldUseDarkMode(ThemeMode overrideMode) noexcept {
    if (overrideMode == ThemeMode::Dark) return true;
    if (overrideMode == ThemeMode::Light) return false;
    using Fn = bool (WINAPI*)();
    HMODULE uxtheme = LoadLibraryW(L"uxtheme.dll");
    bool dark = false;
    if (uxtheme) {
        Fn should = reinterpret_cast<Fn>(GetProcAddress(uxtheme, MAKEINTRESOURCEA(132)));
        if (should) dark = should();
        FreeLibrary(uxtheme);
        if (should) return dark;
    }
    DWORD value = 1;
    DWORD size = sizeof(value);
    RegGetValueW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme",
        RRF_RT_REG_DWORD, nullptr, &value, &size);
    return value == 0;
}

inline D2D1_COLOR_F GetAccentColor() noexcept {
    DWORD color = 0;
    BOOL opaque = FALSE;
    if (SUCCEEDED(DwmGetColorizationColor(&color, &opaque))) {
        return HexColor(color, 1.0f);
    }
    return HexColor(0x0078D4);
}

#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif
#ifndef DWMWA_COLOR_NONE
#define DWMWA_COLOR_NONE 0xFFFFFFFEu
#endif
#ifndef DWMWA_CAPTION_COLOR
#define DWMWA_CAPTION_COLOR 35
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif
#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38
#endif
#ifndef DWMSBT_NONE
#define DWMSBT_NONE 1
#endif
#ifndef DWMSBT_MAINWINDOW
#define DWMSBT_MAINWINDOW 2
#endif
#ifndef DWMSBT_TRANSIENTWINDOW
#define DWMSBT_TRANSIENTWINDOW 3
#endif
#ifndef DWMSBT_TABBEDWINDOW
#define DWMSBT_TABBEDWINDOW 4
#endif

// Text boxes in high contrast use the system window colors, like the rest of the
// high-contrast theme; otherwise the window's own colors.
inline COLORREF HcEditText(COLORREF themed) noexcept {
    return IsHighContrast() ? GetSysColor(COLOR_WINDOWTEXT) : themed;
}

inline COLORREF HcEditBack(COLORREF themed) noexcept {
    return IsHighContrast() ? GetSysColor(COLOR_WINDOW) : themed;
}

// WM_CTLCOLOREDIT brush: the system window brush in high contrast (system-owned,
// never deleted; follows a high-contrast switch while open), else `themed`.
inline HBRUSH EditBackBrush(HBRUSH themed) noexcept {
    return IsHighContrast() ? GetSysColorBrush(COLOR_WINDOW) : themed;
}

// The common light/dark text-box pair.
inline COLORREF EditTextColor(bool dark) noexcept {
    return HcEditText(dark ? RGB(255, 255, 255) : RGB(26, 26, 26));
}

inline COLORREF EditBackColor(bool dark) noexcept {
    return HcEditBack(dark ? RGB(30, 30, 30) : RGB(255, 255, 255));
}

inline D2D1_COLOR_F ColorFromRef(COLORREF color) noexcept {
    return D2D1::ColorF(GetRValue(color) / 255.0f, GetGValue(color) / 255.0f,
                        GetBValue(color) / 255.0f);
}

inline void UpdateWindowTheme(HWND hwnd, bool dark) noexcept {
    BOOL darkValue = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkValue, sizeof(darkValue));
    const COLORREF border = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &border, sizeof(border));
}

// Pulse's colors with `palette` laid over them (null: Pulse's own); MakeTheme
// passes the active theme pack. The theme flyout previews other packs with it.
// 主题弹窗 › 微调 › 对比度 (theme_look.h). 高: secondary text closer to the text and
// hairlines drawn in it, so they read on any palette; 柔和: hairlines and secondary
// text eased back. 标准 leaves the theme as designed.
inline void ApplyLookContrast(Theme& t, LookContrast contrast) noexcept {
    if (contrast == LookContrast::High) {
        t.text_secondary = MixColor(t.surface_sheet, t.text, 0.84f);
        t.text_disabled = MixColor(t.surface_sheet, t.text, 0.66f);
        t.stroke_divider = WithAlpha(t.text, 0.20f);
        t.stroke_card = WithAlpha(t.text, 0.24f);
    } else if (contrast == LookContrast::Soft) {
        t.text_secondary = MixColor(t.surface_sheet, t.text_secondary, 0.85f);
        t.stroke_divider.a *= 0.55f;
        t.stroke_card.a *= 0.60f;
    } else {
        return;
    }
    t.header_sep = t.stroke_divider;
}

// For surfaces drawn with their own fixed shade (dialogs, previews, menus): the
// active theme pack's token for this look when the pack sets it, else fallback,
// so Pulse's own look is unchanged and a pack recolors every window.
inline bool ThemePackSets(std::string_view token, bool dark) noexcept {
    const ThemePalette* palette = ActiveThemePalette();
    const int index = ThemeTokenIndex(token);
    if (!palette || index < 0) return false;
    return dark ? palette->dark_set[static_cast<size_t>(index)] : palette->light_set[static_cast<size_t>(index)];
}
inline D2D1_COLOR_F ThemePackColorOr(std::string_view token, bool dark, D2D1_COLOR_F fallback) noexcept {
    if (!ThemePackSets(token, dark)) return fallback;
    const ThemePalette* palette = ActiveThemePalette();
    const size_t i = static_cast<size_t>(ThemeTokenIndex(token));
    return dark ? palette->dark[i] : palette->light[i];
}
// A pack's accent for one look: accentDark in the dark look when it sets one.
inline D2D1_COLOR_F ThemePaletteAccent(const ThemePalette& palette, bool dark) noexcept {
    return dark && palette.has_accent_dark ? palette.accent_dark : palette.accent;
}
// The pack's accent when it sets one, else fallback (for fixed-accent chrome).
inline D2D1_COLOR_F ThemePackAccentOr(bool dark, D2D1_COLOR_F fallback) noexcept {
    const ThemePalette* palette = ActiveThemePalette();
    return palette && palette->has_accent ? ThemePaletteAccent(*palette, dark) : fallback;
}
inline D2D1_COLOR_F ThemePackAccentOr(D2D1_COLOR_F fallback) noexcept {
    return ThemePackAccentOr(false, fallback);
}

// Status colours used as ink (text, glyphs, counts, progress and capacity bars,
// badges) rather than as a button fill. Theme::danger doubles as the danger
// button and close-button fill, so Pulse's own dark look keeps #C42B1C there
// and draws its ink lifted (#C42B1C reads under 3:1 on #202020). A theme pack's
// token wins, so its semantic colours reach every surface, not only the ones
// that read Theme. `own_dark` keeps a surface's own dark shade for Pulse's look.
inline D2D1_COLOR_F DangerInk(bool dark, D2D1_COLOR_F own_dark = HexColor(0xFF99A4)) noexcept {
    return ThemePackColorOr("danger", dark, dark ? own_dark : HexColor(0xC42B1C));
}
inline D2D1_COLOR_F SuccessInk(bool dark) noexcept {
    return ThemePackColorOr("success", dark, dark ? HexColor(0x6CCB5F) : HexColor(0x0F7B0F));
}
inline D2D1_COLOR_F WarningInk(bool dark) noexcept {
    return ThemePackColorOr("warning", dark, dark ? HexColor(0xFCE100) : HexColor(0x9D5D00));
}

// The caption close button's fill under the pointer (`hover`) and pressed. Its
// glyph is always white, so a danger colour too light to carry white text (dark
// theme packs set a pale danger to read as ink on dark surfaces) falls back to
// Windows' own close red instead of a pale fill with a white cross on it.
inline bool DangerTooLightForWhite(D2D1_COLOR_F danger) noexcept {
    return AutoAccentText(danger).r < 0.5f;  // black text reads better on it
}
inline D2D1_COLOR_F CaptionCloseFill(D2D1_COLOR_F danger, D2D1_COLOR_F danger_pressed, bool pressed) noexcept {
    if (DangerTooLightForWhite(danger))
        return pressed ? WithAlpha(HexColor(0xC42B1C), 0.85f) : HexColor(0xC42B1C);
    return pressed ? danger_pressed : danger;
}
inline D2D1_COLOR_F CaptionCloseFill(D2D1_COLOR_F danger) noexcept {
    return DangerTooLightForWhite(danger) ? HexColor(0xC42B1C) : danger;
}

inline Theme MakeThemeWith(bool dark, D2D1_COLOR_F accent, const ThemePalette* palette) noexcept {
    Theme t{};
    // Keep the stored accent hue in both themes.
    t.accent = accent;
    AccentShades shades = DeriveAccentShades(t.accent);
    t.accent_hover = shades.light1;
    t.accent_pressed = shades.dark1;
    t.accent_text = AutoAccentText(t.accent);
    t.danger = HexColor(0xC42B1C);
    t.danger_hover = WithAlpha(HexColor(0xC42B1C), 0.85f);

    if (dark) {
        t.success = HexColor(0x6CCB5F);
        t.warning = HexColor(0xFCE100);
        t.info = HexColor(0x60CDFF);

        t.bg = HexColor(0x1A1A1A);
        t.text = HexColor(0xFFFFFF);
        t.text_secondary = WithAlpha(HexColor(0xFFFFFF), 0.6063f);
        t.text_disabled = WithAlpha(HexColor(0xFFFFFF), 0.40f);

        t.fill_hover = WithAlpha(HexColor(0xFFFFFF), 0.08f);
        t.fill_pressed = WithAlpha(HexColor(0xFFFFFF), 0.06f);
        t.fill_selected = WithAlpha(accent, 0.15f);
        t.fill_selected_inactive = WithAlpha(HexColor(0xFFFFFF), 0.08f);
        // Lightened first: a dark or saturated accent at a plain alpha came out
        // darker than the white hover wash, so selected rows blended in (#78).
        const D2D1_COLOR_F lifted = MixColor(accent, HexColor(0xFFFFFF), 0.25f);
        t.list_selected_start = WithAlpha(lifted, 0.45f);
        t.list_selected_end = WithAlpha(lifted, 0.12f);
        t.list_selected_outline = MixColor(accent, HexColor(0xFFFFFF), 0.35f);
        t.fill_input = WithAlpha(HexColor(0xFFFFFF), 0.0605f);
        t.fill_input_hover = WithAlpha(HexColor(0xFFFFFF), 0.0837f);
        t.fill_input_focus = HexColor(0x1E1E1E);
        t.fill_input_disabled = WithAlpha(HexColor(0xFFFFFF), 0.0419f);

        t.stroke_card = WithAlpha(HexColor(0xFFFFFF), 0.045f);
        t.stroke_divider = WithAlpha(HexColor(0xFFFFFF), 0.06f);
        t.stroke_input_bottom = WithAlpha(HexColor(0xFFFFFF), 0.5442f);

        t.surface_flyout = HexColor(0x2B2B2B);
        t.surface_title = HexColor(0x1A1A1A);
        t.surface_sheet = HexColor(0x202020);
        t.surface_card = HexColor(0x272727);
        t.surface_pane_inactive = WithAlpha(HexColor(0xFFFFFF), 0.72f);

        t.header_bg = HexColor(0x1E1E1E);
        t.header_sep = WithAlpha(HexColor(0xFFFFFF), 0.08f);
        t.hover_bg = t.fill_hover;
        t.selection_bg = t.fill_selected;
        t.scrollbar_thumb = WithAlpha(HexColor(0xFFFFFF), 0.35f);
        // As the light look: the tab strip sits on the title bar, and one sheet
        // is shared by the active tab, toolbar and status bar (#2C2C2C left a
        // seam under a card tab; #151515 a band darker than the title bar).
        // The address bar is the input fill (white 6%) laid on that sheet.
        t.tab_bg = t.surface_title;
        t.tab_active_bg = t.surface_sheet;
        t.address_bg = HexColor(0x2D2D2D);
        t.status_bg = t.surface_sheet;
        t.icon_folder = HexColor(0xFFCD70);
        t.icon_file = HexColor(0x78B0E8);
        t.fps_bg = WithAlpha(HexColor(0x000000), 0.60f);
        t.fps_text = HexColor(0xFFFFFF);
    } else {
        t.success = HexColor(0x0F7B0F);
        t.warning = HexColor(0x9D5D00);
        t.info = HexColor(0x005FB8);

        t.bg = HexColor(0xF3F5F1);
        t.text = HexColor(0x303B50);
        t.text_secondary = HexColor(0x66748A);
        t.text_disabled = HexColor(0x929CAE);

        t.fill_hover = WithAlpha(HexColor(0x527D70), 0.055f);
        t.fill_pressed = WithAlpha(HexColor(0x527D70), 0.09f);
        t.fill_selected = WithAlpha(accent, 0.095f);
        t.fill_selected_inactive = WithAlpha(HexColor(0x71877B), 0.075f);
        t.list_selected_start = WithAlpha(accent, 0.30f);
        t.list_selected_end = WithAlpha(accent, 0.08f);
        t.list_selected_outline = WithAlpha(accent, 1.0f);
        t.fill_input = WithAlpha(HexColor(0xFFFFFF), 0.90f);
        t.fill_input_hover = HexColor(0xFFFFFF);
        t.fill_input_focus = HexColor(0xFFFFFF);
        t.fill_input_disabled = WithAlpha(HexColor(0xF2F5F0), 0.65f);

        t.stroke_card = HexColor(0xDCE3D9);
        t.stroke_divider = HexColor(0xE5EAE3);
        t.stroke_input_bottom = WithAlpha(HexColor(0xA6B5A9), 0.65f);

        t.surface_flyout = HexColor(0xFFFFFF);
        t.surface_pane_inactive = WithAlpha(HexColor(0x000000), 0.61f);
        t.surface_title = HexColor(0xF1F3EE);
        t.surface_sheet = HexColor(0xF7F8F4);
        t.surface_card = HexColor(0xFFFFFF);

        t.header_bg = HexColor(0xF7F8F4);
        t.header_sep = t.stroke_divider;
        t.hover_bg = t.fill_hover;
        t.selection_bg = t.fill_selected;
        t.scrollbar_thumb = WithAlpha(HexColor(0x9BAF9E), 0.48f);
        t.tab_bg = t.surface_title;
        t.tab_active_bg = t.surface_sheet;
        t.address_bg = HexColor(0xFFFFFF);
        t.status_bg = t.surface_sheet;
        t.icon_folder = HexColor(0xBCA270);
        t.icon_file = HexColor(0x839FC4);
        t.fps_bg = WithAlpha(HexColor(0x303B50), 0.85f);
        t.fps_text = HexColor(0xFFFFFF);
    }
    if (palette) ApplyThemePalette(t, *palette, dark);
    ApplyLookContrast(t, CurrentLookContrast());
    return t;
}

inline Theme MakeTheme(bool dark, D2D1_COLOR_F accent) noexcept {
    return MakeThemeWith(dark, accent, ActiveThemePalette());
}

inline Theme MakeHighContrastTheme() noexcept {
    Theme t{};
    t.accent = HexColor(0x0078D4);
    t.accent_hover = HexColor(0x005A9E);
    t.accent_pressed = HexColor(0x004578);
    t.accent_text = HexColor(0xFFFFFF);
    t.danger = HexColor(0xC42B1C);
    t.danger_hover = HexColor(0xA51910);
    t.success = HexColor(0x0F7B0F);
    t.warning = HexColor(0x9D5D00);
    t.info = HexColor(0x005FB8);

    // High contrast uses system colors without transparency.
    auto sys = [](int idx) { return ColorFromRef(GetSysColor(idx)); };
    t.bg = sys(COLOR_WINDOW);
    t.text = sys(COLOR_WINDOWTEXT);
    t.text_secondary = sys(COLOR_GRAYTEXT);
    t.text_disabled = sys(COLOR_GRAYTEXT);

    t.fill_hover = sys(COLOR_HIGHLIGHT);
    t.fill_pressed = sys(COLOR_HIGHLIGHT);
    t.fill_selected = sys(COLOR_HIGHLIGHT);
    t.fill_selected_inactive = sys(COLOR_HIGHLIGHT);
    t.list_selected_start = t.fill_selected;
    t.list_selected_end = t.fill_selected;
    t.list_selected_outline = sys(COLOR_HIGHLIGHTTEXT);
    t.fill_input = sys(COLOR_WINDOW);
    t.fill_input_hover = sys(COLOR_WINDOW);
    t.fill_input_focus = sys(COLOR_WINDOW);
    t.fill_input_disabled = sys(COLOR_BTNFACE);

    t.stroke_card = sys(COLOR_WINDOWFRAME);
    t.stroke_divider = sys(COLOR_WINDOWFRAME);
    t.stroke_input_bottom = sys(COLOR_HIGHLIGHT);

    t.surface_flyout = sys(COLOR_WINDOW);
    t.surface_pane_inactive = sys(COLOR_GRAYTEXT);
    t.surface_title = sys(COLOR_WINDOW);
    t.surface_sheet = sys(COLOR_WINDOW);
    t.surface_card = sys(COLOR_WINDOW);

    t.header_bg = sys(COLOR_WINDOW);
    t.header_sep = sys(COLOR_WINDOWFRAME);
    t.hover_bg = t.fill_hover;
    t.selection_bg = t.fill_selected;
    t.scrollbar_thumb = sys(COLOR_WINDOWTEXT);
    t.tab_bg = sys(COLOR_BTNFACE);
    t.tab_active_bg = sys(COLOR_WINDOW);
    t.address_bg = sys(COLOR_WINDOW);
    t.status_bg = sys(COLOR_BTNFACE);
    t.icon_folder = sys(COLOR_WINDOWTEXT);
    t.icon_file = sys(COLOR_WINDOWTEXT);
    t.fps_bg = sys(COLOR_WINDOWTEXT);
    t.fps_text = sys(COLOR_WINDOW);
    return t;
}

} // namespace pulse::ui
