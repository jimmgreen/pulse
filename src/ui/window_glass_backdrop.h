#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1_1.h>
#include <wrl/client.h>

#include "../../extensions/desktop/host/render/text_contrast.h"
#include "window_glass_settings.h"
#include "window_glass_tint.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

namespace pulse::ui {

// Stable functional zone identifiers for temporal smoothing and hysteresis
// across frames (keyed by logical UI zone rather than screen RECT so 1px
// window moves never reset adaptive ink polarity).
enum class GlassZoneId : int {
    Shell = 0,
    TitleTabBar = 1,
    Toolbar = 2,
    FavoritesBar = 3,
    SidebarCard = 4,
    PaneHeader = 5,
    FilePane = 6,
    DetailsPanel = 7,
    StatusBar = 8,
    SettingsPage = 9,
    FloatingPill = 10,
    PaneHeader2 = 11,
    FilePane2 = 12,
    CustomBase = 16,
};

// Adaptive optical & readability metrics for any client-space glass zone.
// Produced by WindowGlassLumaGrid::SampleZone / SampleZonePx for BOTH live
// captured underlays and static wallpaper glass, with coherent fallback when
// `valid == false` (WUC HostBackdrop fallback).
struct GlassBackdropZoneMetrics {
    float mean_luma = 0.5f;              // Smoothed Rec.709 perceptual luma [0..1]
    float p10_luma = 0.5f;               // Dark 10th percentile luma [0..1]
    float p90_luma = 0.5f;               // Bright 90th percentile luma [0..1]
    float spread = 0.0f;                 // p90_luma - p10_luma [0..1]
    float dark_t = 0.0f;                 // Smooth glass polarity [0=light porcelain .. 1=dark smoked obsidian]
    float recommended_veil_alpha = 0.36f;// WCAG >= 4.5:1 solved glass veil alpha for this zone
    bool light_ink = false;              // True => light text/icons on dark glass; False => dark text/icons on light glass
    bool mixed = false;                  // True when spread > 0.28 (split dark/bright backdrop)
    bool valid = false;                  // True when backed by real frost_bmp samples

    // Glass veil tint RGB coupled to dark_t, carrying recommended_veil_alpha in .a.
    // Light polarity uses radiant ice-porcelain (0.985, 0.992, 1.000) to stay luminous
    // over mixed dark+light backdrops instead of turning muddy slate gray.
    // A theme pack's glass tint (window_glass_tint.h) moves both ends.
    D2D1_COLOR_F VeilTintColor() const noexcept {
        return TintGlassBlend(D2D1::ColorF(0.985f, 0.992f, 1.000f), D2D1::ColorF(0.078f, 0.090f, 0.122f),
                              dark_t, std::clamp(recommended_veil_alpha, 0.0f, 1.0f));
    }

    // Approximate composited background color behind text for ClearType / LumaText
    // subpixel blending so dark-on-light and light-on-dark glass text stays fringe-free.
    D2D1_COLOR_F EffectiveTextBackdrop() const noexcept {
        const float bg_l = std::clamp(mean_luma, 0.0f, 1.0f);
        const float a = std::clamp(recommended_veil_alpha, 0.0f, 1.0f);
        const D2D1_COLOR_F veil = VeilTintColor();
        const float vr = veil.r, vg = veil.g, vb = veil.b;
        return D2D1::ColorF(
            std::clamp(bg_l * (1.0f - a) + vr * a, 0.0f, 1.0f),
            std::clamp(bg_l * (1.0f - a) + vg * a, 0.0f, 1.0f),
            std::clamp(bg_l * (1.0f - a) + vb * a, 0.0f, 1.0f),
            1.0f);
    }
};

// Preset/frost-aware optical veil & extra-blur ranges so the default Clear preset
// (preset == 5, "清透水滴") is genuinely ultra-clear crystal Liquid Glass while
// Balanced (1), Frosted Velvet (3), and custom frost sliders step up progressively.
struct GlassVeilRange {
    float min_veil = 0.08f;
    float max_veil = 0.26f;
    float extra_blur_dip = 0.0f;
};

// Normalized optical frost tier in [0.0 = Ultra-Clear Crystal .. 1.0 = Deep Velvet Frosted].
inline float WindowGlassFrostTier(const WindowGlassSettings& settings) noexcept {
    auto s = settings;
    s.Normalize();
    if (s.custom) {
        return std::clamp(static_cast<float>(s.frost) / 100.0f, 0.0f, 1.0f);
    }
    switch (s.preset) {
    case 2: return 0.0f;  // Prism: crisp crystal lens
    case 1: return 0.45f; // Balanced Tahoe
    case 3: return 0.90f; // GoldenGateFrost (velvet frosted)
    case 5:
    default: return 0.0f; // Default Ultra-Clear Crystal Liquid Glass ("清透水滴")
    }
}

inline GlassVeilRange WindowGlassShellVeilRange(const WindowGlassSettings& settings) noexcept {
    auto s = settings;
    s.Normalize();
    if (!s.custom) {
        switch (s.preset) {
        case 2: return {0.06f, 0.24f, 0.0f}; // Prism: crisp crystal clear
        case 1: return {0.18f, 0.38f, 0.0f}; // Balanced
        case 3: return {0.28f, 0.50f, 0.0f}; // Frosted velvet
        case 5:
        default: return {0.08f, 0.26f, 0.0f}; // Default Ultra-Clear Crystal
        }
    }
    const float f = std::clamp(static_cast<float>(s.frost) / 100.0f, 0.0f, 1.0f);
    return {0.07f + 0.22f * f, 0.24f + 0.28f * f, 0.0f};
}

inline GlassVeilRange WindowGlassL1PanelVeilRange(const WindowGlassSettings& settings) noexcept {
    auto s = settings;
    s.Normalize();
    if (!s.custom) {
        switch (s.preset) {
        case 2: return {0.14f, 0.42f, 1.8f};
        case 1: return {0.28f, 0.58f, 3.5f};
        case 3: return {0.38f, 0.70f, 5.0f};
        case 5:
        default: return {0.16f, 0.44f, 2.0f};
        }
    }
    const float f = std::clamp(static_cast<float>(s.frost) / 100.0f, 0.0f, 1.0f);
    return {0.14f + 0.26f * f, 0.42f + 0.30f * f, 1.8f + 3.6f * f};
}

inline GlassVeilRange WindowGlassL2PaneVeilRange(const WindowGlassSettings& settings) noexcept {
    auto s = settings;
    s.Normalize();
    if (!s.custom) {
        switch (s.preset) {
        case 2: return {0.14f, 0.40f, 3.0f};
        case 1: return {0.32f, 0.60f, 5.5f};
        case 3: return {0.46f, 0.74f, 7.8f};
        case 5:
        default: return {0.16f, 0.42f, 3.8f};
        }
    }
    const float f = std::clamp(static_cast<float>(s.frost) / 100.0f, 0.0f, 1.0f);
    return {0.14f + 0.34f * f, 0.40f + 0.36f * f, 3.2f + 4.8f * f};
}

// Describes an elevated L1 floating glass card or flat L2 frosted reading pane
// rendered over the L0 full-window Liquid Glass shell.
// Coordinate unit: rect_dip / radius_dip / extra_blur_dip are in DIPs (= client_px / dpi_scale).
// Negative min_veil_alpha / max_veil_alpha / extra_blur_dip resolve automatically from
// the active WindowGlassSettings preset/frost tier via ResolveGlassPanelSpec().
struct GlassPanelSpec {
    D2D1_RECT_F rect_dip{};        // Panel rectangle in client DIPs
    float radius_dip = 12.0f;      // Corner radius in DIPs
    float extra_blur_dip = -1.0f;  // Additional Gaussian frost sigma above shell baseline (<0 = auto from preset)
    float min_veil_alpha = -1.0f;  // Floor veil alpha for WCAG contrast solver (<0 = auto from preset)
    float max_veil_alpha = -1.0f;  // Ceiling veil alpha for WCAG contrast solver (<0 = auto from preset)
    float bezel_scale = 1.0f;      // 1.0 = full convex Snell bezel (L1); 0.0 = distortion-free reading pane (L2)
    bool elevated = true;          // True = L1 floating card (shadow + Fresnel rim + separation hairline); False = L2 pane
    int zone_id = -1;              // Optional GlassZoneId for temporal smoothing (-1 = stateless)
    bool draw_rim = true;          // Whether to render directional Fresnel specular rim / hairline
};

inline GlassPanelSpec ResolveGlassPanelSpec(const GlassPanelSpec& spec,
                                            const WindowGlassSettings& settings) noexcept {
    GlassPanelSpec out = spec;
    const GlassVeilRange r = (spec.bezel_scale <= 0.01f || !spec.elevated)
        ? WindowGlassL2PaneVeilRange(settings)
        : WindowGlassL1PanelVeilRange(settings);
    if (out.min_veil_alpha < 0.0f) out.min_veil_alpha = r.min_veil;
    if (out.max_veil_alpha < 0.0f) out.max_veil_alpha = r.max_veil;
    if (out.extra_blur_dip < 0.0f) out.extra_blur_dip = r.extra_blur_dip;
    return out;
}

inline D2D1_RECT_F GlassRectPxToDip(const D2D1_RECT_F& rect_px, float scale) noexcept {
    const float inv = 1.0f / std::max(0.5f, scale);
    return D2D1::RectF(rect_px.left * inv, rect_px.top * inv, rect_px.right * inv, rect_px.bottom * inv);
}

inline D2D1_SIZE_F GlassSizePxToDip(const D2D1_RECT_F& window_px, float scale) noexcept {
    const float inv = 1.0f / std::max(0.5f, scale);
    return D2D1::SizeF(std::max(0.0f, (window_px.right - window_px.left) * inv),
                       std::max(0.0f, (window_px.bottom - window_px.top) * inv));
}

// Convenience builder for an L1 floating glass card (Details, elevated chrome)
// from MainRenderer's client physical-pixel rectangle.
// Leaving min_veil / max_veil / extra_blur_dip < 0 automatically tracks the active preset/frost.
inline GlassPanelSpec MakeL1FloatingGlassPanelPx(const D2D1_RECT_F& rect_px,
                                                 float scale,
                                                 GlassZoneId zone,
                                                 float radius_dip = 14.0f,
                                                 float min_veil = -1.0f,
                                                 float max_veil = -1.0f,
                                                 float extra_blur_dip = -1.0f,
                                                 float bezel_scale = 0.80f) noexcept {
    GlassPanelSpec spec{};
    spec.rect_dip = GlassRectPxToDip(rect_px, scale);
    spec.radius_dip = radius_dip;
    spec.extra_blur_dip = extra_blur_dip;
    spec.min_veil_alpha = min_veil;
    spec.max_veil_alpha = max_veil;
    spec.bezel_scale = bezel_scale;
    spec.elevated = true;
    spec.zone_id = static_cast<int>(zone);
    spec.draw_rim = true;
    return spec;
}

// Convenience builder for an L2 crystal/frosted glass reading pane (File Pane, Settings page)
// with zero interior lens distortion and preset-adaptive clarity (ultra-clear on default preset 5).
inline GlassPanelSpec MakeL2FrostedPanePanelPx(const D2D1_RECT_F& rect_px,
                                               float scale,
                                               GlassZoneId zone = GlassZoneId::FilePane,
                                               float radius_dip = 12.0f,
                                               float min_veil = -1.0f,
                                               float max_veil = -1.0f,
                                               float extra_blur_dip = -1.0f) noexcept {
    GlassPanelSpec spec{};
    spec.rect_dip = GlassRectPxToDip(rect_px, scale);
    spec.radius_dip = radius_dip;
    spec.extra_blur_dip = extra_blur_dip;
    spec.min_veil_alpha = min_veil;
    spec.max_veil_alpha = max_veil;
    spec.bezel_scale = 0.0f;
    spec.elevated = false;
    spec.zone_id = static_cast<int>(zone);
    spec.draw_rim = true;
    return spec;
}

// 16x16 smoothed perceptual Rec.709 luminance & RGB grid populated from the
// blurred 1/4-res frost_bmp (shared by BOTH live WindowUnderlaySource and static
// WindowGlassPlate). Provides per-zone hysteresis, temporal smoothing, polarity
// coupling, and WCAG >= 4.5:1 veil alpha solving via text_contrast::SolveGlassVeilAlpha.
class WindowGlassLumaGrid {
public:
    static constexpr size_t kGridSide = desktop::render::text_contrast::kGridSide; // 16
    static constexpr size_t kCellCount = kGridSide * kGridSide;                    // 256
    static constexpr size_t kMaxTrackedZones = 64;
    static constexpr size_t kMaxPanelVeils = 16;

