// FluentTokens.h — Win11 Fluent design tokens (ui.md §3).
// Dark / light / high-contrast instances; runtime switches by pointer.
#pragma once
#include <d2d1_3.h>
#include <dwrite_3.h>
#include <windows.h>
#include <dwmapi.h>
#include <cmath>
#include <algorithm>
#include "high_contrast_state.h"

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
    // File selection in the focused pane, independent of the app accent.
    // The gradient is strongest beside the indicator and fades toward the right.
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

inline constexpr uint32_t DefaultFileSelectionRgb(bool dark) noexcept {
    return dark ? 0x8FC8FFu : 0x17599Eu;
}

inline D2D1_COLOR_F FileSelectionColor(const Theme& theme, int custom_rgb) noexcept {
    return custom_rgb >= 0 && custom_rgb <= 0xFFFFFF
        ? HexColor(static_cast<uint32_t>(custom_rgb)) : theme.list_selected_outline;
}

struct FileSelectionColors {
    D2D1_COLOR_F start, end, indicator;
};

inline FileSelectionColors ResolveFileSelectionColors(const Theme& theme, int custom_rgb,
    bool active, bool high_contrast, bool over_wallpaper) noexcept {
    if (high_contrast)
        return {theme.fill_selected, theme.fill_selected, theme.list_selected_outline};
    if (!active) {
        const auto fill = over_wallpaper ? MixColor(theme.surface_card, theme.text, 0.17f)
                                         : theme.fill_selected_inactive;
        return {fill, fill, WithAlpha(theme.text, 0.42f)};
    }

    const auto color = FileSelectionColor(theme, custom_rgb);
    const auto plate = [&](float alpha) {
        const auto tint = WithAlpha(color, alpha);
        // Use the pane surface under the tint so the wallpaper does not
        // determine the contrast between a selected filename and its plate.
        return over_wallpaper ? BlendOver(tint, theme.surface_card) : tint;
    };
    return {plate(theme.list_selected_start.a), plate(theme.list_selected_end.a), color};
}

inline Theme MakeTheme(bool dark, D2D1_COLOR_F accent) noexcept {
    Theme t{};
    // Keep the stored accent hue in both themes.
    t.accent = accent;
    AccentShades shades = DeriveAccentShades(t.accent);
    t.accent_hover = shades.light1;
    t.accent_pressed = shades.dark1;
    t.accent_text = AutoAccentText(t.accent);
    t.danger = HexColor(0xC42B1C);
    t.danger_hover = WithAlpha(HexColor(0xC42B1C), 0.85f);
    t.list_selected_outline = HexColor(DefaultFileSelectionRgb(dark));

    if (dark) {
        t.bg = HexColor(0x1A1A1A);
        t.text = HexColor(0xFFFFFF);
        t.text_secondary = WithAlpha(HexColor(0xFFFFFF), 0.6063f);
        t.text_disabled = WithAlpha(HexColor(0xFFFFFF), 0.40f);

        t.fill_hover = WithAlpha(HexColor(0xFFFFFF), 0.08f);
        t.fill_pressed = WithAlpha(HexColor(0xFFFFFF), 0.06f);
        t.fill_selected = WithAlpha(accent, 0.15f);
        t.fill_selected_inactive = WithAlpha(HexColor(0xFFFFFF), 0.08f);
        t.list_selected_start = WithAlpha(t.list_selected_outline, 0.34f);
        t.list_selected_end = WithAlpha(t.list_selected_outline, 0.22f);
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
        t.tab_bg = HexColor(0x1E1E1E);
        t.tab_active_bg = HexColor(0x2C2C2C);
        t.address_bg = HexColor(0x202020);
        t.status_bg = HexColor(0x151515);
        t.icon_folder = HexColor(0xFFCD70);
        t.icon_file = HexColor(0x78B0E8);
        t.fps_bg = WithAlpha(HexColor(0x000000), 0.60f);
        t.fps_text = HexColor(0xFFFFFF);
    } else {
        t.bg = HexColor(0xF3F5F1);
        t.text = HexColor(0x303B50);
        t.text_secondary = HexColor(0x66748A);
        t.text_disabled = HexColor(0x929CAE);

        t.fill_hover = WithAlpha(HexColor(0x527D70), 0.055f);
        t.fill_pressed = WithAlpha(HexColor(0x527D70), 0.09f);
        t.fill_selected = WithAlpha(accent, 0.095f);
        t.fill_selected_inactive = WithAlpha(HexColor(0x71877B), 0.075f);
        t.list_selected_start = WithAlpha(t.list_selected_outline, 0.24f);
        t.list_selected_end = WithAlpha(t.list_selected_outline, 0.12f);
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
    return t;
}

inline Theme MakeHighContrastTheme() noexcept {
    Theme t{};
    t.accent = HexColor(0x0078D4);
    t.accent_hover = HexColor(0x005A9E);
    t.accent_pressed = HexColor(0x004578);
    t.accent_text = HexColor(0xFFFFFF);
    t.danger = HexColor(0xC42B1C);
    t.danger_hover = HexColor(0xA51910);

    // High contrast uses system colors without transparency.
    auto sys = [](int idx) { return HexColor((uint32_t)GetSysColor(idx)); };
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
