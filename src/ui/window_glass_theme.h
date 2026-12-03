#pragma once
// window_glass_theme.h — Adaptive Liquid Glass Chrome & Surface Theme synthesis.
// Converts per-zone backdrop metrics into a cohesive translucent glass Theme
// (ink polarity, frosted/translucent glass capsules, specular hairlines,
// contrast-aware micro-protection) while keeping non-glass modes untouched.

#include "FluentTokens.h"
#include "window_glass_backdrop.h"
#include <algorithm>
#include <cmath>
#include <type_traits>

namespace pulse::ui {

// Effective polarity from a resolved Theme (never rely on raw vm.dark inside
// glass-adapted UI components, because light theme over dark backdrop uses
// dark-glass polarity / light ink, and vice versa).
inline bool ThemeIsDark(const Theme& theme) noexcept {
    const float luma = 0.2126f * theme.bg.r + 0.7152f * theme.bg.g + 0.0722f * theme.bg.b;
    return luma < 0.5f;
}

inline float GlassPerceivedLuma(const D2D1_COLOR_F& c) noexcept {
    const float r = std::clamp(c.r, 0.0f, 1.0f);
    const float g = std::clamp(c.g, 0.0f, 1.0f);
    const float b = std::clamp(c.b, 0.0f, 1.0f);
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

inline float GlassSrgbToLinear(float c) noexcept {
    c = std::clamp(c, 0.0f, 1.0f);
    return c <= 0.04045f ? (c / 12.92f) : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

inline float GlassLinearLuminance(const D2D1_COLOR_F& c) noexcept {
    return 0.2126f * GlassSrgbToLinear(c.r)
         + 0.7152f * GlassSrgbToLinear(c.g)
         + 0.0722f * GlassSrgbToLinear(c.b);
}

inline float GlassContrastRatio(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b) noexcept {
    const float la = GlassLinearLuminance(a);
    const float lb = GlassLinearLuminance(b);
    return ((std::max)(la, lb) + 0.05f) / ((std::min)(la, lb) + 0.05f);
}

// Standalone input structure decoupled from backdrop headers; any struct with
// matching fields (such as GlassBackdropZoneMetrics) adapts via the template
// overload below.
struct GlassThemeMetrics {
    bool light_ink = false;      // true = light ink on dark/smoked glass; false = dark ink on light glass
    float mean_luma = 0.5f;      // perceived backdrop luma [0, 1]
    float spread = 0.0f;         // p90 - p10 dynamic range [0, 1]
    float veil_alpha = 0.0f;     // solved optical veil opacity [0, 1]
    bool valid = false;
};

enum class GlassZoneRole {
    Chrome,         // TitleTabBar, Toolbar, FavoritesBar, StatusBar, PaneHeader
    SidebarCard,    // L1 floating inset glass sidebar card
    FilePane,       // L2 frosted glass file list card
    DetailsPanel,   // L1/L2 frosted glass inspector card
    SettingsPage,   // Settings navigation & appearance cards
};

// High-contrast foreground accent suitable for text, icons, and hairlines on
// the active glass polarity, solved in true WCAG 2.1 linear luminance space so
// light-theme dark accents (e.g. #2F7D57) lift cleanly on dark/amber glass
// (>= 5:1) and brighten/deepen on frosted light glass (>= 4.8:1 even over tinted glass).
inline D2D1_COLOR_F GlassAccentInk(D2D1_COLOR_F accent, bool light_ink,
                                   float bg_linear_luma = -1.0f) noexcept {
    accent.a = 1.0f;
    if (light_ink) {
        const float worst_bg = bg_linear_luma >= 0.0f
            ? std::clamp(bg_linear_luma, 0.05f, 0.14f) : 0.10f;
        const float target_y = std::clamp(5.2f * (worst_bg + 0.05f) - 0.05f, 0.62f, 0.82f);
        const D2D1_COLOR_F lift = HexColor(0xF6FAFF);
        for (int step = 0; step < 18 && GlassLinearLuminance(accent) < target_y; ++step) {
            accent = MixColor(accent, lift, 0.14f);
        }
    } else {
        const float worst_bg = bg_linear_luma >= 0.0f
            ? std::clamp(bg_linear_luma, 0.28f, 0.50f) : 0.34f;
        const float target_y = std::clamp((worst_bg + 0.05f) / 5.0f - 0.05f, 0.015f, 0.036f);
        const D2D1_COLOR_F sink = HexColor(0x05080E);
        for (int step = 0; step < 18 && GlassLinearLuminance(accent) > target_y; ++step) {
            accent = MixColor(accent, sink, 0.16f);
        }
    }
    return accent;
}

// Translucent-rich primary CTA button fill (e.g. 新建文件夹 / 打开) so the primary
// action feels like sculpted colored glass with crisp white foreground text (>= 5.5:1),
// even when theme.accent has been lifted for dark-glass foreground readability.
inline D2D1_COLOR_F GlassPrimaryCtaFill(D2D1_COLOR_F accent, bool hovered, bool pressed,
                                        bool enabled, bool light_ink) noexcept {
    if (!enabled) {
        return light_ink ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f)
                         : D2D1::ColorF(0.06f, 0.09f, 0.14f, 0.09f);
    }
    accent.a = 1.0f;
    D2D1_COLOR_F base = accent;
    // If accent was lifted pastel for dark-glass foreground ink, restore rich hue
    // saturation before lowering luminance to a jewel-glass button range.
    if (GlassLinearLuminance(base) > 0.26f) {
        const float ch_min = (std::min)({base.r, base.g, base.b});
        const float ch_max = (std::max)({base.r, base.g, base.b});
        if (ch_max - ch_min > 0.02f) {
            const float cut = ch_min * 0.56f;
            base.r = std::clamp(base.r - cut, 0.0f, 1.0f);
            base.g = std::clamp(base.g - cut, 0.0f, 1.0f);
            base.b = std::clamp(base.b - cut, 0.0f, 1.0f);
        }
    }
    for (int step = 0; step < 12 && GlassLinearLuminance(base) > 0.145f; ++step) {
        base.r *= 0.86f;
        base.g *= 0.86f;
        base.b *= 0.86f;
    }
    for (int step = 0; step < 6 && GlassLinearLuminance(base) < 0.055f; ++step) {
        base = MixColor(base, HexColor(0xFFFFFF), 0.12f);
    }
    const AccentShades shades = DeriveAccentShades(base);
    D2D1_COLOR_F state_color = pressed ? shades.dark1 : hovered ? shades.light1 : base;
    if (GlassLinearLuminance(state_color) > 0.165f) {
        state_color = MixColor(state_color, HexColor(0x06100C), 0.16f);
    }
    const float alpha = pressed ? 0.80f : hovered ? 0.92f : 0.86f;
    return WithAlpha(state_color, alpha);
}

// Top specular highlight color for glass pills, active tabs, and CTA buttons.
// Calibrated to echo the crystal-bright Fresnel top edge of desktop Liquid Glass cards.
inline D2D1_COLOR_F GlassSpecularTopStroke(bool light_ink, bool elevated = false) noexcept {
    if (light_ink) {
        return D2D1::ColorF(1.0f, 1.0f, 1.0f, elevated ? 0.44f : 0.32f);
    }
    return D2D1::ColorF(1.0f, 1.0f, 1.0f, elevated ? 0.92f : 0.80f);
}

// Subtle bottom separation hairline for glass controls.
inline D2D1_COLOR_F GlassBottomEdgeStroke(bool light_ink) noexcept {
    return light_ink ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.34f)
                     : D2D1::ColorF(0.05f, 0.08f, 0.14f, 0.14f);
}

// Renders a crisp crystal-glass diagonal Fresnel specular rim + 1 DIP top catchlight
// around an L3 capsule (Address bar, Search bar, Staging tray, Workspace button, Title pill).
inline void DrawGlassCapsuleSpecularRim(ID2D1DeviceContext* dc,
                                        const D2D1_RECT_F& bounds,
                                        float radius_px,
                                        float scale,
                                        bool light_ink,
                                        bool elevated = false) noexcept {
    if (!dc) return;
    const float w = bounds.right - bounds.left;
    const float h = bounds.bottom - bounds.top;
    if (w <= 4.0f || h <= 4.0f) return;
    const float s = (std::max)(0.5f, scale);
    const float stroke_w = (std::max)(1.0f, std::round(s));
    const float inset = stroke_w * 0.5f + 0.5f * s;
    const float rad = (std::min)({(std::max)(0.0f, radius_px - inset * 0.5f), w * 0.5f, h * 0.5f});

    // Diagonal top-left key catchlight -> quiet middle -> subtle bottom-right bounce.
    const float key_a = light_ink ? (elevated ? 0.46f : 0.34f) : (elevated ? 0.92f : 0.84f);
    const float mid_a = light_ink ? (elevated ? 0.11f : 0.08f) : (elevated ? 0.26f : 0.20f);
    const float bot_a = light_ink ? (elevated ? 0.22f : 0.16f) : (elevated ? 0.48f : 0.38f);
    const D2D1_GRADIENT_STOP stops[4] = {
        {0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, key_a)},
        {0.34f, D2D1::ColorF(1.0f, 1.0f, 1.0f, mid_a)},
        {0.70f, D2D1::ColorF(1.0f, 1.0f, 1.0f, mid_a * 0.8f)},
        {1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, bot_a)},
    };
    Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> sc;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> rim;
    if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 4, &sc)) && sc &&
        SUCCEEDED(dc->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(
                D2D1::Point2F(bounds.left, bounds.top),
                D2D1::Point2F(bounds.right, bounds.bottom)),
            sc.Get(), &rim)) && rim) {
        const D2D1_RECT_F inner = D2D1::RectF(
            bounds.left + inset, bounds.top + inset, bounds.right - inset, bounds.bottom - inset);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(inner, rad, rad), rim.Get(), stroke_w);
    }

    // Crisp 1px top specular catchlight spanning the flat top span.
    const float span_pad = (std::max)(rad, 6.0f * s);
    if (w > span_pad * 2.0f + 4.0f * s) {
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> top_br;
        if (SUCCEEDED(dc->CreateSolidColorBrush(GlassSpecularTopStroke(light_ink, elevated), &top_br)) && top_br) {
            const float top_y = bounds.top + stroke_w * 0.5f + 0.25f * s;
            dc->DrawLine(D2D1::Point2F(bounds.left + span_pad, top_y),
                         D2D1::Point2F(bounds.right - span_pad, top_y),
                         top_br.Get(), stroke_w);
        }
    }
}

