#pragma once
// glass_adaptive_ink.h — Real-time 2D spatial + temporal APCA/WCAG adaptive text contrast for Liquid Glass.

#include "window_glass_theme.h"
#include <dwrite.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace pulse::ui {

enum class AdaptiveInkRole : uint8_t {
    Primary,
    Secondary,
    Faint,
    Accent
};

struct GlassOpticalModel {
    float saturation = 1.78f;
    D2D1_COLOR_F glass_tint{0.0f, 0.0f, 0.0f, 0.0f};
    int blur_passes = 2;
    bool active = false;
};

struct AdaptiveInkResult {
    bool light_ink = false;
    D2D1_COLOR_F color{};
    bool need_shadow = false;
    D2D1_COLOR_F shadow_color{};
    float shadow_offset_dip = 0.85f;
    bool need_halo = false;
    D2D1_COLOR_F halo_color{};
    float worst_wcag_cr = 7.0f;
    float spread = 0.0f;
    float mean_luma = 0.5f;
};

struct AdaptiveSurfaceMetrics {
    bool light_ink = false;
    float spread = 0.0f;
    float mean_luma = 0.5f;
    float recommended_veil_alpha = 0.24f;
    D2D1_COLOR_F veil_color{};
    D2D1_COLOR_F stroke_color{};
    bool valid = false;
};

class AdaptiveGlassInkField {
public:
    static constexpr size_t kSide = 16;
    static constexpr size_t kCells = kSide * kSide;

    void Reset() noexcept {
        valid_ = false;
        last_tick_ms_ = 0;
        smooth_rgb_.fill({});
        cell_y_.fill(0.25f);
        cell_l_.fill(0.5f);
        cell_light_.fill(false);
    }

    bool Valid() const noexcept { return valid_; }

    static float ApcaLightInkScore(float bg_y) noexcept {
        const float y = std::clamp(std::isfinite(bg_y) ? bg_y : 0.0f, 0.0f, 1.0f);
        return (std::max)(0.0f, (1.0f - std::pow(y, 0.65f)) * 1.14f);
    }

    static float ApcaDarkInkScore(float bg_y) noexcept {
        const float y = std::clamp(std::isfinite(bg_y) ? bg_y : 0.0f, 0.0f, 1.0f);
        static const float kMinDark = std::pow(0.005f, 0.57f);
        return (std::max)(0.0f, (std::pow(y, 0.56f) - kMinDark) * 1.14f);
    }

    static D2D1_RECT_F ClampToInkFootprint(D2D1_RECT_F layout_rect, float measured_w_dip,
                                             DWRITE_TEXT_ALIGNMENT align) noexcept {
        const float w = layout_rect.right - layout_rect.left;
        if (w <= 0.0f) return layout_rect;
        const float span = std::clamp(
            std::isfinite(measured_w_dip) ? (std::max)(measured_w_dip, 16.0f) : w, 0.0f, w);
        D2D1_RECT_F out = layout_rect;
        if (align == DWRITE_TEXT_ALIGNMENT_LEADING || align == DWRITE_TEXT_ALIGNMENT_JUSTIFIED) {
            out.right = layout_rect.left + span;
        } else if (align == DWRITE_TEXT_ALIGNMENT_TRAILING) {
            out.left = layout_rect.right - span;
        } else if (align == DWRITE_TEXT_ALIGNMENT_CENTER) {
            const float mid = 0.5f * (layout_rect.left + layout_rect.right);
            out.left = mid - 0.5f * span;
            out.right = mid + 0.5f * span;
        }
        return out;
    }

