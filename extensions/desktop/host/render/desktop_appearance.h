#pragma once

#include "host/model/desktop_model.h"
#include "../../../../src/ui/FluentTokens.h"
#include "../../../../src/ui/window_material.h"

#include <algorithm>
#include <cmath>

namespace pulse::desktop::render {

struct AlignedRoundedRect {
    D2D1_RECT_F rect_dip{};
    float radius_dip = 0.0f;
    float x_px = 0.0f;
    float y_px = 0.0f;
    float w_px = 0.0f;
    float h_px = 0.0f;
    float radius_px = 0.0f;
};

// Single source of truth for rounded-rect / capsule geometry shared across
// HostBackdropLayer (WUC), exterior shadow, surface fill/noise, border stroke,
// and Liquid Glass at 100%/125%/150%/200% DPI.
inline AlignedRoundedRect AlignRoundedRectToPixels(const D2D1_RECT_F& rect_dip,
                                                   float radius_dip,
                                                   float scale) noexcept {
    const float s = (std::isfinite(scale) && scale > 0.01f) ? scale : 1.0f;
    const float l_px = std::round(rect_dip.left * s);
    const float t_px = std::round(rect_dip.top * s);
    const float r_px = std::round(rect_dip.right * s);
    const float b_px = std::round(rect_dip.bottom * s);
    const float w_px = std::max(0.0f, r_px - l_px);
    const float h_px = std::max(0.0f, b_px - t_px);
    const float max_rad_px = std::min(w_px, h_px) * 0.5f;
    const float raw_rad_px = std::isfinite(radius_dip) ? (radius_dip * s) : 0.0f;
    const float rad_px = std::clamp(std::round(raw_rad_px * 2.0f) * 0.5f, 0.0f, max_rad_px);
    return AlignedRoundedRect{
        D2D1::RectF(l_px / s, t_px / s, r_px / s, b_px / s),
        rad_px / s,
        l_px, t_px, w_px, h_px, rad_px
    };
}

inline uint32_t ColorToArgb(D2D1_COLOR_F color) noexcept {
    const auto channel = [](float value) {
        return static_cast<uint32_t>(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
    };
    return (channel(color.a) << 24) | (channel(color.r) << 16) |
           (channel(color.g) << 8) | channel(color.b);
}

struct CardMaterialProfile {
    float tint_opacity;
    float luminosity_opacity;
};

// Desktop flyout / menu Acrylic profile (Windows.UI.Composition HostBackdropBrush graph).
// Note: in HostBackdropLayer's WinUI-aligned WUC BlendEffect graph, `luminosity_opacity` drives
// D2D1_BLEND_MODE_COLOR (Win2D/WUC Luminosity — clamps backdrop brightness into the theme's
// readable band) while `tint_opacity` drives D2D1_BLEND_MODE_LUMINOSITY (Win2D/WUC Color — chroma tinting).
// Keeping `luminosity_opacity` in Win11's readability range guarantees WCAG AA/AAA contrast for
// theme text over pitch-black or pure-white behind-window content while preserving live blur.
inline CardMaterialProfile CardAcrylicProfile(bool dark, uint8_t opacity_percent) noexcept {
    const float surface = std::clamp(static_cast<float>(opacity_percent) / 100.0f, 0.30f, 1.0f);
    return dark ? CardMaterialProfile{0.22f + 0.24f * surface,
                                      0.72f + 0.18f * surface}
                : CardMaterialProfile{0.16f + 0.24f * surface,
                                      0.68f + 0.20f * surface};
}

// Desktop Acrylic cards sit on the wallpaper all day and remain visibly translucent, while
// locking enough luminosity (Win11 WUC Luminosity Blend) that theme text stays readable across
// black/white wallpapers without per-card black/white ink flipping.
inline CardMaterialProfile CardSurfaceProfile(bool dark, uint8_t opacity_percent, bool flow_bar = false) noexcept {
    const float surface = std::clamp(static_cast<float>(opacity_percent) / 100.0f, 0.30f, 1.0f);
    const float op_norm = (surface - 0.30f) / 0.70f;
    // A full-width rail needs less white/black wash than a text-heavy card.
    // Keep the same thickness control and let the blurred backdrop supply the colour.
    if (flow_bar) {
        return {0.10f + 0.14f * op_norm, (dark ? 0.34f : 0.28f) + 0.32f * op_norm};
    }
    return dark ? CardMaterialProfile{0.16f + 0.22f * op_norm,
                                      0.70f + 0.18f * op_norm}
                : CardMaterialProfile{0.12f + 0.22f * op_norm,
                                      0.66f + 0.20f * op_norm};
}

inline D2D1_COLOR_F CardMaterialTint(bool dark, bool flow_bar = false) noexcept {
    if (flow_bar) return ui::HexColor(dark ? 0x19202Bu : 0xE6ECF4u);
    return ui::HexColor(dark ? 0x202226u : 0xFFFFFFu);
}

// Desktop Mica / MicaAlt keep wallpaper hue and spatial variation visible while clamping
// luminance into the active theme's readable band (matching Win11 Fluent 2 theme ink).
inline CardMaterialProfile CardMicaProfile(bool alternate, bool dark) noexcept {
    if (alternate) return {dark ? 0.86f : 0.84f,
                           dark ? 0.34f : 0.44f};
    return {dark ? 0.78f : 0.72f,
            dark ? 0.58f : 0.52f};
}

struct SystemAppearance {
    bool dark = false;
    bool transparency = true;
    uint32_t accent_argb = 0xFF0078D4u;
};

// Live query of Windows' Light/Dark shell theme (refreshes uxtheme's per-process cache and
// reads HKCU Personalize directly so WM_SETTINGCHANGE theme toggles take effect immediately).
inline bool ReadWindowsSystemDarkMode() noexcept {
    if (HMODULE uxtheme = GetModuleHandleW(L"uxtheme.dll")) {
        using RefreshFn = void(WINAPI*)();
        if (const auto refresh = reinterpret_cast<RefreshFn>(GetProcAddress(uxtheme, MAKEINTRESOURCEA(104)))) {
            refresh();
        }
    }
    DWORD light = 1;
    DWORD size = sizeof(light);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"SystemUsesLightTheme",
                     RRF_RT_REG_DWORD, nullptr, &light, &size) == ERROR_SUCCESS) {
        return light == 0;
    }
    size = sizeof(light);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme",
                     RRF_RT_REG_DWORD, nullptr, &light, &size) == ERROR_SUCCESS) {
        return light == 0;
    }
    return ui::ShouldUseDarkMode(ui::ThemeMode::Auto);
}

// Only call at initialization or system notifications, never in the drawing loop.
inline SystemAppearance ReadSystemAppearance() noexcept {
    SystemAppearance result;
    result.dark = ReadWindowsSystemDarkMode();
    result.accent_argb = ColorToArgb(ui::GetAccentColor());
    result.transparency = ui::SystemAllowsPopupAcrylic();
    return result;
}

} // namespace pulse::desktop::render