// Contrast-aware text micro-protection for translucent chrome over complex
// backdrops: ultra-light vertical drop shadow behind light ink or soft light
// halo behind dark ink, smoothly attenuating to 0 as the zone veil thickens.
struct GlassTextProtection {
    bool active = false;
    float offset_y_dip = 0.75f;
    D2D1_COLOR_F color{};
};

inline GlassTextProtection MakeGlassTextProtection(bool light_ink, float veil_alpha,
                                                   bool glass_active) noexcept {
    GlassTextProtection out{};
    if (!glass_active) return out;
    const float v = std::clamp(veil_alpha, 0.0f, 1.0f);
    // Tight Apple-style contrast micro-protection on ultra-clear glass (veil 0.08..0.20),
    // tapering smoothly to zero once a heavier frosted veil provides its own backing.
    const float expose = std::clamp((0.76f - v) / 0.66f, 0.0f, 1.0f);
    const float a = (light_ink ? 0.44f : 0.24f) * expose;
    if (a < 0.015f) return out;
    out.active = true;
    out.offset_y_dip = light_ink ? 0.90f : 0.75f;
    out.color = light_ink ? D2D1::ColorF(0.0f, 0.0f, 0.0f, a)
                          : D2D1::ColorF(1.0f, 1.0f, 1.0f, a);
    return out;
}

