#pragma once
#include "host/render/tile_liquid_glass.h"
#include "window_glass_backdrop.h"
#include "window_glass_settings.h"
#include <d2d1effects.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace pulse::ui {

using GlassPanelBounds = std::array<D2D1_RECT_F, 2>;

// Computes the 1/4-resolution Gaussian blur standard deviation (in quarter-res pixels)
// for generating `frost_bmp` (Input 1 of tile_liquid_glass.hlsl).
// Default preset 5 ("清透水滴") melts dense background text into clean luminous bokeh
// (~9.4 DIP equivalent) while keeping ultra-clear transparency; Balanced (1),
// Frosted Velvet (3), and custom frost sliders scale progressively deeper.
inline float WindowGlassQuarterBlurSigma(const WindowGlassSettings& settings, float scale) noexcept {
    auto s = settings;
    s.Normalize();
    const float safe_scale = std::clamp(scale, 0.75f, 2.5f);
    const float frost_norm = std::clamp(static_cast<float>(s.frost) / 100.0f, 0.0f, 1.0f);
    float quarter_dip = 2.35f + 3.20f * frost_norm;
    if (!s.custom) {
        switch (s.preset) {
        case 2: // Prism droplet: crispest crystal optical glass
            quarter_dip = 1.85f;
            break;
        case 1: // Balanced Tahoe: creamy balanced frost
            quarter_dip = 3.60f;
            break;
        case 3: // GoldenGateFrost (velvet frosted): deep soft frost
            quarter_dip = 5.20f;
            break;
        case 5: // Default Ultra-Clear Crystal Liquid Glass ("清透水滴")
        default:
            quarter_dip = 2.35f;
            break;
        }
    } else {
        // Custom frost slider 0..100 spans smoothly from ultra-clear crystal (~7.2 DIP) to deep velvet (~23 DIP).
        quarter_dip = 1.80f + 3.90f * frost_norm;
    }
    return std::clamp(quarter_dip * safe_scale, 1.0f, 14.0f);
}

