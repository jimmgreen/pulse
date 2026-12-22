#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1_1.h>
#include <wrl/client.h>

#include "../../extensions/desktop/host/render/text_contrast.h"
#include "window_glass_settings.h"
#include "window_glass_sample_geometry.h"
#include "window_glass_tint.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>

namespace pulse::ui {

enum class GlassZoneId : int {
    Shell = 0, TitleTabBar = 1, Toolbar = 2, FavoritesBar = 3, SidebarCard = 4,
    PaneHeader = 5, FilePane = 6, DetailsPanel = 7, StatusBar = 8, SettingsPage = 9,
    FloatingPill = 10, PaneHeader2 = 11, FilePane2 = 12, CustomBase = 16,
    StatusActions = CustomBase + 13, // Left group sampled by MainRenderer::DrawStatusBar.
};

inline D2D1_COLOR_F VeilBlend(float bg, float a, D2D1_COLOR_F v) noexcept {
    return {std::clamp(bg * (1.f - a) + v.r * a, 0.f, 1.f), std::clamp(bg * (1.f - a) + v.g * a, 0.f, 1.f),
            std::clamp(bg * (1.f - a) + v.b * a, 0.f, 1.f), 1.f};
}
struct GlassBackdropZoneMetrics {
    float mean_luma = 0.5f, p10_luma = 0.5f, p90_luma = 0.5f, spread = 0.0f, dark_t = 0.0f, recommended_veil_alpha = 0.36f;
    bool light_ink = false, mixed = false, valid = false, clear_status_actions = false;
    D2D1_COLOR_F VeilTintColor() const noexcept {
        return TintGlassBlend({0.985f, 0.992f, 1.f, 1.f}, {0.078f, 0.090f, 0.122f, 1.f}, dark_t, std::clamp(recommended_veil_alpha, 0.f, 1.f));
    }
    D2D1_COLOR_F EffectiveTextBackdrop() const noexcept {
        return VeilBlend(std::clamp(mean_luma, 0.f, 1.f), std::clamp(recommended_veil_alpha, 0.f, 1.f), VeilTintColor());
    }
};
using WindowGlassMetrics = GlassBackdropZoneMetrics;

// Symmetric WCAG 2.1 linear-luminance hysteresis band centered at the equal-contrast
// crossover Y* = sqrt(1.05 * 0.05269) - 0.05 = 0.1852 (sRGB [0.443, 0.490]).
inline constexpr float kGlassPolarityDarkThreshold = 0.165f;
inline constexpr float kGlassPolarityLightThreshold = 0.205f;

struct ExternalLumaResult {
    bool any_changed = false;
    bool polarity_flipped = false;
};

struct GlassVeilRange { float min_veil = 0.08f, max_veil = 0.26f, extra_blur_dip = 0.0f; };

namespace detail {
inline int GlassPresetSlot(int preset) noexcept {
    return preset == 1 ? 1 : preset == 3 ? 2 : preset == 2 ? 3 : 0; // 0=Clear(5), 1=Bal(1), 2=Frost(3), 3=Prism(2)
}
inline GlassVeilRange GlassLayerVeilRange(int layer, const WindowGlassSettings& settings) noexcept {
    auto s = settings; s.Normalize();
    static constexpr GlassVeilRange kPreset[3][4] = {
        {{0.08f, 0.26f, 0.0f}, {0.18f, 0.38f, 0.0f},  {0.28f, 0.50f, 0.0f},  {0.06f, 0.24f, 0.0f}},
        {{0.16f, 0.44f, 0.0f}, {0.28f, 0.58f, 11.9f}, {0.38f, 0.70f, 12.3f}, {0.14f, 0.40f, 0.0f}},
        {{0.16f, 0.42f, 0.0f}, {0.32f, 0.60f, 13.9f}, {0.46f, 0.74f, 15.1f}, {0.14f, 0.40f, 0.0f}},
    };
    if (!s.custom) return kPreset[layer][GlassPresetSlot(s.preset)];
    static constexpr float kCustom[3][5] = {
        {0.07f, 0.22f, 0.24f, 0.28f, 0.0f}, {0.14f, 0.26f, 0.42f, 0.30f, 5.4f}, {0.14f, 0.34f, 0.40f, 0.36f, 8.0f}};
    const float f = std::clamp(s.frost / 100.0f, 0.0f, 1.0f);
    const float ef = (s.frost <= 4) ? 0.0f : static_cast<float>(s.frost - 4) / 96.0f;
    const auto& c = kCustom[layer];
    return {c[0] + c[1] * f, c[2] + c[3] * f, c[4] * ef};
}
inline desktop::render::text_contrast::Srgb UnpremulPbgraPixel(uint32_t px) noexcept {
    namespace tc = desktop::render::text_contrast;
    const float b = (px & 255u) / 255.0f;
    const float g = ((px >> 8) & 255u) / 255.0f;
    const float r = ((px >> 16) & 255u) / 255.0f;
    const float a = ((px >> 24) & 255u) / 255.0f;
    if (a > 0.01f && a < 0.999f) {
        return {tc::Unit(r / a), tc::Unit(g / a), tc::Unit(b / a)};
    }
    return {r, g, b};
}
inline GlassBackdropZoneMetrics SolvePopupBandFromSamples(
    const desktop::render::text_contrast::Samples& samples,
    std::array<float, desktop::render::text_contrast::kMaxSamples>& lumas,
    std::array<float, desktop::render::text_contrast::kMaxSamples>& lins,
    size_t n, double lsum, double ysum, float min_l, float max_l,
    bool dark_mode, bool use_prev, bool prev_light,
    const WindowGlassSettings& settings) noexcept {
    namespace tc = desktop::render::text_contrast;
    WindowGlassSettings eff = settings;
    eff.Normalize();
    const auto r = GlassLayerVeilRange(1, eff);
    const float op = std::clamp(eff.opacity, 0, 100) / 100.0f;
    const bool clear = !eff.custom && (eff.preset == 5 || eff.preset == 2);
    const float hop = (op > 0.60f) ? ((op - 0.60f) / 0.40f) : 0.0f;
    const float os = (op <= 0.60f) ? (0.40f + 0.60f * (op / 0.60f)) : (1.0f + (clear ? 0.50f : 0.36f) * hop);
    const float lm_lo = clear ? 0.45f : 0.68f;
    const float lm = (op < 0.60f) ? (lm_lo + (1.0f - lm_lo) * (op / 0.60f)) : 1.0f;
    const float eff_max = clear ? std::clamp(r.max_veil * (op < 0.60f ? lm : (1.f + 0.25f * hop)), 0.08f, 0.56f)
                                : std::clamp(r.max_veil * lm + hop * 0.38f, 0.08f, 0.88f);
    const float eff_min = std::clamp(r.min_veil * os + (clear ? 0.f : hop * 0.30f), 0.03f, eff_max);
    if (n == 0) {
        const float l = dark_mode ? 0.14f : 0.88f;
        return {l, l, l, 0.f, dark_mode ? 1.f : 0.f,
                std::clamp(eff_min + (eff_max - eff_min) * (dark_mode ? 0.35f : 0.42f), eff_min, eff_max),
                dark_mode, false, false};
    }
    const ptrdiff_t pn = ptrdiff_t(n);
    auto kth = [&](auto& arr, ptrdiff_t lo_i, int pct) {
        const ptrdiff_t k = (pn > 1) ? ((pn - 1) * pct) / 100 : 0;
        std::nth_element(arr.begin() + lo_i, arr.begin() + k, arr.begin() + pn);
        return std::pair{k, arr[size_t(k)]};
    };
    const auto [i10, p10] = kth(lumas, 0, 10);
    const auto [i90, p90] = kth(lumas, i10, 90); (void)i90;
    const auto [i50, med] = kth(lins, 0, 50); (void)i50;
    const float mean_l = float(lsum / double(n));
    const float eff_lin = 0.55f * med + 0.45f * float(ysum / double(n));
    const float spread = std::max(0.0f, p90 - p10);
    const bool mixed = spread > 0.28f;
    const bool light_ink = tc::ResolveHysteresisLightInk(
        eff_lin, use_prev, prev_light, dark_mode,
        kGlassPolarityDarkThreshold, kGlassPolarityLightThreshold);
    const float pol_min = (clear && light_ink) ? std::clamp(eff_min * 1.45f, eff_min, eff_max) : eff_min;
    const D2D1_COLOR_F vc = TintGlass(
        light_ink ? D2D1_COLOR_F{0.078f, 0.090f, 0.122f, 1.f} : D2D1_COLOR_F{0.985f, 0.992f, 1.f, 1.f},
        light_ink);
    const tc::Srgb vrgb{vc.r, vc.g, vc.b};
    const uint32_t ink = light_ink ? 0xF5F6F8FCu : 0xF011151Cu;
    const float fb = std::clamp(std::max(pol_min, 0.50f), pol_min, eff_max);
    float solved = tc::SolveGlassVeilAlpha(samples, vrgb, ink, 1.45f, pol_min, eff_max, fb, mixed ? 5.0f : 4.6f);
    if (mixed) {
        const float wl = light_ink ? std::min(1.0f, max_l * 1.06f) : std::max(0.0f, min_l * 0.90f);
        solved = std::max(solved, tc::SolveGlassVeilAlpha(tc::Fill({wl, wl, wl}), vrgb, ink, 1.0f, pol_min, eff_max, fb, 5.0f));
    }
    return {std::clamp(mean_l, 0.f, 1.f), std::clamp(p10, 0.f, 1.f), std::clamp(p90, 0.f, 1.f),
            spread, light_ink ? 1.0f : 0.0f, std::clamp(solved, pol_min, eff_max),
            light_ink, mixed, true};
}
} // namespace detail

// Computes an 8x8 (64-bit) binary light_ink polarity mask across a side x side PBGRA grid
// using symmetric WCAG linear-luminance hysteresis. Covers 100% of window sub-regions in O(side^2).
namespace detail {
template<class Luminance>
inline uint64_t CoarsePolarityMask(int side, float lo, float hi, uint64_t prev_mask,
                                   bool has_prev, bool fallback_light, Luminance luminance) noexcept {
    namespace tc = desktop::render::text_contrast;
    uint64_t mask = 0u;
    for (int by = 0; by < 8; ++by) {
        const int y0 = (by * side) / 8;
        const int y1 = std::min(side, std::max(y0 + 1, ((by + 1) * side) / 8));
        for (int bx = 0; bx < 8; ++bx) {
            const int x0 = (bx * side) / 8;
            const int x1 = std::min(side, std::max(x0 + 1, ((bx + 1) * side) / 8));
            double ysum = 0.0;
            int n = 0;
            for (int y = y0; y < y1; ++y) {
                for (int x = x0; x < x1; ++x) {
                    ysum += luminance(size_t(y) * size_t(side) + size_t(x));
                    ++n;
                }
            }
            const float mean_lin = n > 0 ? float(ysum / double(n)) : (fallback_light ? 0.05f : 0.70f);
            const unsigned bit_idx = unsigned(by * 8 + bx);
            const bool prev_bit = ((prev_mask >> bit_idx) & 1ULL) != 0u;
            if (tc::ResolveHysteresisLightInk(mean_lin, has_prev, prev_bit, fallback_light, lo, hi)) {
                mask |= (1ULL << bit_idx);
            }
        }
    }
    return mask;
}
} // namespace detail

inline uint64_t ComputeCoarsePolarityMask(
    const uint32_t* pbgra, int side,
    float lo = kGlassPolarityDarkThreshold,
    float hi = kGlassPolarityLightThreshold,
    uint64_t prev_mask = 0u,
    bool has_prev = false,
    bool fallback_light = false) noexcept {
    if (!pbgra || side <= 0) return has_prev ? prev_mask : (fallback_light ? ~0ULL : 0ULL);
    return detail::CoarsePolarityMask(side, lo, hi, prev_mask, has_prev, fallback_light,
        [pbgra](size_t i) { return desktop::render::text_contrast::RelativeLuminance(detail::UnpremulPbgraPixel(pbgra[i])); });
}

// Solves 16 vertical WCAG GlassBackdropZoneMetrics bands directly from a side x side PBGRA
// popup backdrop sample (e.g. 16x16 or 32x32). When prev_light_mask is non-null, applies per-band
// hysteresis (when has_prev_mask is true) and writes the updated 16-bit polarity mask back.
inline void ComputePopupBandMetrics(
    const uint32_t* pbgra, int side, bool dark_mode,
    const WindowGlassSettings& settings,
    GlassBackdropZoneMetrics out_bands[16],
    uint16_t* prev_light_mask = nullptr,
    bool has_prev_mask = true) noexcept {
    namespace tc = desktop::render::text_contrast;
    if (!out_bands) return;
    if (!pbgra || side <= 0) {
        tc::Samples empty{};
        std::array<float, tc::kMaxSamples> lumas{}, lins{};
        const auto fb = detail::SolvePopupBandFromSamples(
            empty, lumas, lins, 0u, 0.0, 0.0, 0.5f, 0.5f, dark_mode, false, dark_mode, settings);
        uint16_t mask = 0u;
        for (int b = 0; b < 16; ++b) {
            out_bands[b] = fb;
            if (fb.light_ink) mask |= uint16_t(1u << b);
        }
        if (prev_light_mask) *prev_light_mask = mask;
        return;
    }
    const bool use_prev = (prev_light_mask != nullptr) && has_prev_mask;
    const uint16_t prev_mask = prev_light_mask ? *prev_light_mask : 0u;
    uint16_t next_mask = 0u;
    for (int b = 0; b < 16; ++b) {
        const int y0 = std::min(side - 1, (b * side) / 16);
        const int y1 = std::clamp(((b + 1) * side) / 16, y0 + 1, side);
        const int rows = y1 - y0;
        const int x_step = std::max(1, (rows * side + int(tc::kMaxSamples) - 1) / int(tc::kMaxSamples));
        tc::Samples samples{};
        std::array<float, tc::kMaxSamples> lumas{}, lins{};
        double lsum = 0.0, ysum = 0.0;
        float min_l = 1.0f, max_l = 0.0f;
        for (int y = y0; y < y1; ++y) {
            const uint32_t* row = pbgra + size_t(y) * size_t(side);
            for (int x = 0; x < side && samples.count < tc::kMaxSamples; x += x_step) {
                const tc::Srgb c = detail::UnpremulPbgraPixel(row[x]);
                const float l = tc::PerceivedLuma(c);
                const float lin = tc::RelativeLuminance(c);
                samples.colors[samples.count] = c;
                lumas[samples.count] = l;
                lins[samples.count] = lin;
                min_l = std::min(min_l, l);
                max_l = std::max(max_l, l);
                lsum += l;
                ysum += lin;
                ++samples.count;
            }
        }
        const bool prev_bit = ((prev_mask >> b) & 1u) != 0u;
        out_bands[b] = detail::SolvePopupBandFromSamples(
            samples, lumas, lins, samples.count, lsum, ysum, min_l, max_l,
            dark_mode, use_prev, prev_bit, settings);
        if (out_bands[b].light_ink) next_mask |= uint16_t(1u << b);
    }
    if (prev_light_mask) *prev_light_mask = next_mask;
}

inline float WindowGlassFrostTier(const WindowGlassSettings& settings) noexcept {
    auto s = settings; s.Normalize();
    static constexpr float kTiers[4] = {0.0f, 0.45f, 0.90f, 0.0f};
    return s.custom ? std::clamp(s.frost / 100.0f, 0.0f, 1.0f) : kTiers[detail::GlassPresetSlot(s.preset)];
}
inline GlassVeilRange WindowGlassShellVeilRange(const WindowGlassSettings& s) noexcept { return detail::GlassLayerVeilRange(0, s); }
inline GlassVeilRange WindowGlassL1PanelVeilRange(const WindowGlassSettings& s) noexcept { return detail::GlassLayerVeilRange(1, s); }
inline GlassVeilRange WindowGlassL2PaneVeilRange(const WindowGlassSettings& s) noexcept { return detail::GlassLayerVeilRange(2, s); }

struct GlassPanelSpec {
    D2D1_RECT_F rect_dip{};
    float radius_dip = 12.f, extra_blur_dip = -1.f, min_veil_alpha = -1.f, max_veil_alpha = -1.f, bezel_scale = 1.f;
    bool elevated = true; int zone_id = -1; bool draw_rim = true;
    bool operator==(const GlassPanelSpec& o) const noexcept {
        return rect_dip.left == o.rect_dip.left && rect_dip.top == o.rect_dip.top && rect_dip.right == o.rect_dip.right &&
               rect_dip.bottom == o.rect_dip.bottom && radius_dip == o.radius_dip && extra_blur_dip == o.extra_blur_dip &&
               min_veil_alpha == o.min_veil_alpha && max_veil_alpha == o.max_veil_alpha && bezel_scale == o.bezel_scale &&
               elevated == o.elevated && zone_id == o.zone_id && draw_rim == o.draw_rim;
    }
};

inline GlassPanelSpec ResolveGlassPanelSpec(GlassPanelSpec out, const WindowGlassSettings& settings) noexcept {
    const auto r = detail::GlassLayerVeilRange((out.bezel_scale <= 0.01f || !out.elevated) ? 2 : 1, settings);
    if (out.min_veil_alpha < 0.f) out.min_veil_alpha = r.min_veil;
    if (out.max_veil_alpha < 0.f) out.max_veil_alpha = r.max_veil;
    if (out.extra_blur_dip < 0.f) out.extra_blur_dip = r.extra_blur_dip;
    return out;
}
inline D2D1_RECT_F GlassRectPxToDip(const D2D1_RECT_F& r, float s) noexcept { const float i = 1.f / std::max(0.5f, s); return {r.left * i, r.top * i, r.right * i, r.bottom * i}; }
inline D2D1_SIZE_F GlassSizePxToDip(const D2D1_RECT_F& r, float s) noexcept { const float i = 1.f / std::max(0.5f, s); return {std::max(0.f, (r.right - r.left) * i), std::max(0.f, (r.bottom - r.top) * i)}; }
inline GlassPanelSpec MakeL1FloatingGlassPanelPx(const D2D1_RECT_F& r, float s, GlassZoneId z, float rad = 14.f, float lo = -1.f, float hi = -1.f, float eb = -1.f, float bs = 0.80f) noexcept {
    return {GlassRectPxToDip(r, s), rad, eb, lo, hi, bs, true, int(z), true};
}
inline GlassPanelSpec MakeL2FrostedPanePanelPx(const D2D1_RECT_F& r, float s, GlassZoneId z = GlassZoneId::FilePane, float rad = 12.f, float lo = -1.f, float hi = -1.f, float eb = -1.f) noexcept {
    return {GlassRectPxToDip(r, s), rad, eb, lo, hi, 0.f, false, int(z), true};
}

class GlassBrushCache {
public:
    enum RimSlot : size_t {
        CardLightFlat = 0, CardLightElev = 1, CardDarkFlat = 2, CardDarkElev = 3,
        CapsuleLightFlat = 4, CapsuleLightElev = 5, CapsuleDarkFlat = 6, CapsuleDarkElev = 7, kRimSlotCount = 8
    };
    void Reset() noexcept { dc_ = nullptr; solid_.Reset(); for (auto& g : rims_) g.Reset(); }
    ID2D1SolidColorBrush* Solid(ID2D1DeviceContext* dc, const D2D1_COLOR_F& color) noexcept {
        if (!Bind(dc)) return nullptr;
        if (!solid_ && FAILED(dc->CreateSolidColorBrush(color, &solid_))) return nullptr;
        solid_->SetColor(color);
        return solid_.Get();
    }
    ID2D1LinearGradientBrush* Rim(ID2D1DeviceContext* dc, RimSlot slot, const D2D1_RECT_F& b,
                                  float key_a, float mid_a, float mid2_a, float fill_a, float s1 = 0.35f, float s2 = 0.68f) noexcept {
        if (!Bind(dc)) return nullptr;
        auto& br = rims_[static_cast<size_t>(slot)];
        if (!br) {
            const D2D1_GRADIENT_STOP stops[4] = {{0, {1, 1, 1, key_a}}, {s1, {1, 1, 1, mid_a}}, {s2, {1, 1, 1, mid2_a}}, {1, {1, 1, 1, fill_a}}};
            Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> sc;
            if (FAILED(dc->CreateGradientStopCollection(stops, 4, &sc)) ||
                FAILED(dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({b.left, b.top}, {b.right, b.bottom}), sc.Get(), &br)))
                return nullptr;
        } else {
            br->SetStartPoint({b.left, b.top}); br->SetEndPoint({b.right, b.bottom});
        }
        return br.Get();
    }
private:
    bool Bind(ID2D1DeviceContext* dc) noexcept { if (!dc) return false; if (dc_ != dc) { Reset(); dc_ = dc; } return true; }
    ID2D1DeviceContext* dc_ = nullptr;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> solid_;
    std::array<Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush>, kRimSlotCount> rims_{};
};