// Estimated composited backdrop tone behind text in a glass zone. Used to drive
// `theme.bg` and `text_background_` so LumaText/ClearType matches the real
// frosted backdrop luminance without edge fringing, AND guarantees
// `ThemeIsDark(zone_theme) == light_ink`.
inline D2D1_COLOR_F GlassBackdropTextBg(bool light_ink, float mean_luma, float veil_alpha) noexcept {
    const float v = std::clamp(veil_alpha, 0.0f, 1.0f);
    if (light_ink) {
        const float l = std::clamp(mean_luma, 0.05f, 0.42f);
        const D2D1_COLOR_F under = D2D1::ColorF(l * 0.94f, l * 0.98f, std::min(1.0f, l * 1.06f), 1.0f);
        const D2D1_COLOR_F veil = TintGlass(D2D1::ColorF(0.08f, 0.095f, 0.13f, v), true);
        D2D1_COLOR_F out = BlendOver(veil, under);
        // Clamp below 0.45 luma so ThemeIsDark() is always strictly true.
        const float out_l = GlassPerceivedLuma(out);
        if (out_l > 0.44f) {
            const float scale = 0.44f / out_l;
            out.r *= scale;
            out.g *= scale;
            out.b *= scale;
        }
        out.a = 1.0f;
        return out;
    }
    const float l = std::clamp(mean_luma, 0.56f, 0.96f);
    const D2D1_COLOR_F under = D2D1::ColorF(l, l, std::min(1.0f, l * 1.01f), 1.0f);
    const D2D1_COLOR_F veil = TintGlass(D2D1::ColorF(0.96f, 0.97f, 0.99f, v), false);
    D2D1_COLOR_F out = BlendOver(veil, under);
    const float out_l = GlassPerceivedLuma(out);
    if (out_l < 0.56f) {
        out = MixColor(out, HexColor(0xF6F8FC), 0.5f);
    }
    out.a = 1.0f;
    return out;
}