    bool Update(const uint32_t* pbgra, size_t side, const RECT& sampled_screen,
                const RECT& window_screen, const GlassOpticalModel& optical,
                uint64_t now_ms, bool dragging, bool fallback_dark) noexcept {
        namespace tc = desktop::render::text_contrast;
        if (!pbgra || side == 0) return false;

        std::array<tc::Srgb, kCells> mapped{};
        const bool same_rect = (sampled_screen.right > sampled_screen.left &&
                                sampled_screen.bottom > sampled_screen.top &&
                                window_screen.right > window_screen.left &&
                                window_screen.bottom > window_screen.top);
        const float sw = same_rect ? float(sampled_screen.right - sampled_screen.left) : 1.0f;
        const float sh = same_rect ? float(sampled_screen.bottom - sampled_screen.top) : 1.0f;
        const float ww = same_rect ? float(window_screen.right - window_screen.left) : 1.0f;
        const float wh = same_rect ? float(window_screen.bottom - window_screen.top) : 1.0f;

        auto read_src = [&](size_t x, size_t y) noexcept -> tc::Srgb {
            const uint32_t px = pbgra[(std::min)(y, side - 1u) * side + (std::min)(x, side - 1u)];
            const float b = (px & 255u) / 255.0f;
            const float g = ((px >> 8) & 255u) / 255.0f;
            const float r = ((px >> 16) & 255u) / 255.0f;
            const float a = ((px >> 24) & 255u) / 255.0f;
            if (a > 0.01f && a < 0.999f) {
                return {tc::Unit(r / a), tc::Unit(g / a), tc::Unit(b / a)};
            }
            return {r, g, b};
        };

        auto sample_src = [&](float gx, float gy) noexcept -> tc::Srgb {
            if (side == 1) return read_src(0, 0);
            const float fx = std::clamp(gx - 0.5f, 0.0f, float(side - 1u));
            const float fy = std::clamp(gy - 0.5f, 0.0f, float(side - 1u));
            const size_t x0 = size_t(fx), y0 = size_t(fy);
            const size_t x1 = (std::min)(x0 + 1u, side - 1u), y1 = (std::min)(y0 + 1u, side - 1u);
            const float tx = fx - x0, ty = fy - y0;
            const auto a = read_src(x0, y0), b = read_src(x1, y0);
            const auto c = read_src(x0, y1), d = read_src(x1, y1);
            auto bl = [&](float p00, float p10, float p01, float p11) noexcept {
                return tc::Unit((p00 + (p10 - p00) * tx) * (1.0f - ty) +
                                (p01 + (p11 - p01) * tx) * ty);
            };
            return {bl(a.r, b.r, c.r, d.r), bl(a.g, b.g, c.g, d.g), bl(a.b, b.b, c.b, d.b)};
        };

        for (size_t y = 0; y < kSide; ++y) {
            const float wy = same_rect
                ? (float(window_screen.top) + ((float(y) + 0.5f) / float(kSide)) * wh)
                : 0.0f;
            const float gy = same_rect
                ? (((wy - float(sampled_screen.top)) / sh) * float(side))
                : (((float(y) + 0.5f) / float(kSide)) * float(side));
            for (size_t x = 0; x < kSide; ++x) {
                const float wx = same_rect
                    ? (float(window_screen.left) + ((float(x) + 0.5f) / float(kSide)) * ww)
                    : 0.0f;
                const float gx = same_rect
                    ? (((wx - float(sampled_screen.left)) / sw) * float(side))
                    : (((float(x) + 0.5f) / float(kSide)) * float(side));
                mapped[y * kSide + x] = sample_src(gx, gy);
            }
        }

        // Separable 2D 3-tap blur [0.25, 0.50, 0.25] models frosted glass diffusion & prevents texel shimmer.
        const int passes = std::clamp(optical.blur_passes, 0, 4);
        std::array<tc::Srgb, kCells> tmp{};
        for (int pass = 0; pass < passes; ++pass) {
            for (size_t y = 0; y < kSide; ++y) {
                for (size_t x = 0; x < kSide; ++x) {
                    const size_t xl = (x > 0) ? (x - 1u) : 0u;
                    const size_t xr = (x + 1u < kSide) ? (x + 1u) : (kSide - 1u);
                    const auto& l = mapped[y * kSide + xl];
                    const auto& m = mapped[y * kSide + x];
                    const auto& r = mapped[y * kSide + xr];
                    tmp[y * kSide + x] = {
                        0.25f * l.r + 0.50f * m.r + 0.25f * r.r,
                        0.25f * l.g + 0.50f * m.g + 0.25f * r.g,
                        0.25f * l.b + 0.50f * m.b + 0.25f * r.b};
                }
            }
            for (size_t y = 0; y < kSide; ++y) {
                const size_t yt = (y > 0) ? (y - 1u) : 0u;
                const size_t yb = (y + 1u < kSide) ? (y + 1u) : (kSide - 1u);
                for (size_t x = 0; x < kSide; ++x) {
                    const auto& t = tmp[yt * kSide + x];
                    const auto& m = tmp[y * kSide + x];
                    const auto& b = tmp[yb * kSide + x];
                    mapped[y * kSide + x] = {
                        0.25f * t.r + 0.50f * m.r + 0.25f * b.r,
                        0.25f * t.g + 0.50f * m.g + 0.25f * b.g,
                        0.25f * t.b + 0.50f * m.b + 0.25f * b.b};
                }
            }
        }

        // Apply optical vibrancy + WUC glass tint, then per-cell temporal EMA & APCA hysteresis.
        const float sat = std::isfinite(optical.saturation) ? std::clamp(optical.saturation, 0.5f, 3.0f) : 1.0f;
        const tc::Srgb tint_rgb{tc::Unit(optical.glass_tint.r), tc::Unit(optical.glass_tint.g), tc::Unit(optical.glass_tint.b)};
        const float tint_a = tc::Unit(optical.glass_tint.a);
        const uint64_t tick = now_ms ? now_ms : 1u;
        const float dt = (!valid_ || dragging || tick <= last_tick_ms_) ? 1000.0f : float((std::min<uint64_t>)(tick - last_tick_ms_, 1000u));
        const float ema_a = (!valid_ || dragging || dt >= 220.0f) ? 1.0f : (1.0f - std::exp(-dt / 60.0f));
        last_tick_ms_ = tick;

        constexpr float kPrimaryLightY = 0.985f;
        constexpr float kPrimaryDarkY = 0.0055f;
        constexpr float kCellHystMargin = 0.09f;

        for (size_t i = 0; i < kCells; ++i) {
            auto c = mapped[i];
            if (optical.active) {
                const float l = tc::PerceivedLuma(c);
                c = {tc::Unit(l + (c.r - l) * sat), tc::Unit(l + (c.g - l) * sat), tc::Unit(l + (c.b - l) * sat)};
                if (tint_a > 0.001f) c = tc::SourceOver(c, tint_rgb, tint_a);
            }
            if (!valid_ || ema_a >= 0.999f) {
                smooth_rgb_[i] = c;
            } else {
                smooth_rgb_[i] = {
                    smooth_rgb_[i].r + (c.r - smooth_rgb_[i].r) * ema_a,
                    smooth_rgb_[i].g + (c.g - smooth_rgb_[i].g) * ema_a,
                    smooth_rgb_[i].b + (c.b - smooth_rgb_[i].b) * ema_a};
                if (std::fabs(c.r - smooth_rgb_[i].r) < 0.002f) smooth_rgb_[i].r = c.r;
                if (std::fabs(c.g - smooth_rgb_[i].g) < 0.002f) smooth_rgb_[i].g = c.g;
                if (std::fabs(c.b - smooth_rgb_[i].b) < 0.002f) smooth_rgb_[i].b = c.b;
            }
            const float y_lin = tc::RelativeLuminance(smooth_rgb_[i]);
            cell_y_[i] = y_lin;
            cell_l_[i] = std::cbrt(std::clamp(y_lin, 0.0f, 1.0f));

            const float sl = ApcaLightInkScore(y_lin);
            const float sd = ApcaDarkInkScore(y_lin);
            const float cr_l = tc::ContrastRatio(y_lin, kPrimaryLightY);
            const float cr_d = tc::ContrastRatio(y_lin, kPrimaryDarkY);
            if (!valid_) {
                if (std::fabs(sl - sd) < 0.06f) cell_light_[i] = fallback_dark;
                else cell_light_[i] = sl > sd;
                if (cell_light_[i] && cr_l < 3.2f && cr_d > cr_l + 1.0f) cell_light_[i] = false;
                else if (!cell_light_[i] && cr_d < 3.2f && cr_l > cr_d + 1.0f) cell_light_[i] = true;
            } else {
                if (cell_light_[i]) {
                    if ((sd > sl + kCellHystMargin) || (cr_l < 3.4f && cr_d > cr_l + 0.6f)) cell_light_[i] = false;
                } else {
                    if ((sl > sd + kCellHystMargin) || (cr_d < 3.4f && cr_l > cr_d + 0.6f)) cell_light_[i] = true;
                }
            }
        }
        valid_ = true;
        return true;
    }