namespace detail { inline thread_local GlassBrushCache* active_glass_brush_cache = nullptr; }

struct ScopedGlassBrushCache {
    GlassBrushCache* prev = nullptr;
    explicit ScopedGlassBrushCache(GlassBrushCache* c) noexcept : prev(detail::active_glass_brush_cache) { detail::active_glass_brush_cache = c; }
    ~ScopedGlassBrushCache() noexcept { detail::active_glass_brush_cache = prev; }
    ScopedGlassBrushCache(const ScopedGlassBrushCache&) = delete;
    ScopedGlassBrushCache& operator=(const ScopedGlassBrushCache&) = delete;
};
inline GlassBrushCache* ActiveGlassBrushCache(GlassBrushCache* c = nullptr) noexcept { return c ? c : detail::active_glass_brush_cache; }

class WindowGlassLumaGrid {
public:
    static constexpr size_t kGridSide = detail::kGlassSampleSide;
    static constexpr size_t kGridPixels = kGridSide * kGridSide;
    static constexpr size_t kCellCount = kGridPixels;
    static constexpr size_t kMaxTrackedZones = 256;
    static constexpr size_t kMaxPanelVeils = 16;

    void BeginFrame(uint64_t now_ms, int op = 60, bool drag = false) noexcept {
        ++frame_seq_; frame_tick_ms_ = now_ms ? now_ms : GetTickCount64(); SetOpacityPercent(op); dragging_ = drag; ClearShellVeil();
    }
    void BeginFrame(uint64_t now_ms, const WindowGlassSettings& s, bool drag = false) noexcept {
        ++frame_seq_; frame_tick_ms_ = now_ms ? now_ms : GetTickCount64(); SetGlassSettings(s); dragging_ = drag; ClearShellVeil();
    }
    void SetGlassSettings(const WindowGlassSettings& s) noexcept {
        settings_ = s; settings_.Normalize(); opacity_percent_ = std::clamp(settings_.opacity, 0, 100); sig_cache_valid_ = false;
    }
    const WindowGlassSettings& GlassSettings() const noexcept { return settings_; }
    void ClearPanelZones() noexcept { panel_zone_mask_ = 0u; panel_veils_.fill({}); sig_cache_valid_ = false; }
    void MarkPanelZone(int z) noexcept { if (z >= 0 && z < 32) { panel_zone_mask_ |= (1u << unsigned(z)); sig_cache_valid_ = false; } }
    void SetPanelVeil(int z, D2D1_COLOR_F t, float vib = 1.68f) noexcept {
        if (z >= 0 && size_t(z) < kMaxPanelVeils) { panel_veils_[size_t(z)] = {{t.r, t.g, t.b, t.a}, SafeVib(vib), t.a > 0.001f}; sig_cache_valid_ = false; }
    }
    void SetShellVeil(D2D1_COLOR_F t, float vib = 1.82f) noexcept { shell_veil_ = {{t.r, t.g, t.b, t.a}, SafeVib(vib), t.a > 0.001f}; sig_cache_valid_ = false; }
    void ClearShellVeil() noexcept { shell_veil_ = {}; theme_surfaces_ = false; ClearPanelZones(); }
    void UseThemeSurfacesForFrame() noexcept { theme_surfaces_ = true; }
    void SetOpacityPercent(int op) noexcept { opacity_percent_ = std::clamp(op, 0, 100); settings_.opacity = opacity_percent_; sig_cache_valid_ = false; }
    void SetDragging(bool d) noexcept { if (dragging_ != d) { dragging_ = d; sig_cache_valid_ = false; } }
    bool Dragging() const noexcept { return dragging_; }
    void Invalidate() noexcept { valid_ = false; ClearShellVeil(); }
    void Reset() noexcept {
        valid_ = false; generation_ = 0; cells_.fill({}); lumas_.fill(0.5f); cell_lins_.fill(0.214f);
        zones_.fill({}); has_external_coarse_mask_ = false; last_external_coarse_mask_ = 0u; ClearShellVeil();
    }
    bool Valid() const noexcept { return valid_; }
    uint64_t Generation() const noexcept { return generation_; }
    int OpacityPercent() const noexcept { return opacity_percent_; }
    uint64_t CoarsePolarityMask(uint64_t previous, bool has_previous) const noexcept {
        return detail::CoarsePolarityMask(int(kGridSide), kGlassPolarityDarkThreshold, kGlassPolarityLightThreshold,
            previous, has_previous, false, [this](size_t i) { return cell_lins_[i]; });
    }