// Effective frosted glass veil color/alpha for L2 reading cards (FilePane,
// DetailsPanel, Settings cards) so cards feel like frosted liquid glass instead
// of flat opaque white/black slabs while maintaining >= 4.5:1 text readability.
inline D2D1_COLOR_F GlassFrostedCardFill(bool light_ink, float veil_alpha, float spread,
                                         GlassZoneRole role, int user_opacity_pct = 50) noexcept {
    // Allow the user's glass opacity slider to gently scale veil density while
    // preserving a strong readability floor for reading surfaces.
    const float user_t = std::clamp(static_cast<float>(user_opacity_pct) / 100.0f, 0.0f, 1.0f);
    const float high_contrast_boost = std::clamp((spread - 0.24f) * 0.45f, 0.0f, 0.16f);
    float floor_a = 0.48f;
    float max_a = 0.78f;
    if (role == GlassZoneRole::FilePane) {
        floor_a = light_ink ? (0.48f + 0.14f * user_t) : (0.54f + 0.14f * user_t);
        max_a = 0.80f;
    } else if (role == GlassZoneRole::DetailsPanel) {
        floor_a = light_ink ? (0.40f + 0.14f * user_t) : (0.46f + 0.14f * user_t);
        max_a = 0.74f;
    } else if (role == GlassZoneRole::SettingsPage) {
        floor_a = light_ink ? (0.42f + 0.14f * user_t) : (0.50f + 0.14f * user_t);
        max_a = 0.76f;
    } else if (role == GlassZoneRole::SidebarCard) {
        floor_a = light_ink ? (0.34f + 0.12f * user_t) : (0.38f + 0.12f * user_t);
        max_a = 0.70f;
    }
    const float resolved_a = std::clamp(std::max(veil_alpha, floor_a) + high_contrast_boost, floor_a, max_a);
    return light_ink ? TintGlass(D2D1::ColorF(0.085f, 0.10f, 0.135f, resolved_a), true)
                     : TintGlass(D2D1::ColorF(0.965f, 0.975f, 0.992f, resolved_a), false);
}

