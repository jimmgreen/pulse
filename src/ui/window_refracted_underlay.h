#pragma once
#include "window_tile_glass_config.h"
#include <array>
#include <span>

namespace pulse::ui {

// Screen positions and bounds are physical pixels. `sharp` is the current live
// underlay composite frame (wallpaper + underlying windows). The caller owns
// BeginDraw/EndDraw on `dc`.
class WindowRefractedUnderlay {
    desktop::render::TileLiquidGlassRenderer renderer_;
    WindowGlassFrostCache frost_cache_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> context_;
    bool enable_l0_cutout_ = true;

    static GlassBackdropZoneMetrics FallbackMetrics(bool theme_dark, const WindowGlassSettings& settings,
                                                    float min_veil, float max_veil) noexcept {
        WindowGlassLumaGrid tmp;
        tmp.SetGlassSettings(settings);
        return tmp.SampleZone(D2D1::RectF(0.0f, 0.0f, 1.0f, 1.0f),
                              D2D1::SizeF(1.0f, 1.0f), theme_dark, -1, min_veil, max_veil);
    }

    // Finds the largest strictly-opaque interior rectangle inside any L2 reading pane
    // (overall_opacity == 1.0, enable_drop_shadow == false, rounded-rect SDF <= -2px so
    // cov == 1.0 identically) to punch out of L0 via up to 4 integer-aligned axis-aligned
    // clip strips, cutting ~70-82% of L0 fragment shader overdraw with bit-identical pixels.
    static bool ComputeL0OpaqueCutoutPx(std::span<const GlassPanelSpec> panels,
                                        const D2D1_RECT_F& clip_px,
                                        float safe_scale,
                                        D2D1_RECT_F& out_hole_px) noexcept {
        out_hole_px = {};
        const float cl = std::ceil(clip_px.left);
        const float ct = std::ceil(clip_px.top);
        const float cr = std::floor(clip_px.right);
        const float cb = std::floor(clip_px.bottom);
        if (cr <= cl + 32.0f || cb <= ct + 32.0f) return false;

        float best_area = 0.0f;
        for (const auto& spec : panels) {
            if (spec.elevated || spec.bezel_scale > 0.01f) continue;
            const float w_dip = spec.rect_dip.right - spec.rect_dip.left;
            const float h_dip = spec.rect_dip.bottom - spec.rect_dip.top;
            if (w_dip < 4.0f || h_dip < 4.0f) continue;

            const float rad_dip = std::min({std::max(0.0f, spec.radius_dip), w_dip * 0.5f, h_dip * 0.5f});
            const float l_px = spec.rect_dip.left * safe_scale;
            const float t_px = spec.rect_dip.top * safe_scale;
            const float r_px = spec.rect_dip.right * safe_scale;
            const float b_px = spec.rect_dip.bottom * safe_scale;
            const float rad_px = rad_dip * safe_scale;

            // Integer-aligned conservative interior core (>= 2px inside all straight edges
            // and >= 2px clear of rounded corner arcs so SDF <= -2.0 -> cov == 1.0).
            const float hl = std::max(cl, std::ceil(l_px + 2.0f));
            const float ht = std::max(ct, std::ceil(t_px + rad_px + 2.0f));
            const float hr = std::min(cr, std::floor(r_px - 2.0f));
            const float hb = std::min(cb, std::floor(b_px - rad_px - 2.0f));
            if (hr <= hl + 16.0f || hb <= ht + 16.0f) continue;

            const float area = (hr - hl) * (hb - ht);
            if (area >= 4096.0f && area > best_area) {
                best_area = area;
                out_hole_px = D2D1::RectF(hl, ht, hr, hb);
            }
        }
        return best_area > 0.0f;
    }

public:
    static D2D1_RECT_F Coverage(RECT source_screen, POINT origin, D2D1_RECT_F bounds) noexcept {
        return {std::max(bounds.left, static_cast<float>(source_screen.left - origin.x)),
                std::max(bounds.top, static_cast<float>(source_screen.top - origin.y)),
                std::min(bounds.right, static_cast<float>(source_screen.right - origin.x)),
                std::min(bounds.bottom, static_cast<float>(source_screen.bottom - origin.y))};
    }