    void BeginFrame(uint64_t now_ms, int opacity_percent = 60, bool dragging = false) noexcept {
        frame_tick_ms_ = now_ms ? now_ms : GetTickCount64();
        opacity_percent_ = std::clamp(opacity_percent, 0, 100);
        settings_.opacity = opacity_percent_;
        dragging_ = dragging;
        ClearShellVeil();
    }

    void BeginFrame(uint64_t now_ms, const WindowGlassSettings& settings, bool dragging = false) noexcept {
        frame_tick_ms_ = now_ms ? now_ms : GetTickCount64();
        SetGlassSettings(settings);
        dragging_ = dragging;
        ClearShellVeil();
    }

    void SetGlassSettings(const WindowGlassSettings& settings) noexcept {
        settings_ = settings;
        settings_.Normalize();
        opacity_percent_ = std::clamp(settings_.opacity, 0, 100);
    }

    const WindowGlassSettings& GlassSettings() const noexcept { return settings_; }

    void ClearPanelZones() noexcept {
        panel_zone_mask_ = 0u;
        panel_veils_.fill({});
    }

    void MarkPanelZone(int zone_id) noexcept {
        if (zone_id >= 0 && zone_id < 32) {
            panel_zone_mask_ |= (1u << static_cast<unsigned>(zone_id));
        }
    }

    // Records an L1/L2 panel's actual rendered veil tint & vibrancy so sub-zones
    // inside that panel (e.g. horizontal FilePane columns on Edge+QQ split desktops)
    // can evaluate true post-panel ink polarity via SampleZoneOverPanelPx().
    void SetPanelVeil(int zone_id, D2D1_COLOR_F veil_tint, float vibrancy = 1.68f) noexcept {
        if (zone_id >= 0 && static_cast<size_t>(zone_id) < kMaxPanelVeils) {
            auto& pv = panel_veils_[static_cast<size_t>(zone_id)];
            pv.tint = veil_tint;
            pv.vibrancy = std::isfinite(vibrancy) ? std::clamp(vibrancy, 0.5f, 2.5f) : 1.0f;
            pv.active = (veil_tint.a > 0.001f);
        }
    }

    // Records the active L0 full-window shell tint & vibrancy so L0-hosted chrome
    // zones (TitleTabBar, Toolbar, FavoritesBar, card-less Sidebar / per-band
    // CustomBase+band zones, PaneHeader, StatusBar, FloatingPill) evaluate ink
    // polarity and WCAG contrast against the ACTUAL post-shell pixels rendered
    // behind them rather than raw un-tinted backdrop samples.
    void SetShellVeil(D2D1_COLOR_F veil_tint, float vibrancy = 1.82f) noexcept {
        shell_veil_ = veil_tint;
        shell_vibrancy_ = std::isfinite(vibrancy) ? std::clamp(vibrancy, 0.5f, 2.5f) : 1.0f;
        shell_veil_active_ = (veil_tint.a > 0.001f);
    }

    void ClearShellVeil() noexcept {
        shell_veil_ = {};
        shell_vibrancy_ = 1.0f;
        shell_veil_active_ = false;
        ClearPanelZones();
    }

    void SetOpacityPercent(int opacity_percent) noexcept {
        opacity_percent_ = std::clamp(opacity_percent, 0, 100);
        settings_.opacity = opacity_percent_;
    }

    void SetDragging(bool dragging) noexcept { dragging_ = dragging; }

    // Marks current grid samples invalid (e.g. while on WUC HostBackdrop fallback)
    // without wiping tracked zone smoothing history on transient glitches.
    void Invalidate() noexcept {
        valid_ = false;
        ClearShellVeil();
    }

    void Reset() noexcept {
        valid_ = false;
        generation_ = 0;
        cells_.fill({});
        lumas_.fill(0.5f);
        cell_lins_.fill(0.214f);
        zones_.fill({});
        stateless_cache_.fill({});
        stateless_cache_next_ = 0;
        ClearShellVeil();
    }

    bool Valid() const noexcept { return valid_; }
    uint64_t Generation() const noexcept { return generation_; }
    int OpacityPercent() const noexcept { return opacity_percent_; }

    // True when any tracked zone's dark_t smoother is still transitioning toward its
    // target light_ink polarity (used to gate optional follow-up redraws on static scenes).
    bool HasUnconvergedPolarity() const noexcept {
        for (const auto& st : zones_) {
            if (!st.initialized) continue;
            const float target = st.light_ink ? 1.0f : 0.0f;
            if (std::fabs(target - st.dark_t) > 0.02f) return true;
        }
        return false;
    }

    // Compact 64-bit signature of all active ink-relevant state: valid flag, settings
    // opacity, shell veil, active panel veils, and every tracked zone's polarity,
    // quantized dark_t (1/16), quantized veil_alpha (1/32), and mixed state.
    // When the 16x16 luma grid updated since a tracked UI zone was last sampled (e.g.
    // during a retained-FG video frame), projects that zone's polarity against the fresh
    // grid and current veils so dark<->bright video shifts invalidate FG immediately.
    uint64_t ComputeInkSignature() const noexcept {
        auto mix = [](uint64_t h, uint64_t v) noexcept -> uint64_t {
            h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            return h;
        };
        auto quant = [](float v, float scale) noexcept -> uint64_t {
            return static_cast<uint64_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * scale));
        };
        auto mix_color = [&](uint64_t h, D2D1_COLOR_F c, float vib) noexcept -> uint64_t {
            h = mix(h, quant(c.r, 16.0f) | (quant(c.g, 16.0f) << 8) |
                       (quant(c.b, 16.0f) << 16) | (quant(c.a, 32.0f) << 24));
            h = mix(h, static_cast<uint64_t>(std::lround(std::clamp(vib, 0.0f, 3.0f) * 16.0f)));
            return h;
        };