    bool HasUnconvergedPolarity() const noexcept {
        if (!valid_) return false;
        for (size_t i = 0; i < kMaxTrackedZones; ++i) {
            const auto& st = zones_[i];
            if (!st.initialized || st.last_frame + 1u < frame_seq_) continue;
            if (std::fabs((st.light_ink ? 1.0f : 0.0f) - st.dark_t) > 0.02f) return true;
            if (st.raw_valid) {
                if (st.rk.gen != generation_) {
                    const Overlay ov = ResolveZoneOverlay(int(i), st.raw_parent);
                    RawStats cur{};
                    if (ComputeZoneStats(st.rk.nx0, st.rk.ny0, st.rk.nx1, st.rk.ny1, ov, nullptr, cur) &&
                        ResolveZonePolarity(cur.eff_lin, true, st.light_ink, ov, st.raw_theme_dark) != st.light_ink) {
                        return true;
                    }
                } else if (ResolveZonePolarity(st.raw.eff_lin, true, st.light_ink, st.rk.ov, st.raw_theme_dark) != st.light_ink) {
                    return true;
                }
            }
            if (st.veil_initialized && st.solved_valid && std::fabs(st.solved_veil - st.veil_alpha) > 0.015f) return true;
        }
        return false;
    }

    uint64_t ComputeInkSignature() const noexcept {
        const uint64_t tint_key = GlassTintKey();
        const uint64_t now = frame_tick_ms_ ? frame_tick_ms_ : GetTickCount64();
        if (sig_cache_valid_ && sig_cache_tint_ == tint_key &&
            (!sig_cache_time_dep_ || sig_cache_tick_ == now)) {
            return sig_cache_val_;
        }
        auto mix = [](uint64_t h, uint64_t v) noexcept { return h ^ (v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2)); };
        auto q = [](float v, float s) noexcept { return static_cast<uint64_t>(std::lround(std::clamp(v, 0.f, 1.f) * s)); };
        auto mix_o = [&](uint64_t h, const Overlay& o) noexcept {
            h = mix(h, q(o.rgba.r, 16.f) | (q(o.rgba.g, 16.f) << 8) | (q(o.rgba.b, 16.f) << 16) | (q(o.rgba.a, 32.f) << 24));
            return mix(h, static_cast<uint64_t>(std::lround(std::clamp(o.vib, 0.f, 3.f) * 16.f)));
        };
        uint64_t h = mix(mix(mix(mix(mix(0xcbf29ce484222325ULL, valid_ ? 1ULL : 0ULL),
            uint64_t(opacity_percent_)), panel_zone_mask_), tint_key), shell_veil_.active ? 1ULL : 0ULL);
        if (shell_veil_.active) h = mix_o(h, shell_veil_);
        for (size_t i = 0; i < kMaxPanelVeils; ++i)
            if (panel_veils_[i].active) h = mix_o(mix(h, 0x100ULL | i), panel_veils_[i]);