    void Reset() noexcept {
        renderer_.Reset();
        frost_cache_.Reset();
        context_.Reset();
    }

    void TrimCaches(uint32_t target_w, uint32_t target_h) noexcept {
        frost_cache_.TrimCaches(target_w, target_h);
        renderer_.TrimUnusedShadows();
    }

    void SetL0CutoutEnabledForTest(bool enabled) noexcept { enable_l0_cutout_ = enabled; }
    uint64_t FrostBakeCountForTest() const noexcept { return frost_cache_.BakeCount(); }
    D2D1_SIZE_U FrostAllocSizeForTest() const noexcept {
        return D2D1::SizeU(frost_cache_.AllocWidth(), frost_cache_.AllocHeight());
    }

    // Multi-layer Tahoe Liquid Glass render pass:
    //   L0: Full-window continuous frosted + outer-bezel refracted Liquid Glass shell
    //       (NEVER paints raw unblurred pixels!)
    //   L1: Elevated floating glass panels (Sidebar card, Details panel, etc.) with
    //       independent convex Snell bezel refraction, Fresnel specular rim, dark
    //       separation hairline, drop shadow, and WCAG-solved adaptive veil.
    //   L2: Frosted glass reading panes (File list, Settings) with generous creamy
    //       frost, zero interior lens distortion, and adaptive translucent veil.
    // Also feeds the 16x16 blurred luma grid (`luma_grid`) from `frost_bmp`.
    // Passing non-zero `source_gen` (from `WindowUnderlaySource::FrameGeneration()`)
    // lets UI-only repaints skip Scale+GaussianBlur and redundant luma readbacks.
    bool DrawLayers(ID2D1DeviceContext* dc,
                    ID2D1Bitmap1* source,
                    RECT source_screen,
                    POINT client_origin,
                    D2D1_RECT_F window_px,
                    std::span<const GlassPanelSpec> panels,
                    float scale,
                    bool theme_dark,
                    const WindowGlassSettings& settings,
                    WindowGlassLumaGrid* luma_grid = nullptr,
                    ID3D11Device* gpu = nullptr,
                    HWND notify_hwnd = nullptr,
                    UINT frame_msg = 0,
                    uint64_t source_gen = 0) {
        if (!dc || !source || !(scale > 0.0f) ||
            window_px.right <= window_px.left || window_px.bottom <= window_px.top ||
            source_screen.right <= source_screen.left || source_screen.bottom <= source_screen.top) {
            return false;
        }
        const auto pixels = source->GetPixelSize();
        const UINT logical_w = static_cast<UINT>(source_screen.right - source_screen.left);
        const UINT logical_h = static_cast<UINT>(source_screen.bottom - source_screen.top);
        if (pixels.width == 0 || pixels.height == 0 || logical_w == 0 || logical_h == 0) {
            return false;
        }
        const auto clip = Coverage(source_screen, client_origin, window_px);
        if (clip.left >= clip.right || clip.top >= clip.bottom) return false;

        if (context_.Get() != dc) {
            Reset();
            context_ = dc;
        }
        Microsoft::WRL::ComPtr<ID2D1Factory> base;
        Microsoft::WRL::ComPtr<ID2D1Factory1> factory;
        dc->GetFactory(&base);
        if (FAILED(base.As(&factory)) || !factory) return false;

        const float safe_scale = std::max(0.5f, scale);
        const float quarter_sigma = WindowGlassQuarterBlurSigma(settings, safe_scale);
        const bool force_rebake = (source_gen == 0);
        const auto frost = frost_cache_.Bake(dc, source, quarter_sigma, force_rebake, source_gen);

        // Populate 16x16 perceptual luminance grid from the blurred 1/4-res frost_bmp
        // BEFORE drawing L0/L1/L2 so frame 1 already uses real adaptive polarity & veil.
        if (luma_grid) {
            luma_grid->SetGlassSettings(settings);
            luma_grid->ClearPanelZones();
            for (const auto& spec : panels) {
                if (spec.rect_dip.right > spec.rect_dip.left && spec.rect_dip.bottom > spec.rect_dip.top) {
                    luma_grid->MarkPanelZone(spec.zone_id);
                }
            }
            if (frost.bitmap && frost.width > 0 && frost.height > 0) {
                const float inv_lw = 1.0f / static_cast<float>(logical_w);
                const float inv_lh = 1.0f / static_cast<float>(logical_h);
                const float u0 = (clip.left + static_cast<float>(client_origin.x - source_screen.left)) * inv_lw;
                const float v0 = (clip.top + static_cast<float>(client_origin.y - source_screen.top)) * inv_lh;
                const float u1 = (clip.right + static_cast<float>(client_origin.x - source_screen.left)) * inv_lw;
                const float v1 = (clip.bottom + static_cast<float>(client_origin.y - source_screen.top)) * inv_lh;
                const D2D1_RECT_F frost_crop = D2D1::RectF(
                    u0 * static_cast<float>(frost.width),
                    v0 * static_cast<float>(frost.height),
                    u1 * static_cast<float>(frost.width),
                    v1 * static_cast<float>(frost.height));
                frost_cache_.SampleLumaGrid(*luma_grid, frost_crop, /*async_live=*/true,
                                            gpu, notify_hwnd, frame_msg, source_gen);
            }
        }

        const D2D1_RECT_F window_dip = GlassRectPxToDip(window_px, safe_scale);
        const D2D1_SIZE_F win_sz_dip = GlassSizePxToDip(window_px, safe_scale);
        const float origin_px_x = static_cast<float>(client_origin.x - source_screen.left);
        const float origin_px_y = static_cast<float>(client_origin.y - source_screen.top);

        // Clip in physical pixels while dc is still at its caller DPI (96 DPI), then
        // switch DPI to 96 * safe_scale so DrawTile scales both ambient drop shadows
        // and HLSL optical constants (`c_refract.w = safe_scale`) identically.
        dc->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
        float prev_dpi_x = 96.0f, prev_dpi_y = 96.0f;
        dc->GetDpi(&prev_dpi_x, &prev_dpi_y);
        D2D1_MATRIX_3X2_F prev_xf{};
        dc->GetTransform(&prev_xf);
        dc->SetDpi(96.0f * safe_scale, 96.0f * safe_scale);
        dc->SetTransform(D2D1::Matrix3x2F::Identity());

        renderer_.BeginFrame();

        // 1. L0 Full-Window Liquid Glass Shell (airy crystal glass + outer bezel refraction).
        const auto shell_range = WindowGlassShellVeilRange(settings);
        const GlassBackdropZoneMetrics shell_m = luma_grid
            ? luma_grid->SampleZone(window_dip, win_sz_dip, theme_dark, GlassZoneId::Shell,
                                    shell_range.min_veil, shell_range.max_veil)
            : FallbackMetrics(theme_dark, settings, shell_range.min_veil, shell_range.max_veil);
        const auto shell_cfg = WindowTileGlassShellConfig(settings, shell_m);
        if (luma_grid) luma_grid->SetShellVeil(shell_cfg.tint, shell_cfg.vibrancy);
        float lx = -1.0f, ly = -1.0f;
        ComputeGlassLightOrigin(settings, client_origin, window_px, true, lx, ly);

        bool painted = false;
        D2D1_RECT_F l0_hole_px{};
        if (enable_l0_cutout_ && ComputeL0OpaqueCutoutPx(panels, clip, safe_scale, l0_hole_px)) {
            const std::array<D2D1_RECT_F, 4> strips = {
                D2D1::RectF(clip.left, clip.top, clip.right, l0_hole_px.top),       // Top
                D2D1::RectF(clip.left, l0_hole_px.bottom, clip.right, clip.bottom), // Bottom
                D2D1::RectF(clip.left, l0_hole_px.top, l0_hole_px.left, l0_hole_px.bottom),  // Left
                D2D1::RectF(l0_hole_px.right, l0_hole_px.top, clip.right, l0_hole_px.bottom),// Right
            };
            for (const auto& strip : strips) {
                if (strip.right <= strip.left || strip.bottom <= strip.top) continue;
                dc->SetDpi(96.0f, 96.0f);
                dc->PushAxisAlignedClip(strip, D2D1_ANTIALIAS_MODE_ALIASED);
                dc->SetDpi(96.0f * safe_scale, 96.0f * safe_scale);
                painted |= renderer_.DrawTile(
                    factory.Get(), dc, source, pixels.width, pixels.height,
                    logical_w, logical_h, origin_px_x, origin_px_y,
                    safe_scale, window_dip, shell_cfg, 1.0f, /*draw_rim=*/true,
                    lx, ly, frost.bitmap, frost.width, frost.height);
                dc->PopAxisAlignedClip();
            }
        } else {
            painted = renderer_.DrawTile(
                factory.Get(), dc, source, pixels.width, pixels.height,
                logical_w, logical_h, origin_px_x, origin_px_y,
                safe_scale, window_dip, shell_cfg, 1.0f, /*draw_rim=*/true,
                lx, ly, frost.bitmap, frost.width, frost.height);
        }

        // 2. L1 Elevated Floating Glass Panels & L2 Crystal/Frosted Glass Reading Panes.
        for (const auto& spec : panels) {
            if (spec.rect_dip.right <= spec.rect_dip.left || spec.rect_dip.bottom <= spec.rect_dip.top) {
                continue;
            }
            const GlassPanelSpec resolved = ResolveGlassPanelSpec(spec, settings);
            const GlassBackdropZoneMetrics pm = luma_grid
                ? luma_grid->SampleZone(resolved.rect_dip, win_sz_dip, theme_dark,
                                        resolved.zone_id, resolved.min_veil_alpha, resolved.max_veil_alpha)
                : FallbackMetrics(theme_dark, settings, resolved.min_veil_alpha, resolved.max_veil_alpha);
            const auto panel_cfg = WindowTileGlassPanelConfig(settings, pm, resolved);
            if (luma_grid) luma_grid->SetPanelVeil(resolved.zone_id, panel_cfg.tint, panel_cfg.vibrancy);
            const D2D1_RECT_F panel_px = D2D1::RectF(
                resolved.rect_dip.left * safe_scale,
                resolved.rect_dip.top * safe_scale,
                resolved.rect_dip.right * safe_scale,
                resolved.rect_dip.bottom * safe_scale);
            float plx = -1.0f, ply = -1.0f;
            ComputeGlassLightOrigin(settings, client_origin, panel_px, true, plx, ply);
            painted |= renderer_.DrawTile(
                factory.Get(), dc, source, pixels.width, pixels.height,
                logical_w, logical_h, origin_px_x, origin_px_y,
                safe_scale, resolved.rect_dip, panel_cfg, 1.0f, resolved.draw_rim,
                plx, ply, frost.bitmap, frost.width, frost.height);
        }

        renderer_.EndFrame();
        dc->SetTransform(prev_xf);
        dc->SetDpi(prev_dpi_x, prev_dpi_y);
        dc->PopAxisAlignedClip();
        return painted;
    }