// Builds base Tahoe optical parameters in DIPs (never pre-multiplied by scale;
// DrawTile receives true `dip_scale = scale` so HLSL `px`, `frost_mix`, bezel,
// refraction displacement, and Fresnel rim strokes are all DPI-accurate).
inline desktop::render::TileGlassConfig WindowTileGlassConfig(const WindowGlassSettings& settings,
                                                              float /*scale*/,
                                                              bool dark) noexcept {
    auto s = settings;
    s.Normalize();
    desktop::model::BeautifySettings optics{};
    desktop::model::ApplyGlassPreset(static_cast<uint8_t>(s.preset), optics);
    optics.dark_mode = dark;
    optics.card_opacity_percent = static_cast<uint8_t>(std::clamp(s.opacity, 0, 100));
    if (s.custom) {
        optics.glass_reference = false;
        optics.glass_preset = 4;
        optics.glass_thickness = static_cast<uint8_t>(s.thickness);
        optics.glass_ior_x100 = static_cast<uint16_t>(std::lround(s.ior * 100.0));
        optics.glass_dispersion = static_cast<uint8_t>(s.dispersion);
        optics.glass_glare = static_cast<uint8_t>(s.glare);
        optics.glass_frost = static_cast<uint8_t>(s.frost);
    }

    auto config = desktop::render::MakeTileGlassConfig(optics, 10.0f);
    config.enable_drop_shadow = false;
    // NEVER kill blur with sharp_sampling: every Liquid Glass preset must deliver
    // genuine optical crystal softening + convex bezel refraction via 1/4-res frost_bmp.
    config.sharp_sampling = false;
    config.dark_appearance = dark;
    config.enable_surface_rim = true;

    const float frost_norm = std::clamp(static_cast<float>(s.frost) / 100.0f, 0.0f, 1.0f);
    const float op_norm = std::clamp(static_cast<float>(s.opacity) / 100.0f, 0.0f, 1.0f);
    const float ft = WindowGlassFrostTier(s);

    if (!s.custom) {
        // Keep frost_amount < 0.30 on Clear/Balanced/Prism presets so tile_liquid_glass.hlsl
        // activates the radiant `clear_style` dual-ring Fresnel specular rim (matching Pulse's
        // desktop organizer Clear Liquid Glass), while `min_blur_dip` drives silky optical
        // softening (`frost_mix = saturate((sigma - 2.6*px)/(7.5*px))`).
        switch (s.preset) {
        case 2: // Prism droplet: strongest Snell refraction + vivid RGB prism + crystal glare
            config.min_blur_dip = 4.6f;
            config.frost_amount = 0.13f;
            config.bezel_min_dip = 8.0f;
            config.bezel_max_dip = 30.0f;
            config.max_displacement_dip = 62.0f;
            config.refraction_strength = 0.94f;
            config.chromatic_spread = 0.175f;
            config.enable_chromatic_aberration = true;
            config.vibrancy = 1.88f;
            config.rim_intensity = 1.32f;
            break;
        case 1: // Balanced Tahoe: noticeably creamier medium frost
            config.min_blur_dip = 8.4f;
            config.frost_amount = 0.25f;
            config.bezel_min_dip = 6.5f;
            config.bezel_max_dip = 24.0f;
            config.max_displacement_dip = 48.0f;
            config.refraction_strength = 0.78f;
            config.chromatic_spread = 0.11f;
            config.enable_chromatic_aberration = true;
            config.vibrancy = 1.80f;
            config.rim_intensity = 1.18f;
            break;
        case 3: // GoldenGateFrost (velvet frosted): deep frosted glass
            config.min_blur_dip = 11.8f;
            config.frost_amount = 0.58f;
            config.bezel_min_dip = 6.0f;
            config.bezel_max_dip = 22.0f;
            config.max_displacement_dip = 40.0f;
            config.refraction_strength = 0.66f;
            config.chromatic_spread = 0.09f;
            config.enable_chromatic_aberration = true;
            config.vibrancy = 1.76f;
            config.rim_intensity = 1.06f;
            break;
        case 5: // Default Ultra-Clear Crystal Liquid Glass ("清透水滴")
        default:
            config.min_blur_dip = 5.8f;
            config.frost_amount = 0.16f;
            config.bezel_min_dip = 7.0f;
            config.bezel_max_dip = 26.0f;
            config.max_displacement_dip = 54.0f;
            config.refraction_strength = 0.86f;
            config.chromatic_spread = 0.115f;
            config.enable_chromatic_aberration = true;
            config.vibrancy = 1.82f;
            config.rim_intensity = 1.28f;
            break;
        }
    } else {
        config.min_blur_dip = 4.2f + 8.4f * frost_norm;
        // Keep custom frost < 45% in radiant clear_style rim; higher frost enters velvet mode.
        config.frost_amount = frost_norm < 0.45f
            ? (0.12f + 0.34f * frost_norm)
            : std::clamp(0.30f + 0.68f * (frost_norm - 0.45f) / 0.55f, 0.30f, 0.98f);
        config.vibrancy = std::clamp(1.72f + 0.16f * (1.0f - frost_norm), 1.64f, 1.90f);
        config.bezel_min_dip = 6.0f;
        config.bezel_max_dip = std::clamp(config.bezel_max_dip, 10.0f, 36.0f);
        config.max_displacement_dip = std::clamp(28.0f + static_cast<float>(s.thickness) * 0.92f, 24.0f, 64.0f);
        config.rim_intensity = std::clamp(config.rim_intensity * 1.24f, 0.0f, 1.36f);
        config.enable_chromatic_aberration = config.chromatic_spread > 0.001f;
    }

    // Coherent default veil tint (overridden by zone metrics in Shell/Panel builders).
    const auto shell_r = WindowGlassShellVeilRange(s);
    const float op_scale = (op_norm <= 0.60f)
        ? (0.40f + 0.60f * (op_norm / 0.60f))
        : (1.00f + 0.36f * ((op_norm - 0.60f) / 0.40f));
    const float high_op = (op_norm > 0.60f) ? ((op_norm - 0.60f) / 0.40f) : 0.0f;
    const float base_alpha = std::clamp(shell_r.min_veil * op_scale + high_op * 0.28f, 0.04f, 0.72f);
    config.tint = dark
        ? TintGlass(D2D1::ColorF(0.078f, 0.090f, 0.122f, base_alpha), true)
        : TintGlass(D2D1::ColorF(0.985f, 0.992f, 1.000f, base_alpha), false);
    config.white_veil_alpha = dark ? 0.0f : ((0.075f + 0.045f * ft) * (0.70f + 0.30f * op_norm));
    config.dither_noise_alpha = 0.020f;
    return config;
}