    AdaptiveInkResult ResolveText(D2D1_RECT_F ink_rect_dip, D2D1_SIZE_F win_dip,
                                  AdaptiveInkRole role, D2D1_COLOR_F accent,
                                  bool parent_hint_light,
                                  D2D1_COLOR_F container_fill = {0, 0, 0, 0}) const noexcept {
        namespace tc = desktop::render::text_contrast;
        AdaptiveInkResult out{};
        if (!valid_ || win_dip.width <= 1.0f || win_dip.height <= 1.0f ||
            ink_rect_dip.right <= ink_rect_dip.left || ink_rect_dip.bottom <= ink_rect_dip.top) {
            out.light_ink = parent_hint_light;
            out.color = SynthesizeInkColor(role, parent_hint_light, accent, 0.25f, parent_hint_light ? 0.08f : 0.75f);
            return out;
        }

        RegionStats st = SampleRegionStats(ink_rect_dip, win_dip, container_fill, parent_hint_light);
        const bool light_ink = DecideRegionPolarity(st, parent_hint_light);
        out.light_ink = light_ink;
        out.spread = st.l_spread;
        out.mean_luma = st.mean_luma;

        out.color = SynthesizeInkColor(role, light_ink, accent, st.l_spread, st.y_p50);
        const float fg_y = tc::RelativeLuminance({tc::Unit(out.color.r), tc::Unit(out.color.g), tc::Unit(out.color.b)});
        // Evaluate worst-case contrast across background percentiles under chosen polarity.
        const tc::Srgb worst_bg_composite_dark = tc::SourceOver({0, 0, 0}, {out.color.r, out.color.g, out.color.b}, out.color.a);
        (void)worst_bg_composite_dark;
        const float effective_fg_y = out.color.a >= 0.99f ? fg_y :
            tc::RelativeLuminance(tc::SourceOver(st.worst_bg_for(light_ink), {out.color.r, out.color.g, out.color.b}, out.color.a));
        const float worst_bg_y = light_ink ? st.y_p90 : st.y_p10;
        out.worst_wcag_cr = tc::ContrastRatio(effective_fg_y, worst_bg_y);

        // Hard floor guarantee for Secondary / Faint: lift opacity/purity if contrast drops below target.
        const float target_cr = (role == AdaptiveInkRole::Faint) ? 4.2f : 4.8f;
        if (out.worst_wcag_cr < target_cr) {
            out.color.a = (std::max)(out.color.a, light_ink ? 0.96f : 0.94f);
            if (role == AdaptiveInkRole::Secondary || role == AdaptiveInkRole::Faint) {
                const uint32_t pure_hex = light_ink ? 0xFFFFFFu : 0x090D14u;
                out.color = HexColor(pure_hex, out.color.a);
            } else if (role == AdaptiveInkRole::Accent) {
                out.color = GlassAccentInk(accent, light_ink, worst_bg_y);
            }
            const float lifted_fg_y = out.color.a >= 0.99f
                ? tc::RelativeLuminance({out.color.r, out.color.g, out.color.b})
                : tc::RelativeLuminance(tc::SourceOver(st.worst_bg_for(light_ink), {out.color.r, out.color.g, out.color.b}, out.color.a));
            out.worst_wcag_cr = tc::ContrastRatio(lifted_fg_y, worst_bg_y);
        }

        // Quantized directional shadow (1/32 steps for glyph-cache friendliness) + cliff micro-halo.
        const bool cliff = (st.l_spread > 0.25f) && (out.worst_wcag_cr < 4.2f);
        if (cliff) {
            out.need_halo = true;
            const float ha = light_ink ? 0.44f : 0.34f;
            out.halo_color = light_ink ? D2D1_COLOR_F{0.02f, 0.03f, 0.05f, ha}
                                       : D2D1_COLOR_F{0.97f, 0.98f, 1.0f, ha};
        }
        if (cliff || out.worst_wcag_cr < 6.5f || st.l_spread > 0.16f) {
            const float raw_sa = light_ink
                ? std::clamp(0.28f + (6.5f - (std::min)(6.5f, out.worst_wcag_cr)) * 0.09f, 0.22f, 0.56f)
                : std::clamp(0.16f + (6.5f - (std::min)(6.5f, out.worst_wcag_cr)) * 0.06f, 0.14f, 0.38f);
            const float q_sa = std::round(raw_sa * 32.0f) / 32.0f;
            if (q_sa >= 0.03f) {
                out.need_shadow = true;
                out.shadow_offset_dip = light_ink ? 0.90f : 0.75f;
                out.shadow_color = light_ink ? D2D1_COLOR_F{0.0f, 0.0f, 0.0f, q_sa}
                                             : D2D1_COLOR_F{1.0f, 1.0f, 1.0f, q_sa};
            }
        }
        return out;
    }