// A theme pack's glass tint (manifest material.glass.tint, window_glass_tint.h):
// veils, bars and capsules take the tint, and on light glass the pack's own ink
// (deepened until it holds 7:1 on this zone) replaces the neutral obsidian, so the
// glass keeps the theme's character. No tint for this polarity = untouched.
inline void ApplyThemeGlassTint(Theme& t, const Theme& base, bool light_ink) noexcept {
    const bool dark_glass = light_ink;
    if (!GlassTintActive(dark_glass)) return;
    const auto veil = [&](D2D1_COLOR_F& c, float weight) { c = TintGlass(c, dark_glass, weight); };
    veil(t.surface_flyout, 1.0f);
    veil(t.surface_title, 1.0f);
    veil(t.header_bg, 1.0f);
    veil(t.tab_bg, 1.0f);
    veil(t.status_bg, 1.0f);
    veil(t.surface_card, 1.0f);
    veil(t.surface_sheet, 0.5f);
    veil(t.tab_active_bg, 0.5f);
    veil(t.fill_input, 0.5f);
    veil(t.fill_input_hover, 0.5f);
    veil(t.fill_input_focus, 0.35f);
    veil(t.fill_input_disabled, 0.5f);
    t.address_bg = t.fill_input;
    if (light_ink || ThemeIsDark(base)) return;

    D2D1_COLOR_F ink = WithAlpha(base.text, 1.0f);
    for (int step = 0; step < 10 && GlassContrastRatio(ink, t.bg) < 7.0f; ++step)
        ink = MixColor(ink, HexColor(0x06090F), 0.2f);
    D2D1_COLOR_F secondary = WithAlpha(base.text_secondary, 1.0f);
    for (int step = 0; step < 10 && GlassContrastRatio(secondary, t.bg) < 4.8f; ++step)
        secondary = MixColor(secondary, ink, 0.2f);
    const auto inked = [&](const D2D1_COLOR_F& neutral, float boost) {
        return WithAlpha(ink, (std::min)(1.0f, neutral.a * boost));
    };
    t.text = WithAlpha(ink, 0.98f);
    t.text_secondary = secondary;
    t.text_disabled = inked(t.text_disabled, 0.9f);
    t.fill_hover = inked(t.fill_hover, 1.1f);
    t.fill_pressed = inked(t.fill_pressed, 1.1f);
    t.fill_selected_inactive = inked(t.fill_selected_inactive, 1.1f);
    t.stroke_card = inked(t.stroke_card, 1.15f);
    t.stroke_divider = inked(t.stroke_divider, 1.15f);
    t.stroke_input_bottom = inked(t.stroke_input_bottom, 1.15f);
    t.scrollbar_thumb = inked(t.scrollbar_thumb, 1.0f);
    t.header_sep = t.stroke_divider;
    t.hover_bg = t.fill_hover;
}