        uint64_t h = 0xcbf29ce484222325ULL;
        h = mix(h, valid_ ? 1ULL : 0ULL);
        h = mix(h, static_cast<uint64_t>(opacity_percent_));
        h = mix(h, static_cast<uint64_t>(panel_zone_mask_));
        h = mix(h, shell_veil_active_ ? 1ULL : 0ULL);
        if (shell_veil_active_) {
            h = mix_color(h, shell_veil_, shell_vibrancy_);
        }
        for (size_t i = 0; i < kMaxPanelVeils; ++i) {
            if (panel_veils_[i].active) {
                h = mix(h, 0x100ULL | static_cast<uint64_t>(i));
                h = mix_color(h, panel_veils_[i].tint, panel_veils_[i].vibrancy);
            }
        }

        const uint64_t now = frame_tick_ms_ ? frame_tick_ms_ : GetTickCount64();
        for (size_t i = 0; i < kMaxTrackedZones; ++i) {
            const ZoneState& st = zones_[i];
            if (!st.initialized) continue;
            bool eff_light_ink = st.light_ink;
            float eff_dark_t = st.dark_t;
            bool eff_mixed = st.mixed;

            if (valid_ && st.raw_valid) {
                bool overlay_active = false;
                D2D1_COLOR_F overlay_veil{};
                float overlay_vib = 1.0f;
                ResolveZoneOverlay(static_cast<int>(i), st.raw_parent_panel,
                                   overlay_active, overlay_veil, overlay_vib);
                const bool overlay_changed =
                    (st.raw_overlay_active != overlay_active) ||
                    (overlay_active && !ColorEqual(st.raw_overlay_veil, overlay_veil)) ||
                    (overlay_active && st.raw_overlay_vib != overlay_vib);
                const bool grid_changed = (st.raw_gen != generation_);
                const uint64_t dt_u64 = (now >= st.last_tick_ms) ? (now - st.last_tick_ms) : 0u;

                if (dt_u64 > 0u && (grid_changed || overlay_changed ||
                                    std::fabs(st.raw_eff_lin - st.eff_lin) > 0.01f)) {
                    float proj_raw_eff_lin = st.raw_eff_lin;
                    float proj_raw_p10 = st.raw_p10;
                    float proj_raw_p90 = st.raw_p90;
                    if (grid_changed || overlay_changed) {
                        ComputeZoneRawLumaSummary(
                            st.raw_nx0, st.raw_ny0, st.raw_nx1, st.raw_ny1,
                            overlay_active, overlay_veil, overlay_vib,
                            proj_raw_eff_lin, proj_raw_p10, proj_raw_p90);
                    }
                    const float dt = static_cast<float>(dt_u64);
                    const float tau = dragging_ ? 240.0f : 160.0f;
                    const float alpha = (dt >= 600.0f) ? 1.0f : (1.0f - std::exp(-dt / tau));
                    const float sim_eff_lin = st.eff_lin + (proj_raw_eff_lin - st.eff_lin) * alpha;
                    const float sim_p10 = st.p10_luma + (proj_raw_p10 - st.p10_luma) * alpha;
                    const float sim_p90 = st.p90_luma + (proj_raw_p90 - st.p90_luma) * alpha;

                    namespace tc = desktop::render::text_contrast;
                    const tc::Srgb ov_rgb{tc::Unit(overlay_veil.r), tc::Unit(overlay_veil.g), tc::Unit(overlay_veil.b)};
                    const bool tie_dark = overlay_active ? (tc::PerceivedLuma(ov_rgb) < 0.45f) : st.raw_theme_dark;
                    const float dark_lin_thr = tie_dark ? 0.265f : 0.260f;
                    const float light_lin_thr = tie_dark ? 0.292f : 0.288f;
                    eff_light_ink = tc::ResolveHysteresisLightInk(
                        sim_eff_lin, true, st.light_ink, tie_dark, dark_lin_thr, light_lin_thr);
                    const float target_dark_t = eff_light_ink ? 1.0f : 0.0f;
                    const float pol_alpha = (dt >= 450.0f) ? 1.0f : (1.0f - std::exp(-dt / 85.0f));
                    eff_dark_t = st.dark_t + (target_dark_t - st.dark_t) * pol_alpha;
                    if (std::fabs(target_dark_t - eff_dark_t) < 0.02f) eff_dark_t = target_dark_t;
                    eff_mixed = (std::max(0.0f, sim_p90 - sim_p10) > 0.28f);
                }
            }

            const uint64_t zbits =
                (static_cast<uint64_t>(i) << 40) |
                (eff_light_ink ? (1ULL << 32) : 0ULL) |
                (eff_mixed ? (1ULL << 33) : 0ULL) |
                (quant(eff_dark_t, 16.0f) << 16) |
                quant(st.veil_alpha, 32.0f);
            h = mix(h, zbits);
        }
        return h;
    }

    // Updates the 16x16 grid from a 16x16 PBGRA8 buffer (premultiplied or opaque BGRA).
    // Returns true if perceived average luma shifted noticeably (> 0.025) or on first valid fill.
    bool UpdateGridPbgra16x16(const uint8_t* pbgra, uint32_t pitch_bytes) noexcept {
        if (!pbgra || pitch_bytes < kGridSide * 4u) return false;
        namespace tc = desktop::render::text_contrast;
        float max_delta = 0.0f;
        const bool was_valid = valid_;
        for (size_t y = 0; y < kGridSide; ++y) {
            const uint8_t* row = pbgra + y * pitch_bytes;
            for (size_t x = 0; x < kGridSide; ++x) {
                const uint8_t* p = row + x * 4u;
                const float a = static_cast<float>(p[3]) / 255.0f;
                tc::Srgb c{
                    static_cast<float>(p[2]) / 255.0f,
                    static_cast<float>(p[1]) / 255.0f,
                    static_cast<float>(p[0]) / 255.0f,
                };
                if (a > 0.01f && a < 0.999f) {
                    c.r = tc::Unit(c.r / a);
                    c.g = tc::Unit(c.g / a);
                    c.b = tc::Unit(c.b / a);
                }
                const float l = tc::PerceivedLuma(c);
                const size_t idx = y * kGridSide + x;
                max_delta = std::max(max_delta, std::fabs(l - lumas_[idx]));
                cells_[idx] = c;
                lumas_[idx] = l;
                cell_lins_[idx] = tc::RelativeLuminance(c);
            }
        }
        valid_ = true;
        ++generation_;
        return !was_valid || max_delta > 0.03f;
    }

    // Populates the 16x16 grid by sampling a larger PBGRA buffer over normalized [u0..u1, v0..v1].
    bool UpdateGridFromPbgraRegion(const uint8_t* pbgra, uint32_t width, uint32_t height, uint32_t pitch_bytes,
                                   float u0 = 0.0f, float v0 = 0.0f, float u1 = 1.0f, float v1 = 1.0f) noexcept {
        if (!pbgra || width == 0 || height == 0 || pitch_bytes < width * 4u) return false;
        u0 = std::clamp(u0, 0.0f, 1.0f);
        u1 = std::clamp(u1, u0, 1.0f);
        v0 = std::clamp(v0, 0.0f, 1.0f);
        v1 = std::clamp(v1, v0, 1.0f);
        if (u1 - u0 < 1e-5f || v1 - v0 < 1e-5f) return false;

        std::array<uint8_t, kCellCount * 4u> packed{};
        for (size_t gy = 0; gy < kGridSide; ++gy) {
            const float v_start = v0 + (static_cast<float>(gy) / static_cast<float>(kGridSide)) * (v1 - v0);
            const float v_end = v0 + (static_cast<float>(gy + 1) / static_cast<float>(kGridSide)) * (v1 - v0);
            const uint32_t py0 = std::min(height - 1u, static_cast<uint32_t>(v_start * height));
            const uint32_t py1 = std::max(py0 + 1u, std::min(height, static_cast<uint32_t>(std::ceil(v_end * height))));
            for (size_t gx = 0; gx < kGridSide; ++gx) {
                const float u_start = u0 + (static_cast<float>(gx) / static_cast<float>(kGridSide)) * (u1 - u0);
                const float u_end = u0 + (static_cast<float>(gx + 1) / static_cast<float>(kGridSide)) * (u1 - u0);
                const uint32_t px0 = std::min(width - 1u, static_cast<uint32_t>(u_start * width));
                const uint32_t px1 = std::max(px0 + 1u, std::min(width, static_cast<uint32_t>(std::ceil(u_end * width))));

                // Average up to 4x4 subsamples inside each cell so narrow bright/dark strips aren't missed.
                const uint32_t step_x = std::max(1u, (px1 - px0) / 4u);
                const uint32_t step_y = std::max(1u, (py1 - py0) / 4u);
                uint32_t sr = 0, sg = 0, sb = 0, sa = 0, n = 0;
                for (uint32_t y = py0; y < py1; y += step_y) {
                    const uint8_t* row = pbgra + static_cast<size_t>(y) * pitch_bytes;
                    for (uint32_t x = px0; x < px1; x += step_x) {
                        const uint8_t* p = row + static_cast<size_t>(x) * 4u;
                        sb += p[0];
                        sg += p[1];
                        sr += p[2];
                        sa += p[3];
                        ++n;
                    }
                }
                if (n == 0) n = 1;
                uint8_t* dst = packed.data() + (gy * kGridSide + gx) * 4u;
                dst[0] = static_cast<uint8_t>(sb / n);
                dst[1] = static_cast<uint8_t>(sg / n);
                dst[2] = static_cast<uint8_t>(sr / n);
                dst[3] = static_cast<uint8_t>(sa / n);
            }
        }
        return UpdateGridPbgra16x16(packed.data(), static_cast<uint32_t>(kGridSide * 4u));
    }

    // Populates the 16x16 grid with a uniform color (useful for tests or solid fallbacks).
    void UpdateGridUniform(D2D1_COLOR_F color) noexcept {
        namespace tc = desktop::render::text_contrast;
        const tc::Srgb c{tc::Unit(color.r), tc::Unit(color.g), tc::Unit(color.b)};
        const float l = tc::PerceivedLuma(c);
        const float lin = tc::RelativeLuminance(c);
        cells_.fill(c);
        lumas_.fill(l);
        cell_lins_.fill(lin);
        valid_ = true;
        ++generation_;
    }

    // Samples adaptive glass metrics for `rect_dip` within `window_dip`.
    // Unit-invariant as long as `rect_dip` and `window_dip` share the same coordinate unit.
    // Leaving min_veil / max_veil < 0 resolves preset/frost-aware bounds for `zone_id`
    // automatically (ultra-clear on default preset 5, progressively deeper on Balanced/Frosted).
    GlassBackdropZoneMetrics SampleZone(D2D1_RECT_F rect_dip,
                                        D2D1_SIZE_F window_dip,
                                        bool theme_dark,
                                        int zone_id = -1,
                                        float min_veil = -1.0f,
                                        float max_veil = -1.0f) noexcept {
        return SampleZoneInternal(rect_dip, window_dip, theme_dark, zone_id, min_veil, max_veil, -1);
    }

    GlassBackdropZoneMetrics SampleZone(D2D1_RECT_F rect_dip,
                                        D2D1_SIZE_F window_dip,
                                        bool theme_dark,
                                        GlassZoneId zone_id,
                                        float min_veil = -1.0f,
                                        float max_veil = -1.0f) noexcept {
        return SampleZoneInternal(rect_dip, window_dip, theme_dark, static_cast<int>(zone_id), min_veil, max_veil, -1);
    }

    // Samples a sub-region (e.g. a horizontal FilePane column or row band) evaluated
    // against the ACTUAL post-veil pixels of its parent L1/L2 panel (`parent_panel_zone`).
    GlassBackdropZoneMetrics SampleZoneOverPanel(D2D1_RECT_F rect_dip,
                                                 D2D1_SIZE_F window_dip,
                                                 bool theme_dark,
                                                 int sub_zone_id,
                                                 GlassZoneId parent_panel_zone,
                                                 float min_veil = -1.0f,
                                                 float max_veil = -1.0f) noexcept {
        return SampleZoneInternal(rect_dip, window_dip, theme_dark, sub_zone_id, min_veil, max_veil,
                                  static_cast<int>(parent_panel_zone));
    }

    // Convenience overload accepting client physical-pixel rects directly (MainRenderer convention).
    GlassBackdropZoneMetrics SampleZonePx(D2D1_RECT_F rect_px,
                                          D2D1_RECT_F window_rect_px,
                                          bool theme_dark,
                                          int zone_id = -1,
                                          float min_veil = -1.0f,
                                          float max_veil = -1.0f) noexcept {
        const D2D1_SIZE_F win_sz = D2D1::SizeF(
            std::max(0.0f, window_rect_px.right - window_rect_px.left),
            std::max(0.0f, window_rect_px.bottom - window_rect_px.top));
        const D2D1_RECT_F local = D2D1::RectF(
            rect_px.left - window_rect_px.left,
            rect_px.top - window_rect_px.top,
            rect_px.right - window_rect_px.left,
            rect_px.bottom - window_rect_px.top);
        return SampleZoneInternal(local, win_sz, theme_dark, zone_id, min_veil, max_veil, -1);
    }

    GlassBackdropZoneMetrics SampleZonePx(D2D1_RECT_F rect_px,
                                          D2D1_RECT_F window_rect_px,
                                          bool theme_dark,
                                          GlassZoneId zone_id,
                                          float min_veil = -1.0f,
                                          float max_veil = -1.0f) noexcept {
        return SampleZonePx(rect_px, window_rect_px, theme_dark, static_cast<int>(zone_id), min_veil, max_veil);
    }

    GlassBackdropZoneMetrics SampleZoneOverPanelPx(D2D1_RECT_F rect_px,
                                                   D2D1_RECT_F window_rect_px,
                                                   bool theme_dark,
                                                   int sub_zone_id,
                                                   GlassZoneId parent_panel_zone,
                                                   float min_veil = -1.0f,
                                                   float max_veil = -1.0f) noexcept {
        const D2D1_SIZE_F win_sz = D2D1::SizeF(
            std::max(0.0f, window_rect_px.right - window_rect_px.left),
            std::max(0.0f, window_rect_px.bottom - window_rect_px.top));
        const D2D1_RECT_F local = D2D1::RectF(
            rect_px.left - window_rect_px.left,
            rect_px.top - window_rect_px.top,
            rect_px.right - window_rect_px.left,
            rect_px.bottom - window_rect_px.top);
        return SampleZoneInternal(local, win_sz, theme_dark, sub_zone_id, min_veil, max_veil,
                                  static_cast<int>(parent_panel_zone));
    }