// L0 Full-Window Liquid Glass Shell configuration: airy crystal glass with
// outer-perimeter convex Snell bezel refraction, gleaming Fresnel rim, and coupled veil.
inline desktop::render::TileGlassConfig WindowTileGlassShellConfig(
    const WindowGlassSettings& settings,
    const GlassBackdropZoneMetrics& metrics) noexcept {
    auto config = WindowTileGlassConfig(settings, 1.0f, metrics.light_ink);
    const float ft = WindowGlassFrostTier(settings);
    config.corner_radius_dip = 8.0f;
    config.dark_appearance = metrics.light_ink;
    config.tint = metrics.VeilTintColor();
    // Crisp crystal ice highlight on light polarity; strictly 0.0 on dark polarity.
    config.white_veil_alpha = metrics.light_ink ? 0.0f : ((0.075f + 0.045f * ft) * (1.0f - metrics.dark_t));
    config.dither_noise_alpha = 0.020f;
    config.enable_drop_shadow = false;
    config.enable_surface_rim = true;
    return config;
}

// L1 Elevated Floating Card (Details, elevated chrome) or L2 Crystal/Frosted Reading Pane (File List, Settings).
inline desktop::render::TileGlassConfig WindowTileGlassPanelConfig(
    const WindowGlassSettings& settings,
    const GlassBackdropZoneMetrics& metrics,
    const GlassPanelSpec& spec) noexcept {
    const GlassPanelSpec resolved = ResolveGlassPanelSpec(spec, settings);
    const float ft = WindowGlassFrostTier(settings);
    auto config = WindowTileGlassConfig(settings, 1.0f, metrics.light_ink);
    config.corner_radius_dip = std::max(0.0f, resolved.radius_dip);
    config.dark_appearance = metrics.light_ink;
    config.tint = metrics.VeilTintColor();
    config.dither_noise_alpha = 0.020f;
    config.min_blur_dip = config.min_blur_dip + std::max(0.0f, resolved.extra_blur_dip);

    if (resolved.bezel_scale <= 0.01f) {
        // L2 Crystal/Frosted Reading Pane: gentle optical softening in default Clear tier
        // (~7 DIP total, airy low veil), ZERO interior lens distortion, gleaming Fresnel edge.
        config.refraction_strength = 0.0f;
        config.max_displacement_dip = 0.0f;
        config.bezel_min_dip = 1.0f;
        config.bezel_max_dip = 1.0f;
        config.enable_chromatic_aberration = false;
        config.chromatic_spread = 0.0f;
        config.vibrancy = 1.68f - 0.12f * ft;
        // Preserve clear_style rim on Clear/Balanced presets so the L2 edge gleams cleanly.
        if (config.frost_amount < 0.30f) {
            config.frost_amount = std::min(0.24f, config.frost_amount + 0.05f);
        }
        config.white_veil_alpha = metrics.light_ink ? 0.0f : ((0.065f + 0.045f * ft) * (1.0f - metrics.dark_t));
        config.enable_drop_shadow = false;
        config.enable_surface_rim = resolved.draw_rim;
        config.rim_intensity = resolved.draw_rim ? (config.rim_intensity * (0.86f - 0.14f * ft)) : 0.0f;
    } else {
        // L1 Elevated Floating Glass Panel: sculpted crystal bezel refraction,
        // gleaming Fresnel specular rim, crisp ice highlight on light polarity, airy drop shadow.
        const float bs = std::clamp(resolved.bezel_scale, 0.10f, 1.50f);
        config.bezel_min_dip = std::max(5.0f, config.bezel_min_dip * bs);
        config.bezel_max_dip = std::clamp(config.bezel_max_dip * bs, 12.0f, 26.0f);
        config.max_displacement_dip = std::clamp(config.max_displacement_dip * bs, 22.0f, 48.0f);
        config.chromatic_spread = config.chromatic_spread * std::min(1.0f, bs);
        config.enable_chromatic_aberration = (config.chromatic_spread > 0.001f);
        config.vibrancy = std::clamp(config.vibrancy + 0.04f, 1.68f, 1.90f);
        // Keep frost_amount < 0.30 for radiant clear_style rim when base preset is Clear/Balanced.
        if (config.frost_amount < 0.30f) {
            config.frost_amount = std::min(0.24f, config.frost_amount + 0.04f);
        }
        config.white_veil_alpha = metrics.light_ink
            ? 0.0f
            : (((metrics.mixed ? 0.10f : 0.08f) + 0.05f * ft) * (1.0f - metrics.dark_t));
        config.enable_drop_shadow = resolved.elevated;
        config.shadow_blur_dip = 18.0f;
        config.shadow_offset_y_dip = 8.0f;
        config.shadow_opacity = metrics.light_ink ? 0.38f : 0.22f;
        config.enable_surface_rim = resolved.draw_rim;
        config.rim_intensity = resolved.draw_rim ? std::min(1.34f, config.rim_intensity * 1.05f) : 0.0f;
    }
    return config;
}