        bool time_dep = false;
        for (size_t i = 0; i < kMaxTrackedZones; ++i) {
            const ZoneState& st = zones_[i];
            if (!st.initialized) continue;
            bool eff_light = st.light_ink, eff_mixed = st.mixed;
            float eff_dark_t = st.dark_t;
            if (valid_ && st.raw_valid) {
                const Overlay ov = ResolveZoneOverlay(int(i), st.raw_parent);
                const RawKey cur_rk{generation_, st.rk.nx0, st.rk.ny0, st.rk.nx1, st.rk.ny1, ov};
                const bool stale = !(cur_rk == st.rk);
                const bool pol_pend = std::fabs((st.light_ink ? 1.0f : 0.0f) - st.dark_t) > 0.02f;
                if (stale || pol_pend || std::fabs(st.raw.eff_lin - st.smooth.eff_lin) > 0.01f) {
                    time_dep = true;
                    const uint64_t dt = (now >= st.last_tick_ms) ? (now - st.last_tick_ms) : 0u;
                    if (dt > 0u) {
                        RawStats stats = st.raw, sm = st.smooth;
                        if (stale) ComputeZoneStats(st.rk.nx0, st.rk.ny0, st.rk.nx1, st.rk.ny1, ov, nullptr, stats);
                        StepTemporal(dt, stats, ov, st.raw_theme_dark, sm, eff_light, eff_dark_t);
                        eff_mixed = (std::max(0.0f, sm.p90 - sm.p10) > 0.28f);
                    }
                }
            }
            h = mix(h, (uint64_t(i) << 40) | (eff_light ? (1ULL << 32) : 0ULL) |
                       (eff_mixed ? (1ULL << 33) : 0ULL) | (q(eff_dark_t, 16.f) << 16) | q(st.veil_alpha, 32.f));
        }
        sig_cache_val_ = h; sig_cache_tint_ = tint_key; sig_cache_tick_ = now;
        sig_cache_time_dep_ = time_dep; sig_cache_valid_ = true;
        return h;
    }

    bool UpdateGridPbgra(const uint8_t* pbgra, uint32_t pitch, size_t side = kGridSide) noexcept {
        if (!pbgra || side == 0 || pitch < side * 4u) return false;
        namespace tc = desktop::render::text_contrast;
        float max_d = 0.0f, max_rgb = 0.0f; const bool was_v = valid_;
        for (size_t y = 0; y < kGridSide; ++y) {
            const size_t sy = (side == kGridSide) ? y : std::min(side - 1u, (y * side) / kGridSide);
            const uint8_t* row = pbgra + sy * pitch;
            for (size_t x = 0; x < kGridSide; ++x) {
                const size_t sx = (side == kGridSide) ? x : std::min(side - 1u, (x * side) / kGridSide);
                const uint8_t* p = row + sx * 4u;
                const float a = p[3] / 255.0f;
                tc::Srgb c{p[2] / 255.0f, p[1] / 255.0f, p[0] / 255.0f};
                if (a > 0.01f && a < 0.999f) c = {tc::Unit(c.r / a), tc::Unit(c.g / a), tc::Unit(c.b / a)};
                const size_t i = y * kGridSide + x;
                // Live captures frequently change only a small part of the desktop.
                // Reuse both luminances only for an exact decoded RGB match.
                if (was_v && c.r == cells_[i].r && c.g == cells_[i].g && c.b == cells_[i].b) continue;
                const float l = tc::PerceivedLuma(c);
                max_d = std::max(max_d, std::fabs(l - lumas_[i]));
                max_rgb = std::max(max_rgb, std::max({std::fabs(c.r - cells_[i].r), std::fabs(c.g - cells_[i].g), std::fabs(c.b - cells_[i].b)}));
                cells_[i] = c; lumas_[i] = l; cell_lins_[i] = tc::RelativeLuminance(c);
            }
        }
        valid_ = true;
        if (!was_v || max_rgb > 0.004f) { ++generation_; sig_cache_valid_ = false; }
        return !was_v || max_d > 0.03f;
    }
    bool UpdateGridPbgra16x16(const uint8_t* pbgra, uint32_t pitch) noexcept {
        return UpdateGridPbgra(pbgra, pitch, kGridSide);
    }
    // Updates the grid from WindowGlassThread's kGridSide x kGridSide PBGRA buffer WITHOUT
    // clearing active shell/panel veils or advancing frame_seq_, and reports both any visible
    // ink change and whether any zone or coarse 8x8 block flipped binary light_ink polarity.
    ExternalLumaResult UpdateExternalGrid(const uint32_t* pbgra, uint64_t now_ms,
                                          const WindowGlassSettings& s, bool drag = false) noexcept {
        if (!pbgra) return {};
        const bool was_v = valid_;
        const auto previous_generation = generation_;
        const uint64_t sig_before = was_v ? ComputeInkSignature() : 0u;
        frame_tick_ms_ = now_ms ? now_ms : GetTickCount64();
        SetGlassSettings(s);
        SetDragging(drag);
        const bool delta = UpdateGridPbgra(reinterpret_cast<const uint8_t*>(pbgra), uint32_t(kGridSide * 4u), kGridSide);
        const uint64_t coarse_next = CoarsePolarityMask(last_external_coarse_mask_, has_external_coarse_mask_);
        const bool coarse_flipped = !has_external_coarse_mask_ || (coarse_next != last_external_coarse_mask_);
        last_external_coarse_mask_ = coarse_next;
        has_external_coarse_mask_ = true;

        if (!was_v || coarse_flipped) return {true, true};
        for (size_t i = 0; i < kMaxTrackedZones; ++i) {
            const auto& st = zones_[i];
            if (!st.initialized || !st.raw_valid || st.last_frame + 1u < frame_seq_) continue;
            const Overlay ov = ResolveZoneOverlay(int(i), st.raw_parent);
            RawStats cur{};
            if (ComputeZoneStats(st.rk.nx0, st.rk.ny0, st.rk.nx1, st.rk.ny1, ov, nullptr, cur) &&
                ResolveZonePolarity(cur.eff_lin, true, st.light_ink, ov, st.raw_theme_dark) != st.light_ink)
                return {true, true};
        }
        // Live text already repaints on every new grid generation. Avoid projecting all
        // tracked zones a second time just to decide whether to request that same paint.
        if (s.rate != 0 && generation_ != previous_generation) return {true, false};
        const uint64_t sig_after = ComputeInkSignature();
        return {(sig_before != sig_after) || (delta && HasUnconvergedPolarity()), false};
    }
    // Samples 16 vertical WCAG popup bands from this grid for any normalized rect relative to
    // the window (overhanging coordinates outside [0, 1] clamp cleanly to the nearest edge cell).
    bool SampleRectBands(D2D1_RECT_F norm_rect, bool dark_mode,
                         const WindowGlassSettings& settings,
                         GlassBackdropZoneMetrics out_bands[16]) const noexcept {
        namespace tc = desktop::render::text_contrast;
        if (!out_bands) return false;
        if (!valid_ || norm_rect.right <= norm_rect.left || norm_rect.bottom <= norm_rect.top) {
            ComputePopupBandMetrics(nullptr, 0, dark_mode, settings, out_bands, nullptr, false);
            return false;
        }
        const float gf = float(kGridSide);
        for (int b = 0; b < 16; ++b) {
            const float by0 = norm_rect.top + (norm_rect.bottom - norm_rect.top) * (float(b) / 16.0f);
            const float by1 = norm_rect.top + (norm_rect.bottom - norm_rect.top) * (float(b + 1) / 16.0f);
            tc::Samples samples{};
            std::array<float, tc::kMaxSamples> lumas{}, lins{};
            double lsum = 0.0, ysum = 0.0;
            float min_l = 1.0f, max_l = 0.0f;
            constexpr int kNx = 6;
            constexpr int kNy = 2;
            for (int iy = 0; iy < kNy; ++iy) {
                const float ny = std::clamp(by0 + (by1 - by0) * ((float(iy) + 0.5f) / float(kNy)), 0.0f, 1.0f);
                for (int ix = 0; ix < kNx; ++ix) {
                    const float nx = std::clamp(
                        norm_rect.left + (norm_rect.right - norm_rect.left) * ((float(ix) + 0.5f) / float(kNx)),
                        0.0f, 1.0f);
                    const tc::Srgb c = SampleBilinear(nx * gf, ny * gf);
                    const float l = tc::PerceivedLuma(c);
                    const float lin = tc::RelativeLuminance(c);
                    samples.colors[samples.count] = c;
                    lumas[samples.count] = l;
                    lins[samples.count] = lin;
                    min_l = std::min(min_l, l);
                    max_l = std::max(max_l, l);
                    lsum += l;
                    ysum += lin;
                    ++samples.count;
                }
            }
            out_bands[b] = detail::SolvePopupBandFromSamples(
                samples, lumas, lins, samples.count, lsum, ysum, min_l, max_l,
                dark_mode, false, dark_mode, settings);
        }
        return true;
    }
    void UpdateGridUniform(D2D1_COLOR_F col) noexcept {
        namespace tc = desktop::render::text_contrast;
        const tc::Srgb c{tc::Unit(col.r), tc::Unit(col.g), tc::Unit(col.b)};
        cells_.fill(c); lumas_.fill(tc::PerceivedLuma(c)); cell_lins_.fill(tc::RelativeLuminance(c));
        valid_ = true; ++generation_; sig_cache_valid_ = false;
    }

    void ExportGrid16Pbgra(uint32_t out_pbgra[256]) const noexcept {
        if (!out_pbgra || !valid_) return;
        for (size_t y = 0; y < 16; ++y) {
            for (size_t x = 0; x < 16; ++x) {
                const auto c = SampleBilinear((float(x) + 0.5f) * (float(kGridSide) / 16.0f),
                                              (float(y) + 0.5f) * (float(kGridSide) / 16.0f));
                const uint32_t r = uint32_t(std::clamp(c.r, 0.f, 1.f) * 255.0f + 0.5f);
                const uint32_t g = uint32_t(std::clamp(c.g, 0.f, 1.f) * 255.0f + 0.5f);
                const uint32_t b = uint32_t(std::clamp(c.b, 0.f, 1.f) * 255.0f + 0.5f);
                out_pbgra[y * 16 + x] = b | (g << 8) | (r << 16) | 0xFF000000u;
            }
        }
    }

    void ExportGrid32Pbgra(uint32_t out_pbgra[kCellCount]) const noexcept {
        if (!out_pbgra || !valid_) return;
        for (size_t i = 0; i < kCellCount; ++i) {
            const auto& c = cells_[i];
            const uint32_t r = uint32_t(std::clamp(c.r, 0.f, 1.f) * 255.0f + 0.5f);
            const uint32_t g = uint32_t(std::clamp(c.g, 0.f, 1.f) * 255.0f + 0.5f);
            const uint32_t b = uint32_t(std::clamp(c.b, 0.f, 1.f) * 255.0f + 0.5f);
            out_pbgra[i] = b | (g << 8) | (r << 16) | 0xFF000000u;
        }
    }

    GlassBackdropZoneMetrics SampleZone(D2D1_RECT_F r, D2D1_SIZE_F w, bool dk, int z = -1, float lo = -1.f, float hi = -1.f) noexcept {
        return SampleZoneInternal(r, w, dk, z, lo, hi, -1);
    }
    GlassBackdropZoneMetrics SampleZone(D2D1_RECT_F r, D2D1_SIZE_F w, bool dk, GlassZoneId z, float lo = -1.f, float hi = -1.f) noexcept {
        return SampleZoneInternal(r, w, dk, int(z), lo, hi, -1);
    }
    GlassBackdropZoneMetrics SampleZonePx(D2D1_RECT_F r, D2D1_RECT_F w, bool dk, int z = -1, float lo = -1.f, float hi = -1.f) noexcept {
        auto result = SampleZoneInternal({r.left - w.left, r.top - w.top, r.right - w.left, r.bottom - w.top},
                                         {std::max(0.f, w.right - w.left), std::max(0.f, w.bottom - w.top)}, dk, z, lo, hi, -1);
        result.clear_status_actions = z == int(GlassZoneId::StatusActions) && !settings_.custom && settings_.preset == 5;
        // DrawStatusBar scales this by 0.52 and caps the footer at 28%. Keep
        // the size/unit next to History legible when it crosses the same edge.
        if (result.clear_status_actions && result.mixed)
            result.recommended_veil_alpha = std::max(result.recommended_veil_alpha, 0.28f / 0.52f);
        return result;
    }
    GlassBackdropZoneMetrics SampleZonePx(D2D1_RECT_F r, D2D1_RECT_F w, bool dk, GlassZoneId z, float lo = -1.f, float hi = -1.f) noexcept {
        return SampleZonePx(r, w, dk, int(z), lo, hi);
    }
    GlassBackdropZoneMetrics SampleZoneOverPanelPx(D2D1_RECT_F r, D2D1_RECT_F w, bool dk, int sz, GlassZoneId p, float lo = -1.f, float hi = -1.f) noexcept {
        return SampleZoneInternal({r.left - w.left, r.top - w.top, r.right - w.left, r.bottom - w.top},
                                  {std::max(0.f, w.right - w.left), std::max(0.f, w.bottom - w.top)}, dk, sz, lo, hi, int(p));
    }

    struct ListBand {
        GlassBackdropZoneMetrics metrics{};
        float luminance = 0.f;
    };

    // Resolve the local glass under a label before the row or input fill.
    // Three taps avoid letting one highlight flip the entire text run.
    D2D1_COLOR_F ClearBackdropAt(D2D1_RECT_F area, D2D1_RECT_F window, GlassZoneId surface) const noexcept {
        namespace tc = desktop::render::text_contrast;
        const float w = window.right - window.left, h = window.bottom - window.top;
        if (!valid_ || w <= 0.f || h <= 0.f || area.right <= area.left || area.bottom <= area.top) return {};
        const auto ov = surface == GlassZoneId::Shell ? shell_veil_ : ResolveZoneOverlay(-1, int(surface));
        float y = ((area.top + area.bottom) * 0.5f - window.top) * kGridSide / h;
        const float x = (area.left - window.left) * kGridSide / w;
        const float span = (area.right - area.left) * kGridSide / w;
        // Near a hard horizontal edge, ordinary interpolation borrows up to half
        // a grid cell of the opposite background. Narrow that transition only.
        if (y > 0.5f && y < kGridSide - 0.5f) {
            const size_t seam = size_t(y + 0.5f);
            const size_t col = size_t(std::clamp(x + span * 0.5f, 0.f, float(kGridSide - 1)));
            const size_t i = seam * kGridSide + col;
            const float edge = std::fabs(lumas_[i] - lumas_[i - kGridSide]);
            const float gain = 1.f + std::clamp((edge - 0.28f) * 3.f, 0.f, 1.f);
            y = float(seam) + std::clamp((y - float(seam)) * gain, -0.5f, 0.5f);
        }
        const auto tap = [&](float u) { return SampleBilinear(x + span * u, y); };
        auto a = tap(0.2f), b = tap(0.5f), c = tap(0.8f);
        if (tc::PerceivedLuma(a) > tc::PerceivedLuma(b)) std::swap(a, b);
        if (tc::PerceivedLuma(b) > tc::PerceivedLuma(c)) b = tc::PerceivedLuma(a) > tc::PerceivedLuma(c) ? a : c;
        if (ov.active) {
            const float l = tc::PerceivedLuma(b);
            b = tc::SourceOver({tc::Unit(l + (b.r - l) * ov.vib), tc::Unit(l + (b.g - l) * ov.vib),
                                tc::Unit(l + (b.b - l) * ov.vib)},
                               {ov.rgba.r, ov.rgba.g, ov.rgba.b}, ov.rgba.a);
        }
        return {b.r, b.g, b.b, 1.f};
    }

    // A clear list paints one pane veil. Measure the resulting background directly
    // without solving another veil per band or registering 48 more animated zones.
    ListBand SampleClearListBand(D2D1_RECT_F rect, D2D1_RECT_F window, GlassZoneId panel,
                                 bool preferred_light) const noexcept {
        const float w = window.right - window.left, h = window.bottom - window.top;
        if (!valid_ || w <= 0.f || h <= 0.f) return {};
        const float x0 = std::clamp((rect.left - window.left) / w, 0.f, 1.f);
        const float x1 = std::clamp((rect.right - window.left) / w, 0.f, 1.f);
        const float y0 = std::clamp((rect.top - window.top) / h, 0.f, 1.f);
        const float y1 = std::clamp((rect.bottom - window.top) / h, 0.f, 1.f);
        if (x1 <= x0 || y1 <= y0) return {};
        const auto ov = ResolveZoneOverlay(-1, int(panel));
        RawStats raw{};
        if (!ComputeZoneStats(x0, y0, x1, y1, ov, nullptr, raw)) return {};
        const bool light = ResolveZonePolarity(raw.eff_lin, true, preferred_light, ov, preferred_light);
        const float spread = raw.p90 - raw.p10;
        return {{raw.mean, raw.p10, raw.p90, spread, light ? 1.f : 0.f, 0.f,
                 light, spread > 0.28f, true}, raw.eff_lin};
    }

    // The list's default ink follows fixed column geometry, independent of scrolling.
    bool PreferLightInkForList(D2D1_RECT_F pane, D2D1_RECT_F window, GlassZoneId panel,
                               bool previous_light, bool has_previous,
                               int preferred_ink = 0) const noexcept {
        namespace tc = desktop::render::text_contrast;
        const float w = window.right - window.left, h = window.bottom - window.top;
        if (!valid_ || w <= 0.f || h <= 0.f || pane.right <= pane.left || pane.bottom <= pane.top)
            return previous_light;
        const auto ov = ResolveZoneOverlay(-1, int(panel));
        constexpr int side = 9;
        std::array<float, side * side> samples{};
        for (int y = 0; y < side; ++y) {
            for (int x = 0; x < side; ++x) {
                const float px = pane.left + (pane.right - pane.left) * ((x + 0.5f) / side);
                const float py = pane.top + (pane.bottom - pane.top) * ((y + 0.5f) / side);
                auto c = SampleBilinear((px - window.left) * kGridSide / w,
                                        (py - window.top) * kGridSide / h);
                if (ov.active) {
                    const float l = tc::PerceivedLuma(c);
                    c = tc::SourceOver({tc::Unit(l + (c.r - l) * ov.vib),
                                        tc::Unit(l + (c.g - l) * ov.vib),
                                        tc::Unit(l + (c.b - l) * ov.vib)},
                                       {ov.rgba.r, ov.rgba.g, ov.rgba.b}, ov.rgba.a);
                }
                samples[y * side + x] = tc::RelativeLuminance(c);
            }
        }
        std::sort(samples.begin(), samples.end());
        // Broad tails matter more than median alone; mix in the median so a
        // small hostile patch cannot anchor the ink to the wrong majority.
        constexpr size_t last = samples.size() - 1;
        const float middle = samples[last / 2];
        const float low = samples[last * 15 / 100];
        const float high = samples[last * 85 / 100];
        const float dark_score = (0.72f * (low + 0.05f) / 0.057f +
                                  0.28f * (middle + 0.05f) / 0.057f) * (preferred_ink < 0 ? 1.16f : 1.f);
        const float light_score = (0.72f / (high + 0.05f) + 0.28f / (middle + 0.05f)) *
                                  (preferred_ink > 0 ? 1.16f : 1.f);
        const float margin = has_previous ? 1.16f : 1.f;
        return previous_light ? !(dark_score > light_score * margin) : light_score > dark_score * margin;
    }