private:
    static bool ColorEqual(D2D1_COLOR_F a, D2D1_COLOR_F b) noexcept {
        return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
    }

    void ResolveZoneOverlay(int zone_id, int parent_panel_zone,
                            bool& overlay_active, D2D1_COLOR_F& overlay_veil,
                            float& overlay_vib) const noexcept {
        overlay_active = false;
        overlay_veil = {};
        overlay_vib = 1.0f;
        if (parent_panel_zone >= 0 && static_cast<size_t>(parent_panel_zone) < kMaxPanelVeils &&
            panel_veils_[static_cast<size_t>(parent_panel_zone)].active) {
            const auto& pv = panel_veils_[static_cast<size_t>(parent_panel_zone)];
            overlay_active = true;
            overlay_veil = pv.tint;
            overlay_vib = pv.vibrancy;
        } else if (shell_veil_active_ && IsShellHostedChromeZone(zone_id)) {
            overlay_active = true;
            overlay_veil = shell_veil_;
            overlay_vib = shell_vibrancy_;
        }
    }

    void CollectZoneSamples(float nx0, float ny0, float nx1, float ny1,
                            bool overlay_active, D2D1_COLOR_F overlay_veil, float overlay_vib,
                            desktop::render::text_contrast::Samples& samples,
                            std::array<float, kCellCount>& zone_lumas,
                            std::array<float, kCellCount>& zone_lins,
                            double& luma_sum, double& lin_sum) const noexcept {
        namespace tc = desktop::render::text_contrast;
        const tc::Srgb overlay_rgb{tc::Unit(overlay_veil.r), tc::Unit(overlay_veil.g), tc::Unit(overlay_veil.b)};
        const float overlay_a = tc::Unit(overlay_veil.a);

        samples.count = 0;
        luma_sum = 0.0;
        lin_sum = 0.0;

        const auto push_sample = [&](tc::Srgb c, float l, float precomputed_lin) noexcept {
            if (samples.count >= kCellCount) return;
            float lin_y = precomputed_lin;
            if (overlay_active) {
                const tc::Srgb vib{
                    tc::Unit(l + (c.r - l) * overlay_vib),
                    tc::Unit(l + (c.g - l) * overlay_vib),
                    tc::Unit(l + (c.b - l) * overlay_vib),
                };
                c = tc::SourceOver(vib, overlay_rgb, overlay_a);
                l = tc::PerceivedLuma(c);
                lin_y = tc::RelativeLuminance(c);
            } else if (lin_y < 0.0f) {
                lin_y = tc::RelativeLuminance(c);
            }
            samples.colors[samples.count] = c;
            zone_lumas[samples.count] = l;
            zone_lins[samples.count] = lin_y;
            ++samples.count;
            luma_sum += l;
            lin_sum += lin_y;
        };

        const float grid_f = static_cast<float>(kGridSide);
        const float span_x = (nx1 - nx0) * grid_f;
        const float span_y = (ny1 - ny0) * grid_f;
        if (span_x < 3.5f || span_y < 3.5f) {
            // Bilinear sub-grid sampling for narrow strips & small rows (e.g. 28~40px
            // sidebar rows/bands, titlebar, status bar, pills): eliminates 1/16 grid
            // quantization jumps and prevents adjacent bands from leaking into a row.
            const size_t nx_cnt = std::clamp<size_t>(
                static_cast<size_t>(std::ceil(span_x * 1.5f)), 3u, kGridSide);
            const size_t ny_cnt = std::clamp<size_t>(
                static_cast<size_t>(std::ceil(span_y * 1.5f)), 3u, kGridSide);
            for (size_t sy = 0; sy < ny_cnt; ++sy) {
                const float fy = (ny0 + (ny1 - ny0) * ((static_cast<float>(sy) + 0.5f) / static_cast<float>(ny_cnt))) * grid_f;
                for (size_t sx = 0; sx < nx_cnt; ++sx) {
                    const float fx = (nx0 + (nx1 - nx0) * ((static_cast<float>(sx) + 0.5f) / static_cast<float>(nx_cnt))) * grid_f;
                    const tc::Srgb c = SampleCellBilinear(fx, fy);
                    push_sample(c, tc::PerceivedLuma(c), -1.0f);
                }
            }
        } else {
            const float fx0 = nx0 * grid_f;
            const float fy0 = ny0 * grid_f;
            const float fx1 = nx1 * grid_f;
            const float fy1 = ny1 * grid_f;
            size_t x0 = std::min(kGridSide - 1u, static_cast<size_t>(std::floor(fx0)));
            size_t y0 = std::min(kGridSide - 1u, static_cast<size_t>(std::floor(fy0)));
            size_t x1 = std::clamp<size_t>(static_cast<size_t>(std::ceil(fx1)), x0 + 1u, kGridSide);
            size_t y1 = std::clamp<size_t>(static_cast<size_t>(std::ceil(fy1)), y0 + 1u, kGridSide);
            // Trim barely-grazed outer cells (< 15% overlap) when interior cells exist.
            if (x1 - x0 >= 3u && (fx0 - std::floor(fx0)) > 0.85f) ++x0;
            if (x1 - x0 >= 3u && (std::ceil(fx1) - fx1) > 0.85f) --x1;
            if (y1 - y0 >= 3u && (fy0 - std::floor(fy0)) > 0.85f) ++y0;
            if (y1 - y0 >= 3u && (std::ceil(fy1) - fy1) > 0.85f) --y1;
            for (size_t y = y0; y < y1; ++y) {
                for (size_t x = x0; x < x1; ++x) {
                    const size_t idx = y * kGridSide + x;
                    push_sample(cells_[idx], lumas_[idx], cell_lins_[idx]);
                }
            }
        }
    }

    void ComputeZoneRawLumaSummary(float nx0, float ny0, float nx1, float ny1,
                                   bool overlay_active, D2D1_COLOR_F overlay_veil, float overlay_vib,
                                   float& out_eff_lin, float& out_p10, float& out_p90) const noexcept {
        namespace tc = desktop::render::text_contrast;
        tc::Samples samples{};
        std::array<float, kCellCount> zone_lumas{};
        std::array<float, kCellCount> zone_lins{};
        double luma_sum = 0.0;
        double lin_sum = 0.0;
        CollectZoneSamples(nx0, ny0, nx1, ny1, overlay_active, overlay_veil, overlay_vib,
                           samples, zone_lumas, zone_lins, luma_sum, lin_sum);
        if (samples.count == 0) return;
        const float raw_mean_lin = static_cast<float>(lin_sum / static_cast<double>(samples.count));
        std::sort(zone_lumas.begin(), zone_lumas.begin() + static_cast<ptrdiff_t>(samples.count));
        std::sort(zone_lins.begin(), zone_lins.begin() + static_cast<ptrdiff_t>(samples.count));
        const size_t i10 = (samples.count > 1) ? ((samples.count - 1) * 10u) / 100u : 0u;
        const size_t i50 = (samples.count > 1) ? ((samples.count - 1) * 50u) / 100u : 0u;
        const size_t i90 = (samples.count > 1) ? ((samples.count - 1) * 90u) / 100u : 0u;
        out_p10 = zone_lumas[i10];
        out_p90 = zone_lumas[i90];
        out_eff_lin = 0.55f * zone_lins[i50] + 0.45f * raw_mean_lin;
    }

    GlassBackdropZoneMetrics SampleZoneInternal(D2D1_RECT_F rect_dip,
                                                D2D1_SIZE_F window_dip,
                                                bool theme_dark,
                                                int zone_id,
                                                float min_veil,
                                                float max_veil,
                                                int parent_panel_zone) noexcept {
        namespace tc = desktop::render::text_contrast;
        if (min_veil < 0.0f || max_veil < 0.0f) {
            const int range_zone = (parent_panel_zone >= 0) ? parent_panel_zone : zone_id;
            const GlassVeilRange auto_r = DefaultVeilRangeForZone(range_zone);
            if (min_veil < 0.0f) min_veil = auto_r.min_veil;
            if (max_veil < 0.0f) max_veil = auto_r.max_veil;
        }
        const float op_norm = static_cast<float>(std::clamp(opacity_percent_, 0, 100)) / 100.0f;
        // Scale veil smoothly around default opacity=60 (0.60 -> 1.0x; 0 -> 0.40x; 100 -> rich tint).
        const float op_scale = (op_norm <= 0.60f)
            ? (0.40f + 0.60f * (op_norm / 0.60f))
            : (1.00f + 0.36f * ((op_norm - 0.60f) / 0.40f));
        const float high_op = (op_norm > 0.60f) ? ((op_norm - 0.60f) / 0.40f) : 0.0f;
        const float low_max_scale = (op_norm < 0.60f) ? (0.68f + 0.32f * (op_norm / 0.60f)) : 1.0f;
        const float eff_max = std::clamp(max_veil * low_max_scale + high_op * 0.38f, 0.08f, 0.88f);
        const float eff_min = std::clamp(min_veil * op_scale + high_op * 0.30f, 0.03f, eff_max);

        if (!valid_ || window_dip.width <= 1e-3f || window_dip.height <= 1e-3f ||
            rect_dip.right <= rect_dip.left || rect_dip.bottom <= rect_dip.top) {
            return MakeFallbackMetrics(theme_dark, eff_min, eff_max);
        }

        const float nx0 = std::clamp(rect_dip.left / window_dip.width, 0.0f, 1.0f);
        const float ny0 = std::clamp(rect_dip.top / window_dip.height, 0.0f, 1.0f);
        const float nx1 = std::clamp(rect_dip.right / window_dip.width, 0.0f, 1.0f);
        const float ny1 = std::clamp(rect_dip.bottom / window_dip.height, 0.0f, 1.0f);
        if (nx1 <= nx0 || ny1 <= ny0) {
            return MakeFallbackMetrics(theme_dark, eff_min, eff_max);
        }

        bool overlay_active = false;
        D2D1_COLOR_F overlay_veil{};
        float overlay_vib = 1.0f;
        ResolveZoneOverlay(zone_id, parent_panel_zone, overlay_active, overlay_veil, overlay_vib);
        const tc::Srgb overlay_rgb{tc::Unit(overlay_veil.r), tc::Unit(overlay_veil.g), tc::Unit(overlay_veil.b)};
        const float frost_tier = WindowGlassFrostTier(settings_);

        const bool tracked = (zone_id >= 0 && static_cast<size_t>(zone_id) < kMaxTrackedZones);
        const uint64_t now = frame_tick_ms_ ? frame_tick_ms_ : GetTickCount64();

        // Fast lookup cache for stateless queries (`zone_id < 0`, e.g. breadcrumb segments).
        if (!tracked) {
            for (const auto& entry : stateless_cache_) {
                if (entry.valid && entry.gen == generation_ &&
                    entry.nx0 == nx0 && entry.ny0 == ny0 && entry.nx1 == nx1 && entry.ny1 == ny1 &&
                    entry.theme_dark == theme_dark &&
                    entry.overlay_active == overlay_active &&
                    (!overlay_active || (ColorEqual(entry.overlay_veil, overlay_veil) && entry.overlay_vib == overlay_vib)) &&
                    entry.eff_min == eff_min && entry.eff_max == eff_max &&
                    entry.high_op == high_op && entry.frost_tier == frost_tier) {
                    return entry.metrics;
                }
            }
        }

        // Per-generation raw grid cache for tracked zones: avoids re-sampling up to 256 cells,
        // RelativeLuminance pow(), std::sort, and SolveGlassVeilAlpha when the 16x16 grid and
        // zone parameters are unchanged (~0.45ms -> ~0.005ms across 25 UI zones!).
        bool raw_hit = false;
        if (tracked) {
            const ZoneState& st = zones_[static_cast<size_t>(zone_id)];
            raw_hit = st.raw_valid && st.raw_gen == generation_ &&
                      st.raw_nx0 == nx0 && st.raw_ny0 == ny0 && st.raw_nx1 == nx1 && st.raw_ny1 == ny1 &&
                      st.raw_overlay_active == overlay_active &&
                      (!overlay_active || (ColorEqual(st.raw_overlay_veil, overlay_veil) && st.raw_overlay_vib == overlay_vib));
        }

        tc::Samples samples{};
        bool have_samples = false;
        float raw_mean = 0.5f;
        float raw_min = 0.5f;
        float raw_max = 0.5f;
        float raw_p10 = 0.5f;
        float raw_p90 = 0.5f;
        float raw_eff_lin = 0.25f;

        if (raw_hit) {
            const ZoneState& st = zones_[static_cast<size_t>(zone_id)];
            raw_mean = st.raw_mean;
            raw_min = st.raw_min;
            raw_max = st.raw_max;
            raw_p10 = st.raw_p10;
            raw_p90 = st.raw_p90;
            raw_eff_lin = st.raw_eff_lin;
        } else {
            std::array<float, kCellCount> zone_lumas{};
            std::array<float, kCellCount> zone_lins{};
            double luma_sum = 0.0;
            double lin_sum = 0.0;
            CollectZoneSamples(nx0, ny0, nx1, ny1, overlay_active, overlay_veil, overlay_vib,
                               samples, zone_lumas, zone_lins, luma_sum, lin_sum);
            if (samples.count == 0) {
                return MakeFallbackMetrics(theme_dark, eff_min, eff_max);
            }
            have_samples = true;

            raw_mean = static_cast<float>(luma_sum / static_cast<double>(samples.count));
            const float raw_mean_lin = static_cast<float>(lin_sum / static_cast<double>(samples.count));
            std::sort(zone_lumas.begin(), zone_lumas.begin() + static_cast<ptrdiff_t>(samples.count));
            std::sort(zone_lins.begin(), zone_lins.begin() + static_cast<ptrdiff_t>(samples.count));
            const size_t i10 = (samples.count > 1) ? ((samples.count - 1) * 10u) / 100u : 0u;
            const size_t i50 = (samples.count > 1) ? ((samples.count - 1) * 50u) / 100u : 0u;
            const size_t i90 = (samples.count > 1) ? ((samples.count - 1) * 90u) / 100u : 0u;
            raw_min = zone_lumas[0];
            raw_max = zone_lumas[samples.count - 1];
            raw_p10 = zone_lumas[i10];
            raw_p90 = zone_lumas[i90];
            const float raw_med_lin = zone_lins[i50];

            // Median-weighted WCAG linear relative luminance prevents a small bright flare
            // from flipping an entire dark-amber/navy chrome bar or split FilePane into
            // low-contrast black ink, while accurately reflecting saturated warm colors
            // (high sRGB luma ~0.40..0.48 but low linear luminance 0.14..0.22).
            raw_eff_lin = 0.55f * raw_med_lin + 0.45f * raw_mean_lin;

            if (tracked) {
                ZoneState& st = zones_[static_cast<size_t>(zone_id)];
                st.raw_valid = true;
                st.raw_gen = generation_;
                st.raw_nx0 = nx0;
                st.raw_ny0 = ny0;
                st.raw_nx1 = nx1;
                st.raw_ny1 = ny1;
                st.raw_overlay_active = overlay_active;
                st.raw_overlay_veil = overlay_veil;
                st.raw_overlay_vib = overlay_vib;
                st.raw_mean = raw_mean;
                st.raw_min = raw_min;
                st.raw_max = raw_max;
                st.raw_p10 = raw_p10;
                st.raw_p90 = raw_p90;
                st.raw_eff_lin = raw_eff_lin;
                st.solved_valid = false;
            }
        }

        // WCAG 2.1 linear-luminance ink crossover sits at Y ~= 0.20, and on translucent
        // glass with tight dark micro-shadow behind light ink, white text stays far more
        // legible than black text on mid-dark gray (Y <= 0.265, e.g. a light-veiled L2
        // FilePane over a dark chat/IDE window with bright text lines at RGB ~129/Y ~0.234).
        // Meanwhile white-under-dark-glass (Y >= 0.295) and bright gold/white (Y >= 0.34)
        // switch cleanly to dark ink with >= 5.3:1 contrast.
        const bool tie_dark = overlay_active ? (tc::PerceivedLuma(overlay_rgb) < 0.45f) : theme_dark;
        const float dark_lin_thr = tie_dark ? 0.265f : 0.260f;
        const float light_lin_thr = tie_dark ? 0.292f : 0.288f;
        const auto resolve_polarity = [&](float eff_lin, bool has_prev, bool prev_light) noexcept -> bool {
            return tc::ResolveHysteresisLightInk(eff_lin, has_prev, prev_light, tie_dark, dark_lin_thr, light_lin_thr);
        };

        float mean_luma = raw_mean;
        float p10_luma = raw_p10;
        float p90_luma = raw_p90;
        bool light_ink = resolve_polarity(raw_eff_lin, false, theme_dark);
        float dark_t = light_ink ? 1.0f : 0.0f;

        if (tracked) {
            ZoneState& st = zones_[static_cast<size_t>(zone_id)];
            st.raw_theme_dark = theme_dark;
            st.raw_parent_panel = parent_panel_zone;
            if (!st.initialized) {
                st.initialized = true;
                st.mean_luma = raw_mean;
                st.p10_luma = raw_p10;
                st.p90_luma = raw_p90;
                st.eff_lin = raw_eff_lin;
                st.light_ink = light_ink;
                st.dark_t = dark_t;
                st.last_tick_ms = now;
            } else {
                const uint64_t dt_u64 = (now >= st.last_tick_ms) ? (now - st.last_tick_ms) : 0u;
                if (dt_u64 > 0u) {
                    const float dt = static_cast<float>(dt_u64);
                    const float tau = dragging_ ? 240.0f : 160.0f;
                    const float alpha = (dt >= 600.0f) ? 1.0f : (1.0f - std::exp(-dt / tau));
                    st.mean_luma += (raw_mean - st.mean_luma) * alpha;
                    st.p10_luma += (raw_p10 - st.p10_luma) * alpha;
                    st.p90_luma += (raw_p90 - st.p90_luma) * alpha;
                    st.eff_lin += (raw_eff_lin - st.eff_lin) * alpha;

                    st.light_ink = resolve_polarity(st.eff_lin, true, st.light_ink);
                    const float target_dark_t = st.light_ink ? 1.0f : 0.0f;
                    const float pol_alpha = (dt >= 450.0f) ? 1.0f : (1.0f - std::exp(-dt / 85.0f));
                    st.dark_t += (target_dark_t - st.dark_t) * pol_alpha;
                    if (std::fabs(target_dark_t - st.dark_t) < 0.02f) st.dark_t = target_dark_t;
                    st.last_tick_ms = now;
                }
            }
            mean_luma = st.mean_luma;
            p10_luma = st.p10_luma;
            p90_luma = st.p90_luma;
            light_ink = st.light_ink;
            dark_t = st.dark_t;
        }

        const float spread = std::max(0.0f, p90_luma - p10_luma);
        const bool mixed = spread > 0.28f;
        if (tracked) {
            zones_[static_cast<size_t>(zone_id)].mixed = mixed;
        }

        float solved_veil = eff_min;
        bool solved_hit = false;
        if (tracked && raw_hit) {
            const ZoneState& st = zones_[static_cast<size_t>(zone_id)];
            if (st.solved_valid &&
                st.solved_light_ink == light_ink &&
                st.solved_mixed == mixed &&
                st.raw_eff_min == eff_min &&
                st.raw_eff_max == eff_max &&
                st.raw_high_op == high_op &&
                st.raw_frost_tier == frost_tier) {
                solved_veil = st.solved_veil;
                solved_hit = true;
            }
        }

        if (!solved_hit) {
            if (!have_samples) {
                std::array<float, kCellCount> zone_lumas{};
                std::array<float, kCellCount> zone_lins{};
                double luma_sum = 0.0;
                double lin_sum = 0.0;
                CollectZoneSamples(nx0, ny0, nx1, ny1, overlay_active, overlay_veil, overlay_vib,
                                   samples, zone_lumas, zone_lins, luma_sum, lin_sum);
            }
            // Solve minimum glass veil alpha guaranteeing WCAG >= 4.5:1 even on split dark+gold scenes.
            const D2D1_COLOR_F veil_c = light_ink
                ? TintGlass(D2D1::ColorF(0.078f, 0.090f, 0.122f), true)
                : TintGlass(D2D1::ColorF(0.985f, 0.992f, 1.000f), false);
            const tc::Srgb veil_rgb{veil_c.r, veil_c.g, veil_c.b};
            const uint32_t ink_argb = light_ink ? 0xF5F6F8FCu : 0xF011151Cu;
            const float target_contrast = mixed ? 5.0f : 4.6f;
            const float fallback_a = std::clamp(std::max(eff_min, 0.50f), eff_min, eff_max);
            const float solve_vib = overlay_active ? 1.0f : 1.45f;
            solved_veil = tc::SolveGlassVeilAlpha(
                samples, veil_rgb, ink_argb, solve_vib,
                eff_min, eff_max, fallback_a, target_contrast);

            // Protect narrow bright/dark hotspots (e.g. a bright gold stripe covering part of
            // a panel) by checking the zone's extreme cell against a WCAG 5.0:1 safety margin.
            // Exception: on Clear-tier L2 FilePane/FilePane2 (`ft < 0.25`) with a light-majority
            // mixed split (e.g. 65% white Edge left + 35% dark IDE right), per-column adaptive
            // ink switches dark-side columns to white ink — piling a 0.42 white veil on top of
            // the dark right side would wash it into a low-contrast mid-gray dead zone (~2.8:1).
            // Cap the light-mixed L2 veil at ~0.19 (scaling cleanly above opacity=60) so the
            // white side stays ~16:1 dark ink and the dark side stays sleek crystal ~6-7:1 white ink.
            const bool clear_light_split_pane =
                mixed && !light_ink && !overlay_active &&
                (zone_id == static_cast<int>(GlassZoneId::FilePane) ||
                 zone_id == static_cast<int>(GlassZoneId::FilePane2)) &&
                frost_tier < 0.25f;
            if (clear_light_split_pane) {
                const float split_cap = std::clamp(eff_min + 0.03f + high_op * 0.35f, eff_min, eff_max);
                solved_veil = std::min(solved_veil, split_cap);
            } else if (mixed) {
                const float worst_l = light_ink ? std::min(1.0f, raw_max * 1.06f) : std::max(0.0f, raw_min * 0.90f);
                const tc::Samples worst_sample = tc::Fill(tc::Srgb{worst_l, worst_l, worst_l});
                const float worst_veil = tc::SolveGlassVeilAlpha(
                    worst_sample, veil_rgb, ink_argb, /*vibrancy=*/1.0f,
                    eff_min, eff_max, fallback_a, 5.0f);
                solved_veil = std::max(solved_veil, worst_veil);
            }

            if (tracked) {
                ZoneState& st = zones_[static_cast<size_t>(zone_id)];
                st.raw_eff_min = eff_min;
                st.raw_eff_max = eff_max;
                st.raw_high_op = high_op;
                st.raw_frost_tier = frost_tier;
                st.solved_valid = true;
                st.solved_light_ink = light_ink;
                st.solved_mixed = mixed;
                st.solved_veil = solved_veil;
            }
        }

        float veil_alpha = solved_veil;
        if (tracked) {
            ZoneState& st = zones_[static_cast<size_t>(zone_id)];
            if (!st.veil_initialized) {
                st.veil_initialized = true;
                st.veil_alpha = solved_veil;
                st.veil_tick_ms = now;
            } else {
                const uint64_t dt_u64 = (now >= st.veil_tick_ms) ? (now - st.veil_tick_ms) : 0u;
                if (dt_u64 > 0u) {
                    const float dt = static_cast<float>(dt_u64);
                    // Ramp UP veil protection rapidly (tau ~ 70ms), relax gently (tau ~ 180ms).
                    const float tau = (solved_veil > st.veil_alpha) ? 70.0f : 180.0f;
                    const float alpha = (dt >= 500.0f) ? 1.0f : (1.0f - std::exp(-dt / tau));
                    st.veil_alpha += (solved_veil - st.veil_alpha) * alpha;
                    st.veil_tick_ms = now;
                }
            }
            veil_alpha = std::clamp(st.veil_alpha, eff_min, eff_max);
        }

        GlassBackdropZoneMetrics m{};
        m.mean_luma = std::clamp(mean_luma, 0.0f, 1.0f);
        m.p10_luma = std::clamp(p10_luma, 0.0f, 1.0f);
        m.p90_luma = std::clamp(p90_luma, 0.0f, 1.0f);
        m.spread = spread;
        m.dark_t = std::clamp(dark_t, 0.0f, 1.0f);
        m.recommended_veil_alpha = veil_alpha;
        m.light_ink = light_ink;
        m.mixed = mixed;
        m.valid = true;

        if (!tracked) {
            auto& entry = stateless_cache_[stateless_cache_next_];
            stateless_cache_next_ = (stateless_cache_next_ + 1u) % stateless_cache_.size();
            entry.valid = true;
            entry.gen = generation_;
            entry.nx0 = nx0;
            entry.ny0 = ny0;
            entry.nx1 = nx1;
            entry.ny1 = ny1;
            entry.theme_dark = theme_dark;
            entry.overlay_active = overlay_active;
            entry.overlay_veil = overlay_veil;
            entry.overlay_vib = overlay_vib;
            entry.eff_min = eff_min;
            entry.eff_max = eff_max;
            entry.high_op = high_op;
            entry.frost_tier = frost_tier;
            entry.metrics = m;
        }
        return m;
    }
    bool HasActivePanelForZone(int zone_id) const noexcept {
        return zone_id >= 0 && zone_id < 32 &&
               ((panel_zone_mask_ & (1u << static_cast<unsigned>(zone_id))) != 0u);
    }

    bool IsShellHostedChromeZone(int zone_id) const noexcept {
        if (zone_id == static_cast<int>(GlassZoneId::Shell)) return false;
        if (HasActivePanelForZone(zone_id)) return false;
        if (zone_id >= static_cast<int>(GlassZoneId::CustomBase)) return true;
        switch (static_cast<GlassZoneId>(zone_id)) {
        case GlassZoneId::TitleTabBar:
        case GlassZoneId::Toolbar:
        case GlassZoneId::FavoritesBar:
        case GlassZoneId::SidebarCard:
        case GlassZoneId::PaneHeader:
        case GlassZoneId::PaneHeader2:
        case GlassZoneId::StatusBar:
        case GlassZoneId::FloatingPill:
            return true;
        default:
            return false;
        }
    }

    GlassVeilRange DefaultVeilRangeForZone(int zone_id) const noexcept {
        switch (static_cast<GlassZoneId>(zone_id)) {
        case GlassZoneId::FilePane:
        case GlassZoneId::FilePane2:
        case GlassZoneId::SettingsPage:
            return WindowGlassL2PaneVeilRange(settings_);
        case GlassZoneId::DetailsPanel:
            return WindowGlassL1PanelVeilRange(settings_);
        case GlassZoneId::SidebarCard:
            return HasActivePanelForZone(zone_id)
                ? WindowGlassL1PanelVeilRange(settings_)
                : WindowGlassShellVeilRange(settings_);
        case GlassZoneId::FloatingPill: {
            const float ft = WindowGlassFrostTier(settings_);
            return {0.20f + 0.16f * ft, 0.50f + 0.22f * ft, 0.0f};
        }
        default:
            return WindowGlassShellVeilRange(settings_);
        }
    }

    desktop::render::text_contrast::Srgb SampleCellBilinear(float gx, float gy) const noexcept {
        namespace tc = desktop::render::text_contrast;
        const float max_i = static_cast<float>(kGridSide - 1u);
        const float fx = std::clamp(gx - 0.5f, 0.0f, max_i);
        const float fy = std::clamp(gy - 0.5f, 0.0f, max_i);
        const size_t ix0 = static_cast<size_t>(fx);
        const size_t iy0 = static_cast<size_t>(fy);
        const size_t ix1 = std::min(ix0 + 1u, kGridSide - 1u);
        const size_t iy1 = std::min(iy0 + 1u, kGridSide - 1u);
        const float tx = fx - static_cast<float>(ix0);
        const float ty = fy - static_cast<float>(iy0);
        const tc::Srgb& c00 = cells_[iy0 * kGridSide + ix0];
        const tc::Srgb& c10 = cells_[iy0 * kGridSide + ix1];
        const tc::Srgb& c01 = cells_[iy1 * kGridSide + ix0];
        const tc::Srgb& c11 = cells_[iy1 * kGridSide + ix1];
        const auto bilerp = [&](float a, float b, float c, float d) noexcept {
            const float top = a + (b - a) * tx;
            const float bot = c + (d - c) * tx;
            return tc::Unit(top + (bot - top) * ty);
        };
        return tc::Srgb{
            bilerp(c00.r, c10.r, c01.r, c11.r),
            bilerp(c00.g, c10.g, c01.g, c11.g),
            bilerp(c00.b, c10.b, c01.b, c11.b),
        };
    }

    struct ZoneState {
        bool initialized = false;
        bool veil_initialized = false;
        bool mixed = false;
        float mean_luma = 0.5f;
        float p10_luma = 0.5f;
        float p90_luma = 0.5f;
        float eff_lin = 0.25f;
        float dark_t = 0.0f;
        float veil_alpha = 0.16f;
        bool light_ink = false;
        uint64_t last_tick_ms = 0;
        uint64_t veil_tick_ms = 0;

        // Per-generation raw grid & WCAG solver cache
        bool raw_valid = false;
        uint64_t raw_gen = 0;
        float raw_nx0 = 0.0f, raw_ny0 = 0.0f, raw_nx1 = 0.0f, raw_ny1 = 0.0f;
        bool raw_theme_dark = false;
        int raw_parent_panel = -1;
        bool raw_overlay_active = false;
        D2D1_COLOR_F raw_overlay_veil{0.0f, 0.0f, 0.0f, 0.0f};
        float raw_overlay_vib = 1.0f;
        float raw_eff_min = 0.0f, raw_eff_max = 0.0f;
        float raw_high_op = 0.0f;
        float raw_frost_tier = 0.0f;
        float raw_mean = 0.5f;
        float raw_min = 0.5f;
        float raw_max = 0.5f;
        float raw_p10 = 0.5f;
        float raw_p90 = 0.5f;
        float raw_eff_lin = 0.25f;

        bool solved_valid = false;
        bool solved_light_ink = false;
        bool solved_mixed = false;
        float solved_veil = 0.16f;
    };

    struct StatelessCacheEntry {
        bool valid = false;
        uint64_t gen = 0;
        float nx0 = 0.0f, ny0 = 0.0f, nx1 = 0.0f, ny1 = 0.0f;
        bool theme_dark = false;
        bool overlay_active = false;
        D2D1_COLOR_F overlay_veil{0.0f, 0.0f, 0.0f, 0.0f};
        float overlay_vib = 1.0f;
        float eff_min = 0.0f, eff_max = 0.0f;
        float high_op = 0.0f;
        float frost_tier = 0.0f;
        GlassBackdropZoneMetrics metrics{};
    };

    struct PanelVeilState {
        D2D1_COLOR_F tint{0.0f, 0.0f, 0.0f, 0.0f};
        float vibrancy = 1.0f;
        bool active = false;
    };

    static GlassBackdropZoneMetrics MakeFallbackMetrics(bool theme_dark, float eff_min, float eff_max) noexcept {
        GlassBackdropZoneMetrics m{};
        m.mean_luma = theme_dark ? 0.14f : 0.88f;
        m.p10_luma = m.mean_luma;
        m.p90_luma = m.mean_luma;
        m.spread = 0.0f;
        m.dark_t = theme_dark ? 1.0f : 0.0f;
        // Coherent airy fallback veil synchronized with MainLiveGlass WUC tint & preset bounds.
        const float target_fallback = eff_min + (eff_max - eff_min) * (theme_dark ? 0.35f : 0.42f);
        m.recommended_veil_alpha = std::clamp(target_fallback, eff_min, eff_max);
        m.light_ink = theme_dark;
        m.mixed = false;
        m.valid = false;
        return m;
    }

    std::array<desktop::render::text_contrast::Srgb, kCellCount> cells_{};
    std::array<float, kCellCount> lumas_{};
    std::array<float, kCellCount> cell_lins_{};
    std::array<ZoneState, kMaxTrackedZones> zones_{};
    std::array<StatelessCacheEntry, 16> stateless_cache_{};
    size_t stateless_cache_next_ = 0;
    std::array<PanelVeilState, kMaxPanelVeils> panel_veils_{};
    WindowGlassSettings settings_{};
    D2D1_COLOR_F shell_veil_{0.0f, 0.0f, 0.0f, 0.0f};
    float shell_vibrancy_ = 1.0f;
    bool shell_veil_active_ = false;
    uint32_t panel_zone_mask_ = 0u;
    uint64_t frame_tick_ms_ = 0;
    uint64_t generation_ = 0;
    int opacity_percent_ = 60;
    bool dragging_ = false;
    bool valid_ = false;
};