    AdaptiveSurfaceMetrics ResolveSurface(D2D1_RECT_F rect_dip, D2D1_SIZE_F win_dip,
                                        bool parent_hint_light, float min_veil = 0.14f,
                                        float max_veil = 0.56f, float target_cr = 5.0f) const noexcept {
        namespace tc = desktop::render::text_contrast;
        AdaptiveSurfaceMetrics out{};
        min_veil = tc::Unit(min_veil);
        max_veil = (std::max)(min_veil, tc::Unit(max_veil));
        if (!valid_ || win_dip.width <= 1.0f || win_dip.height <= 1.0f ||
            rect_dip.right <= rect_dip.left || rect_dip.bottom <= rect_dip.top) {
            out.light_ink = parent_hint_light;
            out.recommended_veil_alpha = std::clamp(0.5f * (min_veil + max_veil), min_veil, max_veil);
            out.veil_color = MakeSurfaceVeilColor(parent_hint_light, out.recommended_veil_alpha);
            out.stroke_color = MakeSurfaceStrokeColor(parent_hint_light);
            return out;
        }

        RegionStats st = SampleRegionStats(rect_dip, win_dip, {0, 0, 0, 0}, parent_hint_light);
        const bool light_ink = DecideRegionPolarity(st, parent_hint_light);
        const D2D1_COLOR_F vc = TintGlass(
            light_ink ? D2D1_COLOR_F{0.070f, 0.085f, 0.120f, 1.0f}
                      : D2D1_COLOR_F{0.975f, 0.985f, 1.000f, 1.0f},
            light_ink);
        const uint32_t ink_argb = light_ink ? 0xFAFFFFFFu : 0xF50A0E16u;
        float veil = tc::SolveGlassVeilAlpha(
            st.samples, {vc.r, vc.g, vc.b}, ink_argb, 1.0f, min_veil, max_veil,
            (std::max)(min_veil, 0.36f), target_cr);
        if (st.l_spread > 0.28f) {
            const float worst_c = light_ink ? st.max_luma : st.min_luma;
            const float worst_veil = tc::SolveGlassVeilAlpha(
                tc::Fill({worst_c, worst_c, worst_c}), {vc.r, vc.g, vc.b}, ink_argb,
                1.0f, min_veil, max_veil, max_veil, target_cr);
            veil = (std::max)(veil, 0.72f * worst_veil + 0.28f * max_veil);
        }
        veil = std::clamp(veil, min_veil, max_veil);
        out.light_ink = light_ink;
        out.spread = st.l_spread;
        out.mean_luma = st.mean_luma;
        out.recommended_veil_alpha = veil;
        out.veil_color = {vc.r, vc.g, vc.b, veil};
        out.stroke_color = MakeSurfaceStrokeColor(light_ink);
        out.valid = true;
        return out;
    }

