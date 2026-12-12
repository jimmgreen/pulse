#pragma once
// window_glass_theme.h — Adaptive Liquid Glass Chrome & Surface Theme synthesis.
#include "FluentTokens.h"
#include "window_glass_backdrop.h"
#include <algorithm>
#include <cmath>

namespace pulse::ui {

inline float GlassPerceivedLuma(const D2D1_COLOR_F& c) noexcept { return desktop::render::text_contrast::PerceivedLuma({c.r, c.g, c.b}); }
inline float GlassSrgbToLinear(float c) noexcept { return desktop::render::text_contrast::LinearChannel(c); }
inline float GlassLinearLuminance(const D2D1_COLOR_F& c) noexcept { return desktop::render::text_contrast::RelativeLuminance({c.r, c.g, c.b}); }
inline float GlassContrastRatio(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b) noexcept {
    return desktop::render::text_contrast::ContrastRatio(GlassLinearLuminance(a), GlassLinearLuminance(b));
}
inline bool ThemeIsDark(const Theme& theme) noexcept { return GlassPerceivedLuma(theme.bg) < 0.5f; }

enum class GlassZoneRole { Chrome, SidebarCard, FilePane, DetailsPanel, SettingsPage };

inline D2D1_COLOR_F GlassAccentInk(D2D1_COLOR_F accent, bool light_ink, float bg_lin = -1.0f) noexcept {
    accent.a = 1.0f;
    const float bg = light_ink ? (bg_lin >= 0.f ? std::clamp(bg_lin, 0.05f, 0.14f) : 0.10f)
                               : (bg_lin >= 0.f ? std::clamp(bg_lin, 0.28f, 0.50f) : 0.34f);
    const float target = light_ink ? std::clamp(5.2f * (bg + 0.05f) - 0.05f, 0.62f, 0.82f)
                                   : std::clamp((bg + 0.05f) / 5.0f - 0.05f, 0.015f, 0.036f);
    for (int i = 0; i < 18 && (light_ink ? GlassLinearLuminance(accent) < target : GlassLinearLuminance(accent) > target); ++i)
        accent = MixColor(accent, HexColor(light_ink ? 0xF6FAFFu : 0x05080Eu), light_ink ? 0.14f : 0.16f);
    return accent;
}

inline D2D1_COLOR_F GlassPrimaryCtaFill(D2D1_COLOR_F accent, bool hovered, bool pressed, bool enabled, bool light_ink) noexcept {
    if (!enabled) return light_ink ? D2D1_COLOR_F{1, 1, 1, 0.11f} : D2D1_COLOR_F{0.06f, 0.09f, 0.14f, 0.09f};
    D2D1_COLOR_F base{accent.r, accent.g, accent.b, 1.0f};
    if (GlassLinearLuminance(base) > 0.26f) {
        const float lo = (std::min)({base.r, base.g, base.b}), hi = (std::max)({base.r, base.g, base.b});
        if (hi - lo > 0.02f) {
            const float cut = lo * 0.56f;
            base = {std::clamp(base.r - cut, 0.f, 1.f), std::clamp(base.g - cut, 0.f, 1.f), std::clamp(base.b - cut, 0.f, 1.f), 1.f};
        }
    }
    for (int i = 0; i < 12 && GlassLinearLuminance(base) > 0.145f; ++i) { base.r *= 0.86f; base.g *= 0.86f; base.b *= 0.86f; }
    for (int i = 0; i < 6 && GlassLinearLuminance(base) < 0.055f; ++i) base = MixColor(base, HexColor(0xFFFFFF), 0.12f);
    const AccentShades sh = DeriveAccentShades(base);
    D2D1_COLOR_F st = pressed ? sh.dark1 : hovered ? sh.light1 : base;
    if (GlassLinearLuminance(st) > 0.165f) st = MixColor(st, HexColor(0x06100C), 0.16f);
    return WithAlpha(st, pressed ? 0.80f : hovered ? 0.92f : 0.86f);
}

inline D2D1_COLOR_F GlassBottomEdgeStroke(bool light_ink) noexcept {
    return light_ink ? D2D1_COLOR_F{0, 0, 0, 0.34f} : D2D1_COLOR_F{0.05f, 0.08f, 0.14f, 0.14f};
}

inline void DrawGlassCapsuleSpecularRim(ID2D1DeviceContext* dc, const D2D1_RECT_F& b, float radius_px,
                                        float scale, bool light_ink, bool elevated = false, GlassBrushCache* cache = nullptr) noexcept {
    if (!dc) return;
    const float w = b.right - b.left, h = b.bottom - b.top;
    if (w <= 4.0f || h <= 4.0f) return;
    const float s = std::clamp(std::isfinite(scale) ? scale : 1.0f, 0.5f, 4.0f);
    const float sw = (std::max)(1.0f, std::round(s)), ins = sw * 0.5f + 0.5f * s;
    const float iw = w - 2.0f * ins, ih = h - 2.0f * ins;
    if (iw <= 0.5f || ih <= 0.5f) return;
    const float rad = std::clamp((std::isfinite(radius_px) ? radius_px : 0.0f) - ins * 0.5f, 0.0f, (std::min)(iw, ih) * 0.5f);
    static constexpr float kCap[4][3] = {{0.84f, 0.20f, 0.38f}, {0.92f, 0.26f, 0.48f}, {0.34f, 0.08f, 0.16f}, {0.46f, 0.11f, 0.22f}};
    const size_t idx = (light_ink ? 2u : 0u) + (elevated ? 1u : 0u);
    GlassBrushCache local; GlassBrushCache* bc = ActiveGlassBrushCache(cache); if (!bc) bc = &local;
    if (auto* rim = bc->Rim(dc, static_cast<GlassBrushCache::RimSlot>(GlassBrushCache::CapsuleLightFlat + idx),
                            b, kCap[idx][0], kCap[idx][1], kCap[idx][1] * 0.8f, kCap[idx][2], 0.34f, 0.70f))
        dc->DrawRoundedRectangle(D2D1::RoundedRect({b.left + ins, b.top + ins, b.right - ins, b.bottom - ins}, rad, rad), rim, sw);
}

struct GlassTextProtection { bool active = false; float offset_y_dip = 0.75f; D2D1_COLOR_F color{}; };

inline float GlassShadowOffsetPx(float offset_y_dip, float scale) noexcept {
    return (std::max)(1.0f, std::round(offset_y_dip * (std::max)(0.5f, scale)));
}

inline GlassTextProtection MakeGlassTextProtection(bool light_ink, float veil_alpha, bool glass_active) noexcept {
    if (!glass_active) return {};
    const float raw_a = (light_ink ? 0.44f : 0.24f) * std::clamp((0.76f - std::clamp(veil_alpha, 0.f, 1.f)) / 0.66f, 0.f, 1.f);
    if (raw_a < 0.015f) return {};
    // Quantize to 1/32 steps (<= 3.8 LSB) so EMA veil micro-drift stays 100% cache-hot in LumaText.
    const float a = std::round(raw_a * 32.0f) / 32.0f;
    if (a < 0.015f) return {};
    return {true, light_ink ? 0.90f : 0.75f, light_ink ? D2D1_COLOR_F{0, 0, 0, a} : D2D1_COLOR_F{1, 1, 1, a}};
}
inline GlassTextProtection MakeGlassTextProtection(const GlassBackdropZoneMetrics& m, bool active) noexcept {
    return MakeGlassTextProtection(m.light_ink, m.recommended_veil_alpha, active);
}

inline D2D1_COLOR_F ClampGlassBgPolarity(D2D1_COLOR_F c, bool light_ink) noexcept {
    const float l = GlassPerceivedLuma(c);
    if (light_ink && l > 0.44f) { const float k = 0.44f / l; c.r *= k; c.g *= k; c.b *= k; }
    else if (!light_ink && l < 0.56f) {
        const D2D1_COLOR_F hi = HexColor(0xF6F8FC);
        c = MixColor(c, hi, std::clamp((0.56f - l) / (std::max)(0.01f, GlassPerceivedLuma(hi) - l), 0.f, 1.f));
    }
    c.a = 1.0f;
    return c;
}

inline D2D1_COLOR_F GlassBackdropTextBg(bool light_ink, float mean_luma, float veil_alpha) noexcept {
    const float v = std::clamp(veil_alpha, 0.f, 1.f);
    if (light_ink) {
        const float l = std::clamp(mean_luma, 0.05f, 0.42f);
        return ClampGlassBgPolarity(BlendOver(TintGlass({0.08f, 0.095f, 0.13f, v}, true), {l * 0.94f, l * 0.98f, (std::min)(1.f, l * 1.06f), 1.f}), true);
    }
    const float l = std::clamp(mean_luma, 0.56f, 0.96f);
    return ClampGlassBgPolarity(BlendOver(TintGlass({0.96f, 0.97f, 0.99f, v}, false), {l, l, (std::min)(1.f, l * 1.01f), 1.f}), false);
}

inline void ApplyThemeGlassTint(Theme& t, const Theme& base, bool light_ink) noexcept {
    if (!GlassTintActive(light_ink)) return;
    for (auto* c : {&t.surface_flyout, &t.surface_title, &t.header_bg, &t.tab_bg, &t.status_bg, &t.surface_card}) *c = TintGlass(*c, light_ink, 1.0f);
    for (auto* c : {&t.surface_sheet, &t.tab_active_bg, &t.fill_input, &t.fill_input_hover, &t.fill_input_disabled}) *c = TintGlass(*c, light_ink, 0.5f);
    t.fill_input_focus = TintGlass(t.fill_input_focus, light_ink, 0.35f);
    t.address_bg = t.fill_input;
    if (light_ink || ThemeIsDark(base)) return;

    D2D1_COLOR_F ink = WithAlpha(base.text, 1.0f), sec = WithAlpha(base.text_secondary, 1.0f);
    for (int i = 0; i < 10 && GlassContrastRatio(ink, t.bg) < 7.0f; ++i) ink = MixColor(ink, HexColor(0x06090F), 0.2f);
    for (int i = 0; i < 10 && GlassContrastRatio(sec, t.bg) < 4.8f; ++i) sec = MixColor(sec, ink, 0.2f);
    t.text = WithAlpha(ink, 0.98f); t.text_secondary = sec;
    t.text_disabled = WithAlpha(ink, (std::min)(1.0f, t.text_disabled.a * 0.9f));
    t.scrollbar_thumb = WithAlpha(ink, t.scrollbar_thumb.a);
    for (auto* c : {&t.fill_hover, &t.fill_pressed, &t.fill_selected_inactive}) *c = WithAlpha(ink, (std::min)(1.0f, c->a * 1.1f));
    for (auto* c : {&t.stroke_card, &t.stroke_divider, &t.stroke_input_bottom}) *c = WithAlpha(ink, (std::min)(1.0f, c->a * 1.15f));
    t.header_sep = t.stroke_divider; t.hover_bg = t.fill_hover;
}

// Stabilizes zone metrics for embedded child-HWND themes (docked plugin settings pages)
// so continuous EMA luma/veil noise during live video wallpaper never thrashes child HWNDs.
inline GlassBackdropZoneMetrics StabilizeEmbeddedGlassMetrics(const GlassBackdropZoneMetrics& m) noexcept {
    GlassBackdropZoneMetrics out = m;
    const auto step16 = [](float v) noexcept -> float {
        return std::round(std::clamp(v, 0.0f, 1.0f) * 16.0f) / 16.0f;
    };
    out.mean_luma = step16(m.mean_luma);
    out.p10_luma = step16(m.p10_luma);
    out.p90_luma = step16(m.p90_luma);
    out.spread = (m.spread > 0.28f) ? 0.5f : 0.0f;
    out.dark_t = m.light_ink ? 1.0f : 0.0f;
    out.recommended_veil_alpha = step16(m.recommended_veil_alpha);
    return out;
}

inline D2D1_COLOR_F ClearGlassTextPlate(bool dark, bool hovered) noexcept {
    return dark ? HexColor(0x0E1117u, hovered ? 0.82f : 0.78f)
                : HexColor(0xFFFFFFu, hovered ? 0.78f : 0.70f);
}

inline Theme MakeGlassZoneTheme(const Theme& base, const GlassBackdropZoneMetrics& metrics,
                                bool glass_active, GlassZoneRole role = GlassZoneRole::Chrome) noexcept {
    if (!glass_active) return base;
    const bool dk = metrics.light_ink;
    const float veil = std::clamp(metrics.recommended_veil_alpha, 0.f, 1.f);
    const bool hi_sp = std::clamp(metrics.spread, 0.f, 1.f) > 0.28f;

    Theme t = base;
    t.bg = metrics.valid ? ClampGlassBgPolarity(metrics.EffectiveTextBackdrop(), dk)
                         : GlassBackdropTextBg(dk, metrics.mean_luma, veil);
    const D2D1_COLOR_F afg = GlassAccentInk(base.accent, dk, GlassLinearLuminance(t.bg));
    t.accent = afg;
    t.accent_hover = MixColor(afg, HexColor(dk ? 0xFFFFFFu : 0x05080Eu), 0.18f);
    t.accent_pressed = MixColor(afg, HexColor(dk ? 0x000000u : 0x05080Eu), dk ? 0.14f : 0.28f);
    t.accent_text = AutoAccentText(afg);
    if (dk != ThemeIsDark(base)) { t.success = SuccessInk(dk); t.warning = WarningInk(dk); t.info = dk ? HexColor(0x60CDFF) : HexColor(0x005FB8); }

    struct Pal {
        D2D1_COLOR_F hover, pressed, sel_inact, in_bg, in_hov, in_foc, in_dis;
        D2D1_COLOR_F st_card, st_div, st_in, flyout, pane_inact, title, sheet, card, hdr, scroll, tab, tab_act, status;
        uint32_t text, dis, folder, file, danger, danger_hov;
    };
    static constexpr Pal kPal[2] = {
        {{0.05f, 0.08f, 0.14f, 0.055f}, {0.05f, 0.08f, 0.14f, 0.10f}, {0.05f, 0.08f, 0.14f, 0.07f},
         {1, 1, 1, 0.28f}, {1, 1, 1, 0.36f}, {1, 1, 1, 0.44f}, {1, 1, 1, 0.16f},
         {0.05f, 0.08f, 0.14f, 0.14f}, {0.05f, 0.08f, 0.14f, 0.09f}, {0.05f, 0.08f, 0.14f, 0.16f},
         {0.965f, 0.975f, 0.992f, 0.88f}, {0.05f, 0.08f, 0.14f, 0.62f}, {0.96f, 0.97f, 0.99f, 0.18f},
         {1, 1, 1, 0.34f}, {0.965f, 0.973f, 0.988f, 1.f}, {0.96f, 0.97f, 0.99f, 0.24f},
         {0.07f, 0.10f, 0.16f, 0.34f}, {0.96f, 0.97f, 0.99f, 0.22f}, {1, 1, 1, 0.34f}, {0.965f, 0.975f, 0.992f, 0.22f},
         0x06090F, 0x182130, 0xB88424, 0x3B70B4, 0xC42B1C, 0xA51910},
        {{1, 1, 1, 0.095f}, {1, 1, 1, 0.145f}, {1, 1, 1, 0.085f},
         {1, 1, 1, 0.085f}, {1, 1, 1, 0.125f}, {1, 1, 1, 0.16f}, {1, 1, 1, 0.045f},
         {1, 1, 1, 0.22f}, {1, 1, 1, 0.13f}, {1, 1, 1, 0.26f},
         {0.085f, 0.105f, 0.145f, 0.86f}, {1, 1, 1, 0.72f}, {0.09f, 0.11f, 0.15f, 0.18f},
         {1, 1, 1, 0.13f}, {0.075f, 0.090f, 0.125f, 1.f}, {0.10f, 0.12f, 0.16f, 0.24f},
         {1, 1, 1, 0.36f}, {0.09f, 0.11f, 0.15f, 0.22f}, {1, 1, 1, 0.135f}, {0.055f, 0.070f, 0.100f, 0.20f},
         0xFFFFFF, 0xE8EFFA, 0xFFD27A, 0x8AC4FF, 0xF87171, 0xEF4444},
    };
    const Pal& p = kPal[dk ? 1 : 0];
    const float cb = std::clamp((0.36f - veil) / 0.24f, 0.f, 1.f);
    const D2D1_COLOR_F sel = dk ? afg : base.accent;
    t.text = HexColor(p.text, dk ? 0.99f : 0.98f);
    t.text_secondary = HexColor(dk ? (cb > 0.25f ? 0xFFFFFFu : 0xF0F4FCu) : 0x0B1018u,
        dk ? (std::min)(0.96f, (hi_sp ? 0.90f : 0.86f) + 0.09f * cb) : (std::min)(0.95f, (hi_sp ? 0.92f : 0.84f) + 0.08f * cb));
    t.text_disabled = HexColor(p.dis, dk ? (std::min)(0.76f, 0.66f + 0.08f * cb) : (std::min)(0.72f, 0.62f + 0.06f * cb));
    t.fill_hover = p.hover; t.fill_pressed = p.pressed; t.fill_selected_inactive = p.sel_inact;
    t.fill_selected = WithAlpha(sel, dk ? 0.24f : 0.20f); t.list_selected_start = WithAlpha(sel, dk ? 0.30f : 0.26f);
    t.list_selected_end = WithAlpha(sel, dk ? 0.12f : 0.09f); t.list_selected_outline = WithAlpha(afg, dk ? 0.88f : 0.86f);
    t.fill_input = p.in_bg; t.fill_input_hover = p.in_hov; t.fill_input_focus = p.in_foc; t.fill_input_disabled = p.in_dis;
    t.stroke_card = p.st_card; t.stroke_divider = p.st_div; t.stroke_input_bottom = p.st_in;
    t.surface_flyout = p.flyout; t.surface_pane_inactive = p.pane_inact; t.surface_title = p.title;
    t.surface_sheet = p.sheet; t.surface_card = p.card; t.header_bg = p.hdr; t.scrollbar_thumb = p.scroll;
    t.tab_bg = p.tab; t.tab_active_bg = p.tab_act; t.status_bg = p.status;
    t.icon_folder = HexColor(p.folder); t.icon_file = HexColor(p.file);
    t.danger = HexColor(p.danger); t.danger_hover = HexColor(p.danger_hov, 0.90f);
    t.header_sep = t.stroke_divider; t.hover_bg = t.fill_hover; t.selection_bg = t.fill_selected; t.address_bg = t.fill_input;
    if (role == GlassZoneRole::FilePane || role == GlassZoneRole::DetailsPanel)
        t.stroke_divider = dk ? D2D1_COLOR_F{1, 1, 1, 0.11f} : D2D1_COLOR_F{0.05f, 0.08f, 0.14f, 0.09f};
    if (role == GlassZoneRole::SettingsPage)
        t.surface_card = dk ? D2D1_COLOR_F{0.055f, 0.072f, 0.110f, 0.20f} : D2D1_COLOR_F{1, 1, 1, 0.18f};
    ApplyThemeGlassTint(t, base, dk);
    // History uses fill_hover for the entire button and fill_pressed for
    // its hot segment. A split can put it opposite the group's sampled ink.
    if (role == GlassZoneRole::Chrome && metrics.clear_status_actions) {
        if (metrics.mixed) t.text = HexColor(dk ? 0xFFFFFFu : 0u);
        t.hover_bg = t.fill_hover = ClearGlassTextPlate(dk, false);
        t.fill_pressed = HexColor(dk ? 0xFFFFFFu : 0u, 0.08f);
    }
    return t;
}

struct ClearAddressColors {
    D2D1_COLOR_F plate, text, secondary, hover;
};

inline ClearAddressColors ClearGlassAddressColors(bool dark, bool hovered) noexcept {
    // A single path can cross both black and white. Bound the *whole* field's
    // luminance so one ink stays readable even within a long breadcrumb.
    if (dark) return {ClearGlassTextPlate(true, hovered),
                      HexColor(0xFBFCFEu), HexColor(0xEFF3FAu), HexColor(0xFFFFFFu, 0.08f)};
    return {ClearGlassTextPlate(false, hovered),
            HexColor(0x090D15u), HexColor(0x1B2028u), HexColor(0x000000u, 0.07f)};
}

inline bool ClearGlassLightInk(float luminance, bool previous_light) noexcept {
    // At sqrt(1.05 * .05) - .05 the two inks tie. Below it, rounding
    // the dimmed panel down to BGRA8 can make black ink lose contrast.
    // Keep the light ink a little longer on the rising edge to avoid chatter.
    constexpr float black_min = 0.17912878f;
    constexpr float white_max = 1.05f / 4.54f - 0.05f;
    return luminance < black_min || (luminance <= white_max && previous_light);
}

inline D2D1_COLOR_F ClearGlassReadableInk(D2D1_COLOR_F ink, D2D1_COLOR_F background) noexcept {
    if (background.a <= 0.f) return ink;
    const float y = GlassLinearLuminance(background);
    const float foreground = GlassLinearLuminance(BlendOver(ink, background));
    if (desktop::render::text_contrast::ContrastRatio(y, foreground) >= 4.6f) return ink;
    const bool light = ClearGlassLightInk(y, foreground > y);
    return HexColor(light ? 0xFFFFFFu : 0x000000u);
}

inline Theme ClearListBandTheme(const Theme& base, const WindowGlassLumaGrid::ListBand& band) noexcept {
    if (!band.metrics.valid) return base;
    // The cached theme supplies next frame's polarity, including midtone corrections.
    auto metrics = band.metrics;
    const bool light = ClearGlassLightInk(band.luminance, metrics.light_ink);
    metrics.light_ink = light;
    metrics.dark_t = light ? 1.f : 0.f;
    Theme theme = MakeGlassZoneTheme(base, metrics, true, GlassZoneRole::FilePane);
    // Reserve opaque white/black for the ambiguous midtones. Keep the quieter
    // metadata ink on easy backgrounds and avoid another glyph/shadow pass.
    const float boost = std::clamp(light ? (band.luminance - 0.06f) / 0.10f
                                         : (0.36f - band.luminance) / 0.15f, 0.f, 1.f);
    const auto strong = HexColor(light ? 0xFFFFFFu : 0x000000u);
    theme.text = MixColor(HexColor(light ? 0xFBFCFEu : 0x090B11u), strong, boost);
    theme.text_secondary = WithAlpha(MixColor(HexColor(light ? 0xF0F3F8u : 0x191C24u), strong, boost),
                                     0.91f + 0.09f * boost);
    return theme;
}

} // namespace pulse::ui