private:
    struct Rgba { float r = 0, g = 0, b = 0, a = 0; bool operator==(const Rgba&) const = default; };
    struct Overlay { Rgba rgba{}; float vib = 1.f; bool active = false; bool operator==(const Overlay&) const = default; };
    struct RawStats { float mean = 0.5f, min_l = 0.5f, max_l = 0.5f, p10 = 0.5f, p90 = 0.5f, eff_lin = 0.25f; };
    struct RawKey { uint64_t gen = 0; float nx0 = 0, ny0 = 0, nx1 = 0, ny1 = 0; Overlay ov{}; bool operator==(const RawKey&) const = default; };
    struct SolveKey { uint64_t tint_key = 0; bool light = false, mixed = false, clear = false; float lo = 0, hi = 0, hop = 0, ft = 0; bool operator==(const SolveKey&) const = default; };
    struct ZoneState {
        bool initialized = false, veil_initialized = false, mixed = false, light_ink = false, raw_valid = false, raw_theme_dark = false, solved_valid = false;
        int raw_parent = -1;
        float dark_t = 0.f, veil_alpha = 0.16f, solved_veil = 0.16f;
        uint64_t last_tick_ms = 0, veil_tick_ms = 0, last_frame = 0;
        RawKey rk{}; RawStats raw{}, smooth{}; SolveKey sk{};
    };

    static float SafeVib(float v) noexcept { return std::isfinite(v) ? std::clamp(v, 0.5f, 2.5f) : 1.0f; }
    bool HasActivePanel(int z) const noexcept { return z >= 0 && z < 32 && ((panel_zone_mask_ & (1u << z)) != 0u); }
    bool IsShellChrome(int z) const noexcept {
        // Untracked text (for example individual breadcrumbs) shares the
        // same themed shell as the rest of the toolbar.
        if (z < 0) return theme_surfaces_;
        if (z == 0 || HasActivePanel(z)) return false;
        constexpr uint32_t kMask = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 8) | (1u << 10) | (1u << 11);
        return z >= int(GlassZoneId::CustomBase) || (z > 0 && z < 16 && ((kMask & (1u << z)) != 0u));
    }
    GlassVeilRange DefaultRangeForZone(int z) const noexcept {
        switch (static_cast<GlassZoneId>(z)) {
        case GlassZoneId::FilePane: case GlassZoneId::FilePane2: case GlassZoneId::SettingsPage: return WindowGlassL2PaneVeilRange(settings_);
        case GlassZoneId::DetailsPanel: return WindowGlassL1PanelVeilRange(settings_);
        case GlassZoneId::SidebarCard: return HasActivePanel(z) ? WindowGlassL1PanelVeilRange(settings_) : WindowGlassShellVeilRange(settings_);
        case GlassZoneId::FloatingPill: { const float ft = WindowGlassFrostTier(settings_); return {0.20f + 0.16f * ft, 0.50f + 0.22f * ft, 0.0f}; }
        default: return WindowGlassShellVeilRange(settings_);
        }
    }
    Overlay ResolveZoneOverlay(int z, int parent) const noexcept {
        if (parent >= 0 && size_t(parent) < kMaxPanelVeils && panel_veils_[size_t(parent)].active) return panel_veils_[size_t(parent)];
        return (shell_veil_.active && IsShellChrome(z)) ? shell_veil_ : Overlay{};
    }

    desktop::render::text_contrast::Srgb SampleBilinear(float gx, float gy) const noexcept {
        namespace tc = desktop::render::text_contrast;
        const float fx = std::clamp(gx - 0.5f, 0.f, float(kGridSide - 1u)), fy = std::clamp(gy - 0.5f, 0.f, float(kGridSide - 1u));
        const size_t x0 = size_t(fx), y0 = size_t(fy), x1 = std::min(x0 + 1u, kGridSide - 1u), y1 = std::min(y0 + 1u, kGridSide - 1u);
        const float tx = fx - x0, ty = fy - y0;
        const auto &a = cells_[y0 * kGridSide + x0], &b = cells_[y0 * kGridSide + x1], &c = cells_[y1 * kGridSide + x0], &d = cells_[y1 * kGridSide + x1];
        auto bl = [&](float u, float v, float w, float z) { return tc::Unit((u + (v - u) * tx) * (1 - ty) + (w + (z - w) * tx) * ty); };
        return {bl(a.r, b.r, c.r, d.r), bl(a.g, b.g, c.g, d.g), bl(a.b, b.b, c.b, d.b)};
    }

    bool ComputeZoneStats(float nx0, float ny0, float nx1, float ny1, const Overlay& ov,
                          desktop::render::text_contrast::Samples* samples, RawStats& out) const noexcept {
        namespace tc = desktop::render::text_contrast;
        const tc::Srgb ov_rgb{tc::Unit(ov.rgba.r), tc::Unit(ov.rgba.g), tc::Unit(ov.rgba.b)};
        const float ov_a = tc::Unit(ov.rgba.a);
        // Only the prefix written by push() participates in the order statistics.
        std::array<float, kCellCount> lumas, lins;
        if (samples) samples->count = 0;
        size_t total = 0; double lsum = 0.0, ysum = 0.0; float min_l = 1.0f, max_l = 0.0f;
        auto push = [&](tc::Srgb c, float l, float y, bool keep_sample) noexcept {
            if (total >= kCellCount) return;
            if (ov.active) {
                c = tc::SourceOver({tc::Unit(l + (c.r - l) * ov.vib), tc::Unit(l + (c.g - l) * ov.vib), tc::Unit(l + (c.b - l) * ov.vib)}, ov_rgb, ov_a);
                l = tc::PerceivedLuma(c); y = tc::RelativeLuminance(c);
            } else if (y < 0.0f) y = tc::RelativeLuminance(c);
            if (samples && keep_sample && samples->count < tc::kMaxSamples) samples->colors[samples->count++] = c;
            lumas[total] = l; lins[total] = y;
            min_l = std::min(min_l, l); max_l = std::max(max_l, l); lsum += l; ysum += y; ++total;
        };
        const float gf = float(kGridSide), sx = (nx1 - nx0) * gf, sy = (ny1 - ny0) * gf;
        if (sx < 3.5f || sy < 3.5f) {
            const size_t nx = std::clamp<size_t>(size_t(std::ceil(sx * 1.5f)), 3u, tc::kGridSide);
            const size_t ny = std::clamp<size_t>(size_t(std::ceil(sy * 1.5f)), 3u, tc::kGridSide);
            for (size_t iy = 0; iy < ny; ++iy)
                for (size_t ix = 0; ix < nx; ++ix) {
                    const auto c = SampleBilinear((nx0 + (nx1 - nx0) * ((ix + 0.5f) / nx)) * gf, (ny0 + (ny1 - ny0) * ((iy + 0.5f) / ny)) * gf);
                    push(c, tc::PerceivedLuma(c), -1.0f, true);
                }
        } else {
            const float fx0 = nx0 * gf, fy0 = ny0 * gf, fx1 = nx1 * gf, fy1 = ny1 * gf;
            size_t x0 = std::min(kGridSide - 1u, size_t(std::floor(fx0))), y0 = std::min(kGridSide - 1u, size_t(std::floor(fy0)));
            size_t x1 = std::clamp<size_t>(size_t(std::ceil(fx1)), x0 + 1u, kGridSide), y1 = std::clamp<size_t>(size_t(std::ceil(fy1)), y0 + 1u, kGridSide);
            if (x1 - x0 >= 3u && (fx0 - std::floor(fx0)) > 0.85f) ++x0;
            if (x1 - x0 >= 3u && (std::ceil(fx1) - fx1) > 0.85f) --x1;
            if (y1 - y0 >= 3u && (fy0 - std::floor(fy0)) > 0.85f) ++y0;
            if (y1 - y0 >= 3u && (std::ceil(fy1) - fy1) > 0.85f) --y1;
            const size_t dx = x1 - x0, dy = y1 - y0;
            const size_t sx_step = (dx * dy > tc::kMaxSamples) ? std::max<size_t>(1u, (dx + tc::kGridSide - 1u) / tc::kGridSide) : 1u;
            const size_t sy_step = (dx * dy > tc::kMaxSamples) ? std::max<size_t>(1u, (dy + tc::kGridSide - 1u) / tc::kGridSide) : 1u;
            for (size_t y = y0; y < y1; ++y)
                for (size_t x = x0; x < x1; ++x) {
                    const bool keep = samples && ((y - y0) % sy_step == 0u) && ((x - x0) % sx_step == 0u);
                    push(cells_[y * kGridSide + x], lumas_[y * kGridSide + x], cell_lins_[y * kGridSide + x], keep);
                }
        }
        if (total == 0) return false;
        const ptrdiff_t n = ptrdiff_t(total);
        auto kth = [&](auto& arr, ptrdiff_t lo, int pct) {
            const ptrdiff_t k = (n > 1) ? ((n - 1) * pct) / 100 : 0;
            std::nth_element(arr.begin() + lo, arr.begin() + k, arr.begin() + n);
            return std::pair{k, arr[size_t(k)]};
        };
        const auto [i10, p10] = kth(lumas, 0, 10);
        const auto [i90, p90] = kth(lumas, i10, 90); (void)i90;
        const auto [i50, med] = kth(lins, 0, 50); (void)i50;
        out = {float(lsum / n), min_l, max_l, p10, p90, 0.55f * med + 0.45f * float(ysum / n)};
        return true;
    }

    static float Ema(float dt, float tau, float snap) noexcept { return dt >= snap ? 1.f : (1.f - std::exp(-dt / tau)); }
    static bool ResolveZonePolarity(float eff_lin, bool has_prev, bool prev_light, const Overlay& ov, bool dark) noexcept {
        namespace tc = desktop::render::text_contrast;
        const bool tie = ov.active ? (tc::PerceivedLuma({tc::Unit(ov.rgba.r), tc::Unit(ov.rgba.g), tc::Unit(ov.rgba.b)}) < 0.45f) : dark;
        return tc::ResolveHysteresisLightInk(eff_lin, has_prev, prev_light, tie,
                                             kGlassPolarityDarkThreshold, kGlassPolarityLightThreshold);
    }
    void StepTemporal(uint64_t dt_u64, const RawStats& raw, const Overlay& ov, bool dark,
                      RawStats& sm, bool& light_ink, float& dark_t) const noexcept {
        if (dragging_) {
            sm = raw;
            light_ink = ResolveZonePolarity(sm.eff_lin, true, light_ink, ov, dark);
            dark_t = light_ink ? 1.f : 0.f;
            return;
        }
        const float dt = float(dt_u64);
        const bool big_jump = std::fabs(raw.eff_lin - sm.eff_lin) > 0.10f;
        const float a = Ema(dt, big_jump ? 35.f : 45.f, 180.f);
        sm.mean += (raw.mean - sm.mean) * a; sm.p10 += (raw.p10 - sm.p10) * a;
        sm.p90 += (raw.p90 - sm.p90) * a; sm.eff_lin += (raw.eff_lin - sm.eff_lin) * a;
        if (std::fabs(raw.eff_lin - sm.eff_lin) < 0.002f) sm.eff_lin = raw.eff_lin;
        light_ink = ResolveZonePolarity(sm.eff_lin, true, light_ink, ov, dark);
        const float target = light_ink ? 1.f : 0.f;
        dark_t += (target - dark_t) * Ema(dt, 35.f, 180.f);
        if (std::fabs(target - dark_t) < 0.02f) dark_t = target;
    }

    GlassBackdropZoneMetrics SampleZoneInternal(D2D1_RECT_F rect, D2D1_SIZE_F win, bool theme_dark,
                                                int zone_id, float min_v, float max_v, int parent) noexcept {
        namespace tc = desktop::render::text_contrast;
        if (min_v < 0.f || max_v < 0.f) {
            const auto r = DefaultRangeForZone(parent >= 0 ? parent : zone_id);
            if (min_v < 0.f) min_v = r.min_veil;
            if (max_v < 0.f) max_v = r.max_veil;
        }
        const float op = std::clamp(opacity_percent_, 0, 100) / 100.0f;
        const bool clear = !settings_.custom && (settings_.preset == 5 || settings_.preset == 2);
        const float hop = (op > 0.60f) ? ((op - 0.60f) / 0.40f) : 0.0f;
        const float os = (op <= 0.60f) ? (0.40f + 0.60f * (op / 0.60f)) : (1.0f + (clear ? 0.50f : 0.36f) * hop);
        const float lm_lo = clear ? 0.45f : 0.68f;
        const float lm = (op < 0.60f) ? (lm_lo + (1.0f - lm_lo) * (op / 0.60f)) : 1.0f;
        const float eff_max = clear ? std::clamp(max_v * (op < 0.60f ? lm : (1.f + 0.25f * hop)), 0.08f, 0.56f)
                                    : std::clamp(max_v * lm + hop * 0.38f, 0.08f, 0.88f);
        const float eff_min = std::clamp(min_v * os + (clear ? 0.f : hop * 0.30f), 0.03f, eff_max);
        auto theme_metrics = [&]() -> GlassBackdropZoneMetrics {
            const float l = theme_dark ? 0.14f : 0.88f;
            return {l, l, l, 0.f, theme_dark ? 1.f : 0.f, std::clamp(eff_min + (eff_max - eff_min) * (theme_dark ? 0.35f : 0.42f), eff_min, eff_max), theme_dark, false, false};
        };
        // Keep the shell and panel veils identical to the first frame. Child zones
        // still measure the sampled background through their parent's veil.
        if (theme_surfaces_ && parent < 0 && (zone_id == int(GlassZoneId::Shell) || HasActivePanel(zone_id)))
            return theme_metrics();
        if (!valid_ || win.width <= 1e-3f || win.height <= 1e-3f || rect.right <= rect.left || rect.bottom <= rect.top) return theme_metrics();
        const float nx0 = std::clamp(rect.left / win.width, 0.f, 1.f), ny0 = std::clamp(rect.top / win.height, 0.f, 1.f);
        const float nx1 = std::clamp(rect.right / win.width, 0.f, 1.f), ny1 = std::clamp(rect.bottom / win.height, 0.f, 1.f);
        if (nx1 <= nx0 || ny1 <= ny0) return theme_metrics();

        const Overlay ov = ResolveZoneOverlay(zone_id, parent);
        const RawKey rk{generation_, nx0, ny0, nx1, ny1, ov};
        const bool tracked = (zone_id >= 0 && size_t(zone_id) < kMaxTrackedZones);
        const uint64_t now = frame_tick_ms_ ? frame_tick_ms_ : GetTickCount64();
        const bool raw_hit = tracked && zones_[size_t(zone_id)].raw_valid && zones_[size_t(zone_id)].rk == rk;
        tc::Samples samples{}; bool have_samples = false; RawStats raw{};
        if (raw_hit) {
            raw = zones_[size_t(zone_id)].raw;
        } else {
            if (!ComputeZoneStats(nx0, ny0, nx1, ny1, ov, &samples, raw)) return theme_metrics();
            have_samples = true;
            if (tracked) { auto& st = zones_[size_t(zone_id)]; st.rk = rk; st.raw = raw; st.raw_valid = true; st.solved_valid = false; }
        }

        RawStats sm = raw;
        bool light_ink = ResolveZonePolarity(raw.eff_lin, false, theme_dark, ov, theme_dark);
        float dark_t = light_ink ? 1.0f : 0.0f;
        if (tracked) {
            auto& st = zones_[size_t(zone_id)];
            st.raw_theme_dark = theme_dark; st.raw_parent = parent; st.last_frame = frame_seq_;
            if (!st.initialized) { st.initialized = true; st.smooth = raw; st.light_ink = light_ink; st.dark_t = dark_t; st.last_tick_ms = now; sig_cache_valid_ = false; }
            else if (now > st.last_tick_ms || dragging_) { StepTemporal(now > st.last_tick_ms ? now - st.last_tick_ms : 0u, raw, ov, theme_dark, st.smooth, st.light_ink, st.dark_t); st.last_tick_ms = now; sig_cache_valid_ = false; }
            sm = st.smooth; light_ink = st.light_ink; dark_t = st.dark_t;
        }

        const float spread = std::max(0.0f, sm.p90 - sm.p10), ft = WindowGlassFrostTier(settings_);
        const bool mixed = spread > 0.28f;
        if (tracked) zones_[size_t(zone_id)].mixed = mixed;
        const float pol_min = (clear && light_ink) ? std::clamp(eff_min * 1.45f, eff_min, eff_max) : eff_min;
        const SolveKey sk{GlassTintKey(), light_ink, mixed, clear, pol_min, eff_max, hop, ft};

        float solved = pol_min;
        if (tracked && raw_hit && zones_[size_t(zone_id)].solved_valid && zones_[size_t(zone_id)].sk == sk) {
            solved = zones_[size_t(zone_id)].solved_veil;
        } else {
            if (!have_samples) ComputeZoneStats(nx0, ny0, nx1, ny1, ov, &samples, raw);
            const D2D1_COLOR_F vc = TintGlass(light_ink ? D2D1_COLOR_F{0.078f, 0.090f, 0.122f, 1} : D2D1_COLOR_F{0.985f, 0.992f, 1.f, 1}, light_ink);
            const tc::Srgb vrgb{vc.r, vc.g, vc.b};
            const uint32_t ink = light_ink ? 0xF5F6F8FCu : 0xF011151Cu;
            const float fb = std::clamp(std::max(pol_min, 0.50f), pol_min, eff_max);
            solved = tc::SolveGlassVeilAlpha(samples, vrgb, ink, ov.active ? 1.0f : 1.45f, pol_min, eff_max, fb, mixed ? 5.0f : 4.6f);
            const bool clear_split = mixed && !light_ink && !ov.active && ft < 0.25f &&
                (zone_id == int(GlassZoneId::Shell) || zone_id == int(GlassZoneId::FilePane) ||
                 zone_id == int(GlassZoneId::FilePane2) || zone_id == int(GlassZoneId::SettingsPage));
            if (clear_split) solved = std::min(solved, std::clamp(pol_min + 0.03f + (clear ? 0.f : hop * 0.35f), pol_min, eff_max));
            else if (mixed) {
                const float wl = light_ink ? std::min(1.0f, raw.max_l * 1.06f) : std::max(0.0f, raw.min_l * 0.90f);
                solved = std::max(solved, tc::SolveGlassVeilAlpha(tc::Fill({wl, wl, wl}), vrgb, ink, 1.0f, pol_min, eff_max, fb, 5.0f));
            }
            if (tracked) { auto& st = zones_[size_t(zone_id)]; st.sk = sk; st.solved_veil = solved; st.solved_valid = true; }
        }

        float veil_a = solved;
        if (tracked) {
            auto& st = zones_[size_t(zone_id)];
            if (!st.veil_initialized || dragging_) {
                st.veil_initialized = true; st.veil_alpha = solved; st.veil_tick_ms = now; sig_cache_valid_ = false;
            } else if (now > st.veil_tick_ms) {
                st.veil_alpha += (solved - st.veil_alpha) * Ema(float(now - st.veil_tick_ms), solved > st.veil_alpha ? 70.f : 180.f, 500.f);
                if (std::fabs(solved - st.veil_alpha) < 0.002f) st.veil_alpha = solved;
                st.veil_tick_ms = now; sig_cache_valid_ = false;
            }
            veil_a = std::clamp(st.veil_alpha, pol_min, eff_max);
        }
        return {std::clamp(sm.mean, 0.f, 1.f), std::clamp(sm.p10, 0.f, 1.f), std::clamp(sm.p90, 0.f, 1.f),
                spread, std::clamp(dark_t, 0.f, 1.f), veil_a, light_ink, mixed, true};
    }

    std::array<desktop::render::text_contrast::Srgb, kCellCount> cells_{};
    std::array<float, kCellCount> lumas_{}, cell_lins_{};
    std::array<ZoneState, kMaxTrackedZones> zones_{};
    std::array<Overlay, kMaxPanelVeils> panel_veils_{};
    WindowGlassSettings settings_{};
    Overlay shell_veil_{};
    bool theme_surfaces_ = false;
    uint32_t panel_zone_mask_ = 0u;
    uint64_t frame_tick_ms_ = 0, generation_ = 0, frame_seq_ = 0;
    uint64_t last_external_coarse_mask_ = 0u;
    int opacity_percent_ = 60;
    bool dragging_ = false, valid_ = false, has_external_coarse_mask_ = false;
    mutable uint64_t sig_cache_val_ = 0, sig_cache_tint_ = 0, sig_cache_tick_ = 0;
    mutable bool sig_cache_valid_ = false, sig_cache_time_dep_ = false;
};