    static D2D1_COLOR_F MakeSurfaceVeilColor(bool light_ink, float alpha) noexcept {
        D2D1_COLOR_F c = TintGlass(
            light_ink ? D2D1_COLOR_F{0.070f, 0.085f, 0.120f, 1.0f}
                      : D2D1_COLOR_F{0.975f, 0.985f, 1.000f, 1.0f},
            light_ink);
        c.a = std::clamp(alpha, 0.0f, 1.0f);
        return c;
    }

    static D2D1_COLOR_F MakeSurfaceStrokeColor(bool light_ink) noexcept {
        return light_ink ? D2D1_COLOR_F{1.0f, 1.0f, 1.0f, 0.16f}
                         : D2D1_COLOR_F{0.05f, 0.08f, 0.14f, 0.14f};
    }

private:
    struct RegionStats {
        desktop::render::text_contrast::Samples samples{};
        float y_p10 = 0.25f;
        float y_p50 = 0.25f;
        float y_p90 = 0.25f;
        float l_spread = 0.0f;
        float mean_luma = 0.5f;
        float min_luma = 0.5f;
        float max_luma = 0.5f;
        desktop::render::text_contrast::Srgb light_worst_rgb{0.85f, 0.85f, 0.85f};
        desktop::render::text_contrast::Srgb dark_worst_rgb{0.15f, 0.15f, 0.15f};
        bool cell_vote_light = false;