// Synthesizes a complete Liquid Glass adapted Theme for a specific UI zone.
// When `glass_active == false`, returns `base` unchanged (zero regression for
// Solid / Mica / Acrylic / High Contrast modes).
inline Theme MakeGlassZoneTheme(const Theme& base, const GlassThemeMetrics& metrics,
                                bool glass_active,
                                GlassZoneRole role = GlassZoneRole::Chrome) noexcept {
    if (!glass_active) return base;

    const bool light_ink = metrics.light_ink;
    const float spread = std::clamp(metrics.spread, 0.0f, 1.0f);
    const float veil = std::clamp(metrics.veil_alpha, 0.0f, 1.0f);
    const bool high_spread = spread > 0.28f;

    Theme t = base;
    t.bg = GlassBackdropTextBg(light_ink, metrics.mean_luma, veil);

    // Solve adaptive accent ink in WCAG linear luminance space so every foreground
    // accent element (selection chip, sort header, details section headers, icons,
    // status/title active states) meets >= 4.8:1 contrast on both dark and light glass.
    // Primary filled buttons (新建文件夹 / 打开) use GlassPrimaryCtaFill() to stay
    // rich saturated jewel-glass with crisp white text.
    const float bg_lin = GlassLinearLuminance(t.bg);
    const D2D1_COLOR_F accent_fg = GlassAccentInk(base.accent, light_ink, bg_lin);

    t.accent = accent_fg;
    t.accent_hover = light_ink ? MixColor(accent_fg, HexColor(0xFFFFFF), 0.18f)
                               : MixColor(accent_fg, HexColor(0x05080E), 0.18f);
    t.accent_pressed = light_ink ? MixColor(accent_fg, HexColor(0x000000), 0.14f)
                                 : MixColor(accent_fg, HexColor(0x05080E), 0.28f);
    t.accent_text = AutoAccentText(accent_fg);

    const float clear_boost = std::clamp((0.36f - veil) / 0.24f, 0.0f, 1.0f);
    if (light_ink) {
        // Dark / crystal-clear glass polarity -> crisp luminous white ink & ultra-airy glass capsules.
        t.text = HexColor(0xFFFFFF, 0.99f);
        const float sec_a = (std::min)(0.96f, (high_spread ? 0.90f : 0.86f) + 0.09f * clear_boost);
        t.text_secondary = clear_boost > 0.25f ? HexColor(0xFFFFFF, sec_a) : HexColor(0xF0F4FC, sec_a);
        t.text_disabled = HexColor(0xE8EFFA, (std::min)(0.76f, 0.66f + 0.08f * clear_boost));

        t.fill_hover = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.095f);
        t.fill_pressed = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.145f);
        t.fill_selected = WithAlpha(accent_fg, 0.24f);
        t.fill_selected_inactive = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.085f);

        t.list_selected_start = WithAlpha(accent_fg, 0.30f);
        t.list_selected_end = WithAlpha(accent_fg, 0.12f);
        t.list_selected_outline = WithAlpha(accent_fg, 0.88f);

        // Ultra-airy crystal glass capsules (Address bar, Search bar, Filter, Staging).
        t.fill_input = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.085f);
        t.fill_input_hover = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.125f);
        t.fill_input_focus = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f);
        t.fill_input_disabled = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.045f);

        // Delicate specular glass hairlines (zero opaque horizontal stripes).
        t.stroke_card = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f);
        t.stroke_divider = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f);
        t.stroke_input_bottom = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.26f);

        t.surface_flyout = D2D1::ColorF(0.085f, 0.105f, 0.145f, 0.86f);
        t.surface_pane_inactive = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.72f);
        t.surface_title = D2D1::ColorF(0.09f, 0.11f, 0.15f, 0.18f);
        // Active tab / elevated glass chip fill.
        t.surface_sheet = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f);
        t.surface_card = HexColor(0x131720);

        t.header_bg = D2D1::ColorF(0.10f, 0.12f, 0.16f, 0.24f);
        t.header_sep = t.stroke_divider;
        t.hover_bg = t.fill_hover;
        t.selection_bg = t.fill_selected;
        t.scrollbar_thumb = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.36f);
        t.tab_bg = D2D1::ColorF(0.09f, 0.11f, 0.15f, 0.22f);
        t.tab_active_bg = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.135f);
        t.address_bg = t.fill_input;
        t.status_bg = D2D1::ColorF(0.055f, 0.070f, 0.100f, 0.20f);
        t.icon_folder = HexColor(0xFFD27A);
        t.icon_file = HexColor(0x8AC4FF);
        t.danger = HexColor(0xF87171);
        t.danger_hover = HexColor(0xEF4444, 0.90f);
    } else {
        // Light / crystal glass polarity -> crisp deep obsidian ink & ultra-airy crystal glass capsules.
        t.text = HexColor(0x06090F, 0.98f);
        const float sec_a = (std::min)(0.95f, (high_spread ? 0.92f : 0.84f) + 0.08f * clear_boost);
        t.text_secondary = HexColor(0x0B1018, sec_a);
        t.text_disabled = HexColor(0x182130, (std::min)(0.72f, 0.62f + 0.06f * clear_boost));

        t.fill_hover = D2D1::ColorF(0.05f, 0.08f, 0.14f, 0.055f);
        t.fill_pressed = D2D1::ColorF(0.05f, 0.08f, 0.14f, 0.10f);
        t.fill_selected = WithAlpha(base.accent, 0.20f);
        t.fill_selected_inactive = D2D1::ColorF(0.05f, 0.08f, 0.14f, 0.07f);

        t.list_selected_start = WithAlpha(base.accent, 0.26f);
        t.list_selected_end = WithAlpha(base.accent, 0.09f);
        t.list_selected_outline = WithAlpha(accent_fg, 0.86f);

        // Airy crystal-glass capsules (translucent sheen + gleaming Fresnel rim, never heavy milk).
        t.fill_input = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f);
        t.fill_input_hover = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.36f);
        t.fill_input_focus = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.44f);
        t.fill_input_disabled = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f);

        // Delicate frosted dark hairlines (NEVER opaque #E5EAE3 stripes!).
        t.stroke_card = D2D1::ColorF(0.05f, 0.08f, 0.14f, 0.14f);
        t.stroke_divider = D2D1::ColorF(0.05f, 0.08f, 0.14f, 0.09f);
        t.stroke_input_bottom = D2D1::ColorF(0.05f, 0.08f, 0.14f, 0.16f);

        t.surface_flyout = D2D1::ColorF(0.965f, 0.975f, 0.992f, 0.88f);
        t.surface_pane_inactive = D2D1::ColorF(0.05f, 0.08f, 0.14f, 0.62f);
        t.surface_title = D2D1::ColorF(0.96f, 0.97f, 0.99f, 0.18f);
        // Active tab / elevated glass chip fill.
        t.surface_sheet = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f);
        t.surface_card = HexColor(0xF6F8FC);

        t.header_bg = D2D1::ColorF(0.96f, 0.97f, 0.99f, 0.24f);
        t.header_sep = t.stroke_divider;
        t.hover_bg = t.fill_hover;
        t.selection_bg = t.fill_selected;
        t.scrollbar_thumb = D2D1::ColorF(0.07f, 0.10f, 0.16f, 0.34f);
        t.tab_bg = D2D1::ColorF(0.96f, 0.97f, 0.99f, 0.22f);
        t.tab_active_bg = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f);
        t.address_bg = t.fill_input;
        t.status_bg = D2D1::ColorF(0.965f, 0.975f, 0.992f, 0.22f);
        t.icon_folder = HexColor(0xB88424);
        t.icon_file = HexColor(0x3B70B4);
        t.danger = HexColor(0xC42B1C);
        t.danger_hover = HexColor(0xA51910, 0.90f);
    }

    // Role-specific optical tuning: Settings and Details cards sit over a
    // thicker frosted veil, so slightly calmer secondary strokes read best.
    if (role == GlassZoneRole::FilePane || role == GlassZoneRole::DetailsPanel) {
        t.stroke_divider = light_ink ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f)
                                     : D2D1::ColorF(0.05f, 0.08f, 0.14f, 0.09f);
    }

    ApplyThemeGlassTint(t, base, light_ink);
    return t;
}