// Computes normalized light origin (lx, ly in [0,1]) from settings.angle and optional cursor position.
inline void ComputeGlassLightOrigin(const WindowGlassSettings& settings,
                                    POINT client_origin,
                                    const D2D1_RECT_F& bounds_px,
                                    bool allow_pointer,
                                    float& lx,
                                    float& ly) noexcept {
    lx = -1.0f;
    ly = -1.0f;
    const float width = bounds_px.right - bounds_px.left;
    const float height = bounds_px.bottom - bounds_px.top;
    if (width <= 1.0f || height <= 1.0f) return;
    if (settings.angle != -45) {
        const float radians = static_cast<float>(settings.angle - 90) * 0.01745329252f;
        const float radius = 0.48f * std::min(width, height);
        lx = 0.5f + radius * std::cos(radians) / width;
        ly = 0.5f + radius * std::sin(radians) / height;
    }
    POINT pointer{};
    if (allow_pointer && settings.pointer && GetCursorPos(&pointer)) {
        const float x = static_cast<float>(pointer.x - client_origin.x) - bounds_px.left;
        const float y = static_cast<float>(pointer.y - client_origin.y) - bounds_px.top;
        if (x >= 0.0f && x < width && y >= 0.0f && y < height) {
            lx = x / width;
            ly = y / height;
        }
    }
}

// Grow-only 1/4-resolution Gaussian frost baker + 16x16 luma grid sampler shared
// by BOTH live WindowRefractedUnderlay and static WindowGlassPlate.
class WindowGlassFrostCache {
public:
    struct FrostResult {
        ID2D1Bitmap1* bitmap = nullptr;
        uint32_t width = 0;
        uint32_t height = 0;
    };

    void Reset() noexcept {
        bake_dc_.Reset();
        scale_fx_.Reset();
        blur_fx_.Reset();
        frost_bmp_.Reset();
        grid_rt_.Reset();
        grid_cpu_.Reset();
        grid_tex_.Reset();
        for (auto& s : d3d_stage_) s.Reset();
        bound_device_ = nullptr;
        bound_gpu_ = nullptr;
        frost_alloc_w_ = frost_alloc_h_ = 0;
        frost_w_ = frost_h_ = 0;
        last_source_ = nullptr;
        last_src_w_ = last_src_h_ = 0;
        last_source_gen_ = 0;
        last_sigma_ = -1.0f;
        stage_pending_ = false;
        stage_slot_ = 0;
        grid_rt_from_d3d_ = false;
        last_readback_tick_ = 0;
        last_luma_gen_ = 0;
        last_luma_crop_ = {};
        prev_seen_source_gen_ = 0;
        last_gen_change_tick_ = 0;
        live_stream_active_ = false;
    }

    uint64_t BakeCount() const noexcept { return bake_count_; }
    uint32_t AllocWidth() const noexcept { return frost_alloc_w_; }
    bool LumaPending(uint64_t serial) const noexcept { return stage_pending_ || last_luma_gen_ != serial; }
    uint32_t AllocHeight() const noexcept { return frost_alloc_h_; }