        desktop::render::text_contrast::Srgb worst_bg_for(bool light_ink) const noexcept {
            return light_ink ? light_worst_rgb : dark_worst_rgb;
        }
    };

    desktop::render::text_contrast::Srgb SampleGridBilinear(float nx, float ny) const noexcept {
        namespace tc = desktop::render::text_contrast;
        const float fx = std::clamp(nx * float(kSide) - 0.5f, 0.0f, float(kSide - 1u));
        const float fy = std::clamp(ny * float(kSide) - 0.5f, 0.0f, float(kSide - 1u));
        const size_t x0 = size_t(fx), y0 = size_t(fy);
        const size_t x1 = (std::min)(x0 + 1u, kSide - 1u), y1 = (std::min)(y0 + 1u, kSide - 1u);
        const float tx = fx - x0, ty = fy - y0;
        const auto& a = smooth_rgb_[y0 * kSide + x0];
        const auto& b = smooth_rgb_[y0 * kSide + x1];
        const auto& c = smooth_rgb_[y1 * kSide + x0];
        const auto& d = smooth_rgb_[y1 * kSide + x1];
        auto bl = [&](float u, float v, float w, float z) noexcept {
            return tc::Unit((u + (v - u) * tx) * (1.0f - ty) + (w + (z - w) * tx) * ty);
        };
        return {bl(a.r, b.r, c.r, d.r), bl(a.g, b.g, c.g, d.g), bl(a.b, b.b, c.b, d.b)};
    }

    RegionStats SampleRegionStats(D2D1_RECT_F rect_dip, D2D1_SIZE_F win_dip,
                                  D2D1_COLOR_F container_fill, bool parent_hint_light) const noexcept {
        namespace tc = desktop::render::text_contrast;
        RegionStats st{};
        const float nx0 = std::clamp(rect_dip.left / win_dip.width, 0.0f, 1.0f);
        const float ny0 = std::clamp(rect_dip.top / win_dip.height, 0.0f, 1.0f);
        const float nx1 = std::clamp(rect_dip.right / win_dip.width, 0.0f, 1.0f);
        const float ny1 = std::clamp(rect_dip.bottom / win_dip.height, 0.0f, 1.0f);

        const float span_x = (std::max)(0.0f, nx1 - nx0) * float(kSide);
        const float span_y = (std::max)(0.0f, ny1 - ny0) * float(kSide);
        const size_t nx = std::clamp<size_t>(size_t(std::ceil((std::max)(4.0f, span_x * 1.5f))), 4u, 10u);
        const size_t ny = std::clamp<size_t>(size_t(std::ceil((std::max)(2.0f, span_y * 1.5f))), 2u, 6u);

        const tc::Srgb fill_rgb{tc::Unit(container_fill.r), tc::Unit(container_fill.g), tc::Unit(container_fill.b)};
        const float fill_a = tc::Unit(container_fill.a);

        std::array<float, tc::kMaxSamples> ys{};
        double lsum = 0.0;
        st.min_luma = 1.0f;
        st.max_luma = 0.0f;
        float best_hi_y = -1.0f, best_lo_y = 2.0f;
        int vote_light = 0, vote_total = 0;

        for (size_t iy = 0; iy < ny && st.samples.count < tc::kMaxSamples; ++iy) {
            const float cy = ny0 + (ny1 - ny0) * ((float(iy) + 0.5f) / float(ny));
            const size_t cell_y = (std::min)(kSide - 1u, size_t(std::clamp(cy, 0.0f, 0.9999f) * float(kSide)));
            for (size_t ix = 0; ix < nx && st.samples.count < tc::kMaxSamples; ++ix) {
                const float cx = nx0 + (nx1 - nx0) * ((float(ix) + 0.5f) / float(nx));
                const size_t cell_x = (std::min)(kSide - 1u, size_t(std::clamp(cx, 0.0f, 0.9999f) * float(kSide)));
                tc::Srgb c = SampleGridBilinear(cx, cy);
                if (fill_a > 0.002f) c = tc::SourceOver(c, fill_rgb, fill_a);
                const float y_lin = tc::RelativeLuminance(c);
                const float pl = tc::PerceivedLuma(c);
                st.samples.colors[st.samples.count] = c;
                ys[st.samples.count] = y_lin;
                ++st.samples.count;
                lsum += pl;
                st.min_luma = (std::min)(st.min_luma, pl);
                st.max_luma = (std::max)(st.max_luma, pl);
                if (y_lin > best_hi_y) { best_hi_y = y_lin; st.light_worst_rgb = c; }
                if (y_lin < best_lo_y) { best_lo_y = y_lin; st.dark_worst_rgb = c; }
                if (cell_light_[cell_y * kSide + cell_x]) ++vote_light;
                ++vote_total;
            }
        }
        const ptrdiff_t n = ptrdiff_t(st.samples.count);
        if (n == 0) {
            st.cell_vote_light = parent_hint_light;
            return st;
        }
        auto kth = [&](int pct) {
            const ptrdiff_t k = (n > 1) ? ((n - 1) * pct) / 100 : 0;
            std::nth_element(ys.begin(), ys.begin() + k, ys.begin() + n);
            return ys[size_t(k)];
        };
        st.y_p10 = kth(10);
        st.y_p50 = kth(50);
        st.y_p90 = kth(90);
        st.l_spread = (std::max)(0.0f, std::cbrt(std::clamp(st.y_p90, 0.0f, 1.0f)) - std::cbrt(std::clamp(st.y_p10, 0.0f, 1.0f)));
        st.mean_luma = float(lsum / double(n));
        if (fill_a <= 0.15f && vote_total > 0) {
            st.cell_vote_light = (vote_light * 2 == vote_total) ? parent_hint_light : (vote_light * 2 > vote_total);
        } else {
            st.cell_vote_light = (ApcaLightInkScore(st.y_p50) >= ApcaDarkInkScore(st.y_p50));
        }
        return st;
    }