// Direct overload for GlassBackdropZoneMetrics from window_glass_backdrop.h.
inline Theme MakeGlassZoneTheme(const Theme& base, const GlassBackdropZoneMetrics& metrics,
                                bool glass_active,
                                GlassZoneRole role = GlassZoneRole::Chrome) noexcept {
    if (!glass_active) return base;
    GlassThemeMetrics m{};
    m.light_ink = metrics.light_ink;
    m.mean_luma = metrics.mean_luma;
    m.spread = metrics.spread;
    m.veil_alpha = metrics.recommended_veil_alpha;
    m.valid = metrics.valid;
    Theme t = MakeGlassZoneTheme(base, m, true, role);
    // Align text_background / theme.bg with the zone's true composited backdrop
    // luminance while strictly preserving polarity (`ThemeIsDark(t) == light_ink`).
    D2D1_COLOR_F eff_bg = metrics.EffectiveTextBackdrop();
    const float eff_l = GlassPerceivedLuma(eff_bg);
    if (metrics.light_ink && eff_l > 0.44f) {
        const float k = 0.44f / eff_l;
        eff_bg.r *= k;
        eff_bg.g *= k;
        eff_bg.b *= k;
    } else if (!metrics.light_ink && eff_l < 0.56f) {
        eff_bg = MixColor(eff_bg, HexColor(0xF6F8FC), 0.55f);
    }
    eff_bg.a = 1.0f;
    t.bg = eff_bg;
    return t;
}

inline GlassTextProtection MakeGlassTextProtection(const GlassBackdropZoneMetrics& metrics,
                                                   bool glass_active) noexcept {
    return MakeGlassTextProtection(metrics.light_ink, metrics.recommended_veil_alpha, glass_active);
}

} // namespace pulse::ui