inline void DrawGlassOverlayCard(ID2D1DeviceContext* dc, const D2D1_RECT_F& r, float radius_dip, float scale,
                                 const GlassBackdropZoneMetrics& m, bool elevated = true, bool draw_rim = true,
                                 GlassBrushCache* cache = nullptr, bool skip_light_lift = false) noexcept {
    if (!dc) return;
    const float w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 2.0f || h <= 2.0f) return;
    const float s = std::clamp(std::isfinite(scale) ? scale : 1.0f, 0.5f, 4.0f);
    const float rad = std::clamp(std::isfinite(radius_dip) ? radius_dip * s : 0.0f, 0.0f, std::min(w, h) * 0.5f);
    GlassBrushCache local; GlassBrushCache* bc = ActiveGlassBrushCache(cache); if (!bc) bc = &local;
    if (elevated) {
        const float sb = m.light_ink ? 0.16f : 0.09f;
        static constexpr float kMul[3] = {0.65f, 0.35f, 0.16f};
        for (int p = 2; p >= 0; --p) {
            const float ex = (1.5f + p * 2.5f) * s, dy = (1.5f + p * 1.5f) * s;
            if (auto* br = bc->Solid(dc, {0, 0, 0, sb * kMul[p]}))
                dc->FillRoundedRectangle(D2D1::RoundedRect({r.left - ex, r.top - ex * 0.4f + dy, r.right + ex, r.bottom + ex + dy}, rad + ex * 0.6f, rad + ex * 0.6f), br);
        }
    }
    if (auto* br = bc->Solid(dc, m.VeilTintColor())) dc->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), br);
    if (!skip_light_lift && !m.light_ink && m.dark_t < 0.5f)
        if (auto* br = bc->Solid(dc, {1, 1, 1, 0.030f * (1.0f - m.dark_t)})) dc->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), br);
    if (!draw_rim) return;
    auto stroke = [&](float ins, ID2D1Brush* br) noexcept {
        const float iw = w - 2.f * ins, ih = h - 2.f * ins;
        if (!br || iw <= 0.5f || ih <= 0.5f) return;
        const float ir = std::clamp(rad - ins, 0.f, std::min(iw, ih) * 0.5f);
        dc->DrawRoundedRectangle(D2D1::RoundedRect({r.left + ins, r.top + ins, r.right - ins, r.bottom - ins}, ir, ir), br, s);
    };
    static constexpr float kRim[4][4] = {{0.07f, 0.48f, 0.12f, 0.22f}, {0.08f, 0.72f, 0.18f, 0.38f},
                                         {0.20f, 0.28f, 0.06f, 0.14f}, {0.26f, 0.44f, 0.09f, 0.24f}};
    const size_t idx = (m.light_ink ? 2u : 0u) + (elevated ? 1u : 0u);
    stroke(0.5f * s, bc->Solid(dc, {0, 0, 0, kRim[idx][0]}));
    stroke(1.25f * s, bc->Rim(dc, static_cast<GlassBrushCache::RimSlot>(idx), r, kRim[idx][1], kRim[idx][2], kRim[idx][2] * 0.7f, kRim[idx][3]));
}