    static bool DecideRegionPolarity(const RegionStats& st, bool parent_hint_light) noexcept {
        namespace tc = desktop::render::text_contrast;
        const float score_light = 0.60f * ApcaLightInkScore(st.y_p50) + 0.40f * ApcaLightInkScore(st.y_p90);
        const float score_dark = 0.60f * ApcaDarkInkScore(st.y_p50) + 0.40f * ApcaDarkInkScore(st.y_p10);
        const float cr_light = tc::ContrastRatio(st.y_p90, 0.985f);
        const float cr_dark = tc::ContrastRatio(st.y_p10, 0.0055f);

        bool light = false;
        if (std::fabs(score_light - score_dark) < 0.08f) {
            light = st.cell_vote_light;
            if ((light ? cr_light : cr_dark) < 3.5f && (light ? cr_dark > cr_light : cr_light > cr_dark)) {
                light = !light;
            }
        } else {
            light = score_light > score_dark;
            if (light && cr_light < 3.2f && cr_dark > cr_light + 1.0f) light = false;
            else if (!light && cr_dark < 3.2f && cr_light > cr_dark + 1.0f) light = true;
        }
        (void)parent_hint_light;
        return light;
    }

    static D2D1_COLOR_F SynthesizeInkColor(AdaptiveInkRole role, bool light_ink,
                                           D2D1_COLOR_F accent, float spread, float bg_y) noexcept {
        const float boost = std::clamp((spread - 0.12f) / 0.25f, 0.0f, 1.0f);
        switch (role) {
        case AdaptiveInkRole::Primary:
            return light_ink ? HexColor(0xFFFFFFu, 0.99f) : HexColor(0x0A0E16u, 0.97f);
        case AdaptiveInkRole::Secondary:
            return light_ink ? HexColor(0xF0F5FDu, 0.88f + 0.07f * boost)
                             : HexColor(0x111824u, 0.86f + 0.08f * boost);
        case AdaptiveInkRole::Faint:
            return light_ink ? HexColor(0xDCE6F6u, 0.78f + 0.12f * boost)
                             : HexColor(0x1B2434u, 0.76f + 0.12f * boost);
        case AdaptiveInkRole::Accent:
            return GlassAccentInk(accent, light_ink, bg_y);
        }
        return light_ink ? HexColor(0xFFFFFFu, 0.99f) : HexColor(0x0A0E16u, 0.97f);
    }

    bool valid_ = false;
    uint64_t last_tick_ms_ = 0;
    std::array<desktop::render::text_contrast::Srgb, kCells> smooth_rgb_{};
    std::array<float, kCells> cell_y_{};
    std::array<float, kCells> cell_l_{};
    std::array<bool, kCells> cell_light_{};
};

} // namespace pulse::ui