// Draws a single translucent Liquid Glass card/panel in client physical-pixel space
// (used for the WUC HostBackdrop fallback path and for late-painted floating overlays
// such as SidebarPeek, FloatingTaskPill, and SelectionChip).
inline void DrawGlassOverlayCard(ID2D1DeviceContext* dc,
                                 const D2D1_RECT_F& rect_px,
                                 float radius_dip,
                                 float scale,
                                 const GlassBackdropZoneMetrics& metrics,
                                 bool elevated = true,
                                 bool draw_rim = true) noexcept {
    if (!dc || rect_px.right <= rect_px.left + 2.0f || rect_px.bottom <= rect_px.top + 2.0f) return;
    const float s = std::max(0.5f, scale);
    const float w = rect_px.right - rect_px.left;
    const float h = rect_px.bottom - rect_px.top;
    const float rad = std::min({std::max(0.0f, radius_dip * s), w * 0.5f, h * 0.5f});

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;

    // 1. Soft exterior drop shadow for elevated L1/L3 floating cards.
    if (elevated) {
        const float shadow_base = metrics.light_ink ? 0.16f : 0.09f;
        for (int pass = 2; pass >= 0; --pass) {
            const float expand = (1.5f + static_cast<float>(pass) * 2.5f) * s;
            const float dy = (1.5f + static_cast<float>(pass) * 1.5f) * s;
            const float a = shadow_base * (pass == 0 ? 0.65f : (pass == 1 ? 0.35f : 0.16f));
            if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, a), &brush)) && brush) {
                const D2D1_ROUNDED_RECT sr = D2D1::RoundedRect(
                    D2D1::RectF(rect_px.left - expand, rect_px.top - expand * 0.4f + dy,
                                rect_px.right + expand, rect_px.bottom + expand + dy),
                    rad + expand * 0.6f, rad + expand * 0.6f);
                dc->FillRoundedRectangle(sr, brush.Get());
            }
            brush.Reset();
        }
    }

    // 2. Adaptive glass veil body fill coupled to zone polarity.
    const D2D1_COLOR_F veil = metrics.VeilTintColor();
    if (SUCCEEDED(dc->CreateSolidColorBrush(veil, &brush)) && brush) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(rect_px, rad, rad), brush.Get());
    }
    brush.Reset();

    // Subtle interior luminosity lift on light glass only (never wash out dark glass).
    if (!metrics.light_ink && metrics.dark_t < 0.5f) {
        const float lift_a = 0.030f * (1.0f - metrics.dark_t);
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, lift_a), &brush)) && brush) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(rect_px, rad, rad), brush.Get());
        }
        brush.Reset();
    }

    if (!draw_rim) return;

    // 3. Outer subtle dark separation hairline (dark: 0.26 / light: 0.08, WacOS/Tahoe spec).
    const float dark_line_a = elevated ? (metrics.light_ink ? 0.26f : 0.08f)
                                       : (metrics.light_ink ? 0.20f : 0.07f);
    if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, dark_line_a), &brush)) && brush) {
        const float inset = 0.5f * s;
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
            D2D1::RectF(rect_px.left + inset, rect_px.top + inset, rect_px.right - inset, rect_px.bottom - inset),
            std::max(0.0f, rad - inset), std::max(0.0f, rad - inset));
        dc->DrawRoundedRectangle(rr, brush.Get(), 1.0f * s);
    }
    brush.Reset();

    // 4. Directional diagonal Fresnel specular rim (gleaming top-left key & bottom-right bounce).
    const float key_a = elevated ? (metrics.light_ink ? 0.44f : 0.72f)
                                 : (metrics.light_ink ? 0.28f : 0.48f);
    const float mid_a = elevated ? (metrics.light_ink ? 0.09f : 0.18f)
                                 : (metrics.light_ink ? 0.06f : 0.12f);
    const float fill_a = elevated ? (metrics.light_ink ? 0.24f : 0.38f)
                                  : (metrics.light_ink ? 0.14f : 0.22f);
    const D2D1_GRADIENT_STOP stops[4] = {
        {0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, key_a)},
        {0.35f, D2D1::ColorF(1.0f, 1.0f, 1.0f, mid_a)},
        {0.68f, D2D1::ColorF(1.0f, 1.0f, 1.0f, mid_a * 0.7f)},
        {1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, fill_a)},
    };
    Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> sc;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> rim_brush;
    if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 4, &sc)) && sc &&
        SUCCEEDED(dc->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(
                D2D1::Point2F(rect_px.left, rect_px.top),
                D2D1::Point2F(rect_px.right, rect_px.bottom)),
            sc.Get(), &rim_brush)) && rim_brush) {
        const float inset = 1.25f * s;
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
            D2D1::RectF(rect_px.left + inset, rect_px.top + inset, rect_px.right - inset, rect_px.bottom - inset),
            std::max(0.0f, rad - inset), std::max(0.0f, rad - inset));
        dc->DrawRoundedRectangle(rr, rim_brush.Get(), 1.0f * s);
    }
}