inline void DrawGlassFallbackPanels(ID2D1DeviceContext* dc, const D2D1_RECT_F& win_px, std::span<const GlassPanelSpec> panels,
                                    float scale, bool theme_dark, int opacity_percent, WindowGlassLumaGrid& grid,
                                    const WindowGlassSettings* settings = nullptr, GlassBrushCache* cache = nullptr) noexcept {
    if (!dc || win_px.right <= win_px.left || win_px.bottom <= win_px.top) return;
    if (settings) grid.SetGlassSettings(*settings);
    grid.SetOpacityPercent(opacity_percent);
    const WindowGlassSettings& eff = grid.GlassSettings();
    const float s = std::max(0.5f, scale);
    const D2D1_SIZE_F win_dip = GlassSizePxToDip(win_px, s);
    grid.ClearPanelZones();
    for (const auto& p : panels)
        if (p.rect_dip.right > p.rect_dip.left && p.rect_dip.bottom > p.rect_dip.top) grid.MarkPanelZone(p.zone_id);

    const bool clear_like = (!eff.custom && (eff.preset == 5 || eff.preset == 2)) || (eff.custom && eff.frost <= 4);
    GlassBrushCache local; GlassBrushCache* bc = ActiveGlassBrushCache(cache); if (!bc) bc = &local;
    if (!clear_like) {
        const auto sr = WindowGlassShellVeilRange(eff);
        auto st = grid.SampleZone({0, 0, win_dip.width, win_dip.height}, win_dip, theme_dark, GlassZoneId::Shell, sr.min_veil, sr.max_veil).VeilTintColor();
        st.a *= 0.32f;
        if (st.a > 0.008f) if (auto* br = bc->Solid(dc, st)) dc->FillRectangle(win_px, br);
    }
    for (const auto& panel : panels) {
        if (panel.rect_dip.right <= panel.rect_dip.left || panel.rect_dip.bottom <= panel.rect_dip.top) continue;
        const auto res = ResolveGlassPanelSpec(panel, eff);
        auto m = grid.SampleZone(res.rect_dip, win_dip, theme_dark, res.zone_id, res.min_veil_alpha, res.max_veil_alpha);
        if (clear_like) m.recommended_veil_alpha = std::clamp(m.recommended_veil_alpha * (m.light_ink ? 0.34f : 0.28f), 0.03f, m.light_ink ? 0.15f : 0.09f);
        grid.SetPanelVeil(res.zone_id, m.VeilTintColor(), 1.0f);
        DrawGlassOverlayCard(dc, {win_px.left + res.rect_dip.left * s, win_px.top + res.rect_dip.top * s,
                                  win_px.left + res.rect_dip.right * s, win_px.top + res.rect_dip.bottom * s},
                             res.radius_dip, s, m, res.elevated, res.draw_rim, bc, clear_like);
    }
}

} // namespace pulse::ui