    // Shrinks oversized grow-only frost_bmp_ when allocated area exceeds 1.5x the required
    // 1/4-resolution target area (e.g. after restoring from 4K maximized to a smaller window).
    void TrimCaches(uint32_t target_w, uint32_t target_h) noexcept {
        if (!frost_bmp_) return;
        if (target_w == 0 || target_h == 0) {
            frost_bmp_.Reset();
            frost_alloc_w_ = frost_alloc_h_ = 0;
            frost_w_ = frost_h_ = 0;
            last_source_ = nullptr;
            last_source_gen_ = 0;
            return;
        }
        const uint32_t req_qw = std::max(16u, (target_w + 3u) / 4u);
        const uint32_t req_qh = std::max(16u, (target_h + 3u) / 4u);
        const uint64_t alloc_area = static_cast<uint64_t>(frost_alloc_w_) * frost_alloc_h_;
        const uint64_t req_area = static_cast<uint64_t>(req_qw) * req_qh;
        if (alloc_area * 2u > req_area * 3u) {
            frost_bmp_.Reset();
            frost_alloc_w_ = frost_alloc_h_ = 0;
            frost_w_ = frost_h_ = 0;
            last_source_ = nullptr;
            last_source_gen_ = 0;
        }
    }

    // Generates or reuses a 1/4-resolution Gaussian-blurred frost_bmp from `source`.
    // When `force_rebake == false` (static wallpaper or live underlay with monotonic
    // `source_gen`), skips Scale + GaussianBlur GPU passes whenever source, size,
    // sigma, and `source_gen` match.
    FrostResult Bake(ID2D1DeviceContext* dc,
                     ID2D1Bitmap1* source,
                     float sigma_quarter,
                     bool force_rebake,
                     uint64_t source_gen = 0) noexcept {
        if (!dc || !source) return {};
        const auto sz = source->GetPixelSize();
        if (sz.width == 0 || sz.height == 0) return {};

        Microsoft::WRL::ComPtr<ID2D1Device> dev;
        dc->GetDevice(&dev);
        if (!dev) return {};
        if (dev.Get() != bound_device_) {
            Reset();
            bound_device_ = dev.Get();
        }

        const uint32_t qw = std::max(16u, (sz.width + 3u) / 4u);
        const uint32_t qh = std::max(16u, (sz.height + 3u) / 4u);
        const float clamped_sigma = std::clamp(sigma_quarter, 1.0f, 16.0f);

        if (!force_rebake && frost_bmp_ && last_source_ == source &&
            last_src_w_ == sz.width && last_src_h_ == sz.height &&
            frost_w_ == qw && frost_h_ == qh &&
            std::fabs(last_sigma_ - clamped_sigma) < 0.05f &&
            (source_gen == 0 || last_source_gen_ == source_gen)) {
            return {frost_bmp_.Get(), frost_w_, frost_h_};
        }

        if (!bake_dc_) {
            if (FAILED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &bake_dc_)) || !bake_dc_) {
                return {};
            }
        }

        // Grow-only allocation avoids texture thrashing during live window resize.
        if (!frost_bmp_ || qw > frost_alloc_w_ || qh > frost_alloc_h_) {
            frost_bmp_.Reset();
            const uint32_t alloc_w = std::max(qw, frost_alloc_w_);
            const uint32_t alloc_h = std::max(qh, frost_alloc_h_);
            const auto props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_TARGET,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            if (FAILED(bake_dc_->CreateBitmap(D2D1::SizeU(alloc_w, alloc_h), nullptr, 0, &props, &frost_bmp_)) || !frost_bmp_) {
                frost_alloc_w_ = frost_alloc_h_ = 0;
                return {};
            }
            frost_alloc_w_ = alloc_w;
            frost_alloc_h_ = alloc_h;
        }

        if (!scale_fx_) {
            if (FAILED(bake_dc_->CreateEffect(CLSID_D2D1Scale, &scale_fx_)) || !scale_fx_) return {};
            scale_fx_->SetValue(D2D1_SCALE_PROP_INTERPOLATION_MODE, D2D1_SCALE_INTERPOLATION_MODE_LINEAR);
            scale_fx_->SetValue(D2D1_SCALE_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
        }
        if (!blur_fx_) {
            if (FAILED(bake_dc_->CreateEffect(CLSID_D2D1GaussianBlur, &blur_fx_)) || !blur_fx_) return {};
            blur_fx_->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_SPEED);
            blur_fx_->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
        }

        scale_fx_->SetInput(0, source);
        scale_fx_->SetValue(D2D1_SCALE_PROP_SCALE, D2D1::Vector2F(
            static_cast<float>(qw) / static_cast<float>(sz.width),
            static_cast<float>(qh) / static_cast<float>(sz.height)));
        Microsoft::WRL::ComPtr<ID2D1Image> scaled_out;
        scale_fx_->GetOutput(&scaled_out);
        blur_fx_->SetInput(0, scaled_out.Get());
        blur_fx_->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, clamped_sigma);

        bake_dc_->SetTarget(frost_bmp_.Get());
        bake_dc_->SetDpi(96.0f, 96.0f);
        bake_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
        bake_dc_->BeginDraw();
        bake_dc_->DrawImage(
            blur_fx_.Get(),
            D2D1::Point2F(0.0f, 0.0f),
            D2D1::RectF(0.0f, 0.0f, static_cast<float>(qw), static_cast<float>(qh)),
            D2D1_INTERPOLATION_MODE_LINEAR,
            D2D1_COMPOSITE_MODE_SOURCE_COPY);
        const HRESULT hr = bake_dc_->EndDraw();
        bake_dc_->SetTarget(nullptr);
        scale_fx_->SetInput(0, nullptr);
        blur_fx_->SetInput(0, nullptr);
        if (FAILED(hr)) return {};

        frost_w_ = qw;
        frost_h_ = qh;
        last_source_ = source;
        last_src_w_ = sz.width;
        last_src_h_ = sz.height;
        last_source_gen_ = source_gen;
        last_sigma_ = clamped_sigma;
        ++bake_count_;
        return {frost_bmp_.Get(), frost_w_, frost_h_};
    }

    // Downsamples the visible window sub-region of `frost_bmp_` into a 16x16 texture
    // and updates `grid`. Unifies frame 1 and steady-state readback onto `grid_tex_ + d3d_stage_[2]`
    // when `gpu != nullptr` (eliminating `grid_cpu_` and frame-2 target rebuild), gates live
    // async readback to `source_gen != last_luma_gen_ && elapsed >= 80ms` (~12Hz), and avoids
    // redundant PostMessageW double-redraws during active video streams.
    void SampleLumaGrid(WindowGlassLumaGrid& grid,
                        const D2D1_RECT_F& frost_crop_px,
                        bool async_live,
                        ID3D11Device* gpu = nullptr,
                        HWND notify_hwnd = nullptr,
                        UINT frame_msg = 0,
                        uint64_t source_gen = 0) noexcept {
        if (!bake_dc_ || !frost_bmp_ || frost_w_ == 0 || frost_h_ == 0) return;

        D2D1_RECT_F src_rect = D2D1::RectF(
            std::clamp(frost_crop_px.left, 0.0f, static_cast<float>(frost_w_)),
            std::clamp(frost_crop_px.top, 0.0f, static_cast<float>(frost_h_)),
            std::clamp(frost_crop_px.right, 0.0f, static_cast<float>(frost_w_)),
            std::clamp(frost_crop_px.bottom, 0.0f, static_cast<float>(frost_h_)));
        if (src_rect.right <= src_rect.left + 0.5f || src_rect.bottom <= src_rect.top + 0.5f) {
            src_rect = D2D1::RectF(0.0f, 0.0f, static_cast<float>(frost_w_), static_cast<float>(frost_h_));
        }

        const uint64_t now = GetTickCount64();
        if (source_gen != 0 && source_gen != prev_seen_source_gen_) {
            live_stream_active_ = (last_gen_change_tick_ != 0 && (now - last_gen_change_tick_) < 120u);
            last_gen_change_tick_ = now;
            prev_seen_source_gen_ = source_gen;
        } else if (last_gen_change_tick_ != 0 && (now - last_gen_change_tick_) >= 180u) {
            live_stream_active_ = false;
        }

        const bool crop_changed =
            std::fabs(src_rect.left - last_luma_crop_.left) > 0.5f ||
            std::fabs(src_rect.top - last_luma_crop_.top) > 0.5f ||
            std::fabs(src_rect.right - last_luma_crop_.right) > 0.5f ||
            std::fabs(src_rect.bottom - last_luma_crop_.bottom) > 0.5f;
        const bool gen_changed = (source_gen == 0) || (source_gen != last_luma_gen_);

        constexpr uint32_t kSide = static_cast<uint32_t>(WindowGlassLumaGrid::kGridSide);

        // Unified D3D11 staging path (both frame 1 sync and frame 2+ async DO_NOT_WAIT).
        if (gpu) {
            if (gpu != bound_gpu_ || !grid_rt_from_d3d_) {
                grid_rt_.Reset();
                grid_cpu_.Reset();
                grid_tex_.Reset();
                for (auto& s : d3d_stage_) s.Reset();
                stage_pending_ = false;
                grid_rt_from_d3d_ = false;
                bound_gpu_ = gpu;
            }
            if (!grid_tex_ || !grid_rt_ || !d3d_stage_[0] || !d3d_stage_[1]) {
                D3D11_TEXTURE2D_DESC td{};
                td.Width = kSide;
                td.Height = kSide;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                td.SampleDesc.Count = 1;
                td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                if (SUCCEEDED(gpu->CreateTexture2D(&td, nullptr, &grid_tex_)) && grid_tex_) {
                    Microsoft::WRL::ComPtr<IDXGISurface> surf;
                    const auto bp = D2D1::BitmapProperties1(
                        D2D1_BITMAP_OPTIONS_TARGET,
                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                        96.0f, 96.0f);
                    if (SUCCEEDED(grid_tex_.As(&surf)) &&
                        SUCCEEDED(bake_dc_->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &grid_rt_)) &&
                        grid_rt_) {
                        grid_rt_from_d3d_ = true;
                    }
                }
                D3D11_TEXTURE2D_DESC sd{};
                sd.Width = kSide;
                sd.Height = kSide;
                sd.MipLevels = 1;
                sd.ArraySize = 1;
                sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                sd.SampleDesc.Count = 1;
                sd.Usage = D3D11_USAGE_STAGING;
                sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                gpu->CreateTexture2D(&sd, nullptr, &d3d_stage_[0]);
                gpu->CreateTexture2D(&sd, nullptr, &d3d_stage_[1]);
            }

            if (grid_tex_ && grid_rt_ && d3d_stage_[0] && d3d_stage_[1]) {
                Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
                gpu->GetImmediateContext(&ctx);
                if (ctx) {
                    const auto draw_16x16 = [&]() noexcept -> bool {
                        bake_dc_->SetTarget(grid_rt_.Get());
                        bake_dc_->SetDpi(96.0f, 96.0f);
                        bake_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
                        bake_dc_->BeginDraw();
                        bake_dc_->DrawBitmap(
                            frost_bmp_.Get(),
                            D2D1::RectF(0.0f, 0.0f, static_cast<float>(kSide), static_cast<float>(kSide)),
                            1.0f, D2D1_INTERPOLATION_MODE_LINEAR, &src_rect);
                        const HRESULT hr = bake_dc_->EndDraw();
                        bake_dc_->SetTarget(nullptr);
                        return SUCCEEDED(hr);
                    };

                    // Frame 1 (or non-live static path): synchronous 1-shot readback on d3d_stage_[0]
                    // so frame 1 immediately has accurate adaptive ink with zero flash.
                    if (!async_live || !grid.Valid()) {
                        stage_pending_ = false;
                        if (draw_16x16()) {
                            ctx->CopyResource(d3d_stage_[0].Get(), grid_tex_.Get());
                            D3D11_MAPPED_SUBRESOURCE map{};
                            if (SUCCEEDED(ctx->Map(d3d_stage_[0].Get(), 0, D3D11_MAP_READ, 0, &map))) {
                                grid.UpdateGridPbgra16x16(static_cast<const uint8_t*>(map.pData), map.RowPitch);
                                ctx->Unmap(d3d_stage_[0].Get(), 0);
                                last_readback_tick_ = now;
                                last_luma_gen_ = source_gen;
                                last_luma_crop_ = src_rect;
                            }
                        }
                        return;
                    }

                    // Steady-state live path: harvest completed async readback (zero GPU stall).
                    if (stage_pending_) {
                        D3D11_MAPPED_SUBRESOURCE map{};
                        if (SUCCEEDED(ctx->Map(d3d_stage_[stage_slot_].Get(), 0, D3D11_MAP_READ,
                                               D3D11_MAP_FLAG_DO_NOT_WAIT, &map))) {
                            const bool shifted = grid.UpdateGridPbgra16x16(
                                static_cast<const uint8_t*>(map.pData), map.RowPitch);
                            ctx->Unmap(d3d_stage_[stage_slot_].Get(), 0);
                            stage_pending_ = false;
                            // Grid is updated IN-PLACE before L0/L1/L2 and foreground draw on this frame.
                            // Avoid double-redraw PostMessageW storms during live video; only nudge if
                            // no live stream is active and a smoother still needs to finish converging.
                            if (shifted && !live_stream_active_ && grid.HasUnconvergedPolarity() &&
                                notify_hwnd && frame_msg) {
                                PostMessageW(notify_hwnd, frame_msg, 0, 0);
                            }
                        }
                    }

                    // Kick off next async 16x16 readback only when source/crop changed AND >= 80ms (~12Hz).
                    if (!stage_pending_ && (gen_changed || crop_changed) && (now - last_readback_tick_ >= 80u)) {
                        if (draw_16x16()) {
                            stage_slot_ ^= 1u;
                            ctx->CopyResource(d3d_stage_[stage_slot_].Get(), grid_tex_.Get());
                            stage_pending_ = true;
                            last_readback_tick_ = now;
                            last_luma_gen_ = source_gen;
                            last_luma_crop_ = src_rect;
                        }
                    }
                    return;
                }
            }
        }

        // D2D CPU-read fallback when `gpu == nullptr` (e.g. static WindowGlassPlate or unit tests).
        if (async_live && grid.Valid() && ((!gen_changed && !crop_changed) || (now - last_readback_tick_ < 100u))) {
            return;
        }
        if (grid_rt_from_d3d_) {
            grid_rt_.Reset();
            grid_rt_from_d3d_ = false;
        }
        if (!grid_rt_) {
            const auto bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_TARGET,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            if (FAILED(bake_dc_->CreateBitmap(D2D1::SizeU(kSide, kSide), nullptr, 0, &bp, &grid_rt_)) || !grid_rt_) {
                return;
            }
        }
        if (!grid_cpu_) {
            const auto cp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            if (FAILED(bake_dc_->CreateBitmap(D2D1::SizeU(kSide, kSide), nullptr, 0, &cp, &grid_cpu_)) || !grid_cpu_) {
                return;
            }
        }

        bake_dc_->SetTarget(grid_rt_.Get());
        bake_dc_->SetDpi(96.0f, 96.0f);
        bake_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
        bake_dc_->BeginDraw();
        bake_dc_->DrawBitmap(
            frost_bmp_.Get(),
            D2D1::RectF(0.0f, 0.0f, static_cast<float>(kSide), static_cast<float>(kSide)),
            1.0f, D2D1_INTERPOLATION_MODE_LINEAR, &src_rect);
        const HRESULT hr = bake_dc_->EndDraw();
        bake_dc_->SetTarget(nullptr);
        if (FAILED(hr)) return;

        if (SUCCEEDED(grid_cpu_->CopyFromBitmap(nullptr, grid_rt_.Get(), nullptr))) {
            D2D1_MAPPED_RECT mapped{};
            if (SUCCEEDED(grid_cpu_->Map(D2D1_MAP_OPTIONS_READ, &mapped))) {
                grid.UpdateGridPbgra16x16(mapped.bits, mapped.pitch);
                grid_cpu_->Unmap();
                last_readback_tick_ = now;
                last_luma_gen_ = source_gen;
                last_luma_crop_ = src_rect;
            }
        }
    }