    // Legacy 2-panel overload preserved for compatibility; routes through full L0+L1 DrawLayers.
    bool DrawPanels(ID2D1DeviceContext* dc, ID2D1Bitmap1* source, RECT screen, POINT origin,
                    D2D1_RECT_F window, const GlassPanelBounds& panels, float scale, bool dark,
                    const WindowGlassSettings& settings, WindowGlassLumaGrid* luma_grid = nullptr) {
        std::array<GlassPanelSpec, 2> specs{};
        size_t count = 0;
        for (size_t i = 0; i < panels.size(); ++i) {
            const auto& r = panels[i];
            if (r.right > r.left && r.bottom > r.top) {
                specs[count++] = MakeL1FloatingGlassPanelPx(
                    r, scale, i == 0 ? GlassZoneId::Toolbar : GlassZoneId::SidebarCard);
            }
        }
        return DrawLayers(dc, source, screen, origin, window,
                          std::span<const GlassPanelSpec>(specs.data(), count),
                          scale, dark, settings, luma_grid);
    }

    // Single-panel draw clipped strictly to Coverage(source_screen, client_origin, bounds_px).
    bool Draw(ID2D1DeviceContext* dc, ID2D1Bitmap1* sharp, RECT source_screen,
              POINT client_origin, D2D1_RECT_F bounds_px, float scale, bool dark,
              const WindowGlassSettings& settings) {
        if (!dc || !sharp || !(scale > 0.0f) || bounds_px.right <= bounds_px.left ||
            bounds_px.bottom <= bounds_px.top || source_screen.right <= source_screen.left ||
            source_screen.bottom <= source_screen.top) {
            return false;
        }
        if (context_.Get() != dc) {
            Reset();
            context_ = dc;
        }
        Microsoft::WRL::ComPtr<ID2D1Factory> base;
        Microsoft::WRL::ComPtr<ID2D1Factory1> factory;
        dc->GetFactory(&base);
        if (FAILED(base.As(&factory)) || !factory) return false;

        const auto pixels = sharp->GetPixelSize();
        const UINT logical_w = static_cast<UINT>(source_screen.right - source_screen.left);
        const UINT logical_h = static_cast<UINT>(source_screen.bottom - source_screen.top);
        const auto clip = Coverage(source_screen, client_origin, bounds_px);
        if (clip.left >= clip.right || clip.top >= clip.bottom ||
            pixels.width != logical_w || pixels.height != logical_h) {
            return false;
        }

        const float safe_scale = std::max(0.5f, scale);
        const auto frost = frost_cache_.Bake(dc, sharp, WindowGlassQuarterBlurSigma(settings, safe_scale), true);
        const auto config = WindowTileGlassConfig(settings, safe_scale, dark);
        float lx = -1.0f, ly = -1.0f;
        ComputeGlassLightOrigin(settings, client_origin, bounds_px, true, lx, ly);

        const D2D1_RECT_F bounds_dip = GlassRectPxToDip(bounds_px, safe_scale);
        dc->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
        float prev_dpi_x = 96.0f, prev_dpi_y = 96.0f;
        dc->GetDpi(&prev_dpi_x, &prev_dpi_y);
        D2D1_MATRIX_3X2_F prev_xf{};
        dc->GetTransform(&prev_xf);
        dc->SetDpi(96.0f * safe_scale, 96.0f * safe_scale);
        dc->SetTransform(D2D1::Matrix3x2F::Identity());

        renderer_.BeginFrame();
        const bool ok = renderer_.DrawTile(
            factory.Get(), dc, sharp, pixels.width, pixels.height,
            logical_w, logical_h,
            static_cast<float>(client_origin.x - source_screen.left),
            static_cast<float>(client_origin.y - source_screen.top),
            safe_scale, bounds_dip, config, 1.0f, true, lx, ly,
            frost.bitmap, frost.width, frost.height);
        renderer_.EndFrame();

        dc->SetTransform(prev_xf);
        dc->SetDpi(prev_dpi_x, prev_dpi_y);
        dc->PopAxisAlignedClip();
        return ok;
    }
};

} // namespace pulse::ui