// Renders L0 fallback shell glaze + all L1/L2 panels when running over the WUC
// HostBackdrop fallback path (MainLiveGlass). Keeps visual hierarchy identical
// to the native shader path so fallback mode never looks flat or unreadable.
inline void DrawGlassFallbackPanels(ID2D1DeviceContext* dc,
                                    const D2D1_RECT_F& window_rect_px,
                                    std::span<const GlassPanelSpec> panels,
                                    float scale,
                                    bool theme_dark,
                                    int opacity_percent,
                                    WindowGlassLumaGrid& luma_grid,
                                    const WindowGlassSettings* settings = nullptr) noexcept {
    if (!dc || window_rect_px.right <= window_rect_px.left || window_rect_px.bottom <= window_rect_px.top) return;
    if (settings) {
        luma_grid.SetGlassSettings(*settings);
    }
    luma_grid.SetOpacityPercent(opacity_percent);
    const WindowGlassSettings& eff_settings = luma_grid.GlassSettings();
    const float s = std::max(0.5f, scale);
    const D2D1_SIZE_F win_dip = GlassSizePxToDip(window_rect_px, s);

    luma_grid.ClearPanelZones();
    for (const auto& panel : panels) {
        if (panel.rect_dip.right > panel.rect_dip.left && panel.rect_dip.bottom > panel.rect_dip.top) {
            luma_grid.MarkPanelZone(panel.zone_id);
        }
    }

    // Subtle L0 shell cohesion over WUC HostBackdrop (MainLiveGlass already supplies blur+sat+base tint).
    const auto shell_r = WindowGlassShellVeilRange(eff_settings);
    const auto shell_m = luma_grid.SampleZone(
        D2D1::RectF(0.0f, 0.0f, win_dip.width, win_dip.height),
        win_dip, theme_dark, GlassZoneId::Shell, shell_r.min_veil, shell_r.max_veil);
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> shell_br;
    auto shell_tint = shell_m.VeilTintColor();
    shell_tint.a *= 0.32f; // MainLiveGlass already supplies base WUC tint; keep fallback ultra-airy.
    if (shell_tint.a > 0.008f && SUCCEEDED(dc->CreateSolidColorBrush(shell_tint, &shell_br)) && shell_br) {
        dc->FillRectangle(window_rect_px, shell_br.Get());
    }

    // L1 & L2 floating/crystal panels.
    for (const auto& panel : panels) {
        if (panel.rect_dip.right <= panel.rect_dip.left || panel.rect_dip.bottom <= panel.rect_dip.top) continue;
        const auto resolved = ResolveGlassPanelSpec(panel, eff_settings);
        const auto m = luma_grid.SampleZone(
            resolved.rect_dip, win_dip, theme_dark, resolved.zone_id,
            resolved.min_veil_alpha, resolved.max_veil_alpha);
        luma_grid.SetPanelVeil(resolved.zone_id, m.VeilTintColor(), 1.0f);
        const D2D1_RECT_F px = D2D1::RectF(
            window_rect_px.left + resolved.rect_dip.left * s,
            window_rect_px.top + resolved.rect_dip.top * s,
            window_rect_px.left + resolved.rect_dip.right * s,
            window_rect_px.top + resolved.rect_dip.bottom * s);
        DrawGlassOverlayCard(dc, px, resolved.radius_dip, s, m, resolved.elevated, resolved.draw_rim);
    }
}

} // namespace pulse::ui