private:
    ID2D1Device* bound_device_ = nullptr;
    ID3D11Device* bound_gpu_ = nullptr;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> bake_dc_;
    Microsoft::WRL::ComPtr<ID2D1Effect> scale_fx_;
    Microsoft::WRL::ComPtr<ID2D1Effect> blur_fx_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> frost_bmp_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> grid_rt_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> grid_cpu_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> grid_tex_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d_stage_[2];
    uint32_t frost_alloc_w_ = 0, frost_alloc_h_ = 0;
    uint32_t frost_w_ = 0, frost_h_ = 0;
    ID2D1Bitmap1* last_source_ = nullptr;
    uint32_t last_src_w_ = 0, last_src_h_ = 0;
    uint64_t last_source_gen_ = 0;
    uint64_t bake_count_ = 0;
    float last_sigma_ = -1.0f;
    bool stage_pending_ = false;
    bool grid_rt_from_d3d_ = false;
    unsigned stage_slot_ = 0;
    uint64_t last_readback_tick_ = 0;
    uint64_t last_luma_gen_ = 0;
    D2D1_RECT_F last_luma_crop_{};
    uint64_t prev_seen_source_gen_ = 0;
    uint64_t last_gen_change_tick_ = 0;
    bool live_stream_active_ = false;
};

} // namespace pulse::ui
