#pragma once

#include "window_tile_glass_config.h"
#include <array>
#include <span>
#include <vector>

namespace pulse::ui {

// Static wallpaper Liquid Glass plate (used when rate == 0 or battery-static mode).
// Executes the exact same L0 Full-Window Shell + L1 Floating Panels + L2 Frosted Pane
// optical pipeline with 1/4-res Gaussian frost_bmp, DPI-correct Snell bezel refraction,
// Fresnel specular rim, and 16x16 luma grid sampling as the live underlay path.
// Moving windows draw directly; stationary frames bake once on the second stationary paint.
class WindowGlassPlate {
    using Renderer = desktop::render::TileLiquidGlassRenderer;

    struct PanelKey {
        float l, t, r, b;
        float radius, extra_blur, min_veil, max_veil, bezel_scale;
        int zone_id;
        bool elevated, draw_rim;
        bool operator==(const PanelKey&) const = default;
    };

    struct Key {
        ID2D1Bitmap1* bitmap = nullptr;
        LONG x = 0, y = 0, w = 0, h = 0;
        UINT width = 0, height = 0;
        float scale = 1.0f;
        bool dark = false;
        WindowGlassSettings settings{};
        std::vector<PanelKey> panels;
        bool operator==(const Key&) const = default;
    };

    Renderer live_, bake_;
    WindowGlassFrostCache frost_cache_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> cache_dc_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> cached_, source_;
    Key last_{};
    bool valid_ = false;
    uint64_t luma_sig_ = 0;
    D2D1_COLOR_F last_shell_veil_{0.0f, 0.0f, 0.0f, 0.0f};
    float last_shell_vibrancy_ = 1.0f;
    struct SavedPanelVeil {
        D2D1_COLOR_F tint{0.0f, 0.0f, 0.0f, 0.0f};
        float vibrancy = 1.0f;
        bool active = false;
    };
    std::array<SavedPanelVeil, WindowGlassLumaGrid::kMaxPanelVeils> last_panel_veils_{};

    static uint64_t MixHash(uint64_t h, uint64_t v) noexcept {
        h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }

    static GlassBackdropZoneMetrics FallbackMetrics(bool theme_dark, const WindowGlassSettings& settings,
                                                    float min_veil, float max_veil) noexcept {
        WindowGlassLumaGrid tmp;
        tmp.SetGlassSettings(settings);
        return tmp.SampleZone(D2D1::RectF(0.0f, 0.0f, 1.0f, 1.0f),
                              D2D1::SizeF(1.0f, 1.0f), theme_dark, -1, min_veil, max_veil);
    }

public:
    void Reset() noexcept {
        live_.Reset();
        bake_.Reset();
        frost_cache_.Reset();
        cache_dc_.Reset();
        cached_.Reset();
        source_.Reset();
        last_ = {};
        valid_ = false;
        luma_sig_ = 0;
        last_shell_veil_ = {};
        last_shell_vibrancy_ = 1.0f;
        last_panel_veils_.fill({});
    }

    void TrimCaches() noexcept {
        if (valid_ && cached_) {
            live_.TrimCaches();
        } else {
            live_.TrimUnusedShadows();
        }
        bake_.TrimUnusedShadows();
        frost_cache_.TrimCaches(last_.width, last_.height);
    }

    bool DrawLayers(HWND hwnd,
                    ID2D1DeviceContext* dc,
                    ID2D1Bitmap1* source,
                    const D2D1_RECT_F& window_px,
                    std::span<const GlassPanelSpec> panels,
                    float scale,
                    bool theme_dark,
                    const WindowGlassSettings& settings,
                    WindowGlassLumaGrid* luma_grid = nullptr) {
        if (!hwnd || !dc || !source || !(scale > 0.0f) ||
            window_px.left != 0.0f || window_px.top != 0.0f ||
            window_px.right <= 0.0f || window_px.bottom <= 0.0f) {
            return false;
        }
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        POINT origin{};
        if (!ClientToScreen(hwnd, &origin) ||
            !GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor)) {
            return false;
        }
        const auto& m = monitor.rcMonitor;
        const auto size = source->GetPixelSize();
        if (!size.width || !size.height) return false;

        const float cover = std::max(
            static_cast<float>(m.right - m.left) / static_cast<float>(size.width),
            static_cast<float>(m.bottom - m.top) / static_cast<float>(size.height));
        const LONG w = std::max(1L, std::lround(static_cast<float>(size.width) * cover));
        const LONG h = std::max(1L, std::lround(static_cast<float>(size.height) * cover));
        const LONG key_x = origin.x - m.left + (w - (m.right - m.left)) / 2;
        const LONG key_y = origin.y - m.top + (h - (m.bottom - m.top)) / 2;
        const UINT win_w = static_cast<UINT>(std::ceil(window_px.right));
        const UINT win_h = static_cast<UINT>(std::ceil(window_px.bottom));
        const float safe_scale = std::max(0.5f, scale);

        Key key{};
        key.bitmap = source;
        key.x = key_x;
        key.y = key_y;
        key.w = w;
        key.h = h;
        key.width = win_w;
        key.height = win_h;
        key.scale = safe_scale;
        key.dark = theme_dark;
        key.settings = settings;
        key.panels.reserve(panels.size());
        for (const auto& p : panels) {
            key.panels.push_back(PanelKey{
                p.rect_dip.left, p.rect_dip.top, p.rect_dip.right, p.rect_dip.bottom,
                p.radius_dip, p.extra_blur_dip, p.min_veil_alpha, p.max_veil_alpha, p.bezel_scale,
                p.zone_id, p.elevated, p.draw_rim
            });
        }

        const bool stationary = (key == last_);
        if (!stationary) {
            valid_ = false;
            last_ = key;
            source_ = source;
        }

        // Cached 1/4-res Gaussian frost_bmp (rebaked only when source bitmap or frost sigma changes).
        const float quarter_sigma = WindowGlassQuarterBlurSigma(settings, safe_scale);
        const auto frost = frost_cache_.Bake(dc, source, quarter_sigma, /*force_rebake=*/false);

        // Update 16x16 luma grid from the cropped wallpaper region when position/wallpaper changes
        // (or on first frame), with zero GPU readback while stationary.
        if (luma_grid) {
            luma_grid->SetGlassSettings(settings);
            luma_grid->ClearPanelZones();
            for (const auto& p : panels) {
                if (p.rect_dip.right > p.rect_dip.left && p.rect_dip.bottom > p.rect_dip.top) {
                    luma_grid->MarkPanelZone(p.zone_id);
                }
            }
            if (frost.bitmap && frost.width > 0 && frost.height > 0) {
                uint64_t sig = 0x14650fb0739d0383ULL;
                sig = MixHash(sig, reinterpret_cast<uintptr_t>(source));
                sig = MixHash(sig, static_cast<uint64_t>(static_cast<uint32_t>(key_x)));
                sig = MixHash(sig, static_cast<uint64_t>(static_cast<uint32_t>(key_y)));
                sig = MixHash(sig, (static_cast<uint64_t>(w) << 32) | static_cast<uint64_t>(h));
                sig = MixHash(sig, (static_cast<uint64_t>(win_w) << 32) | static_cast<uint64_t>(win_h));
                sig = MixHash(sig, (static_cast<uint64_t>(frost.width) << 32) | static_cast<uint64_t>(frost.height));
                if (!luma_grid->Valid() || sig != luma_sig_) {
                    const float fx = static_cast<float>(frost.width) / static_cast<float>(w);
                    const float fy = static_cast<float>(frost.height) / static_cast<float>(h);
                    const D2D1_RECT_F frost_crop = D2D1::RectF(
                        static_cast<float>(key_x) * fx,
                        static_cast<float>(key_y) * fy,
                        static_cast<float>(key_x + static_cast<LONG>(win_w)) * fx,
                        static_cast<float>(key_y + static_cast<LONG>(win_h)) * fy);
                    frost_cache_.SampleLumaGrid(*luma_grid, frost_crop, /*async_live=*/false);
                    luma_sig_ = sig;
                }
            }
        }

        const D2D1_RECT_F window_dip = GlassRectPxToDip(window_px, safe_scale);
        const D2D1_SIZE_F win_sz_dip = GlassSizePxToDip(window_px, safe_scale);

        const auto paint = [&](Renderer& renderer, ID2D1DeviceContext* target, bool allow_pointer) {
            Microsoft::WRL::ComPtr<ID2D1Factory> base;
            Microsoft::WRL::ComPtr<ID2D1Factory1> factory;
            target->GetFactory(base.GetAddressOf());
            if (FAILED(base.As(&factory)) || !factory) return false;

            float prev_dpi_x = 96.0f, prev_dpi_y = 96.0f;
            target->GetDpi(&prev_dpi_x, &prev_dpi_y);
            D2D1_MATRIX_3X2_F prev_xf{};
            target->GetTransform(&prev_xf);
            target->SetDpi(96.0f * safe_scale, 96.0f * safe_scale);
            target->SetTransform(D2D1::Matrix3x2F::Identity());

            renderer.BeginFrame();

            // 1. L0 Full-Window Liquid Glass Shell (airy crystal glass + outer-bezel refraction).
            const auto shell_range = WindowGlassShellVeilRange(settings);
            const GlassBackdropZoneMetrics shell_m = luma_grid
                ? luma_grid->SampleZone(window_dip, win_sz_dip, theme_dark, GlassZoneId::Shell,
                                        shell_range.min_veil, shell_range.max_veil)
                : FallbackMetrics(theme_dark, settings, shell_range.min_veil, shell_range.max_veil);
            const auto shell_cfg = WindowTileGlassShellConfig(settings, shell_m);
            last_shell_veil_ = shell_cfg.tint;
            last_shell_vibrancy_ = shell_cfg.vibrancy;
            if (luma_grid) luma_grid->SetShellVeil(last_shell_veil_, last_shell_vibrancy_);
            float lx = -1.0f, ly = -1.0f;
            ComputeGlassLightOrigin(settings, origin, window_px, allow_pointer, lx, ly);
            bool ok = renderer.DrawTile(
                factory.Get(), target, source, size.width, size.height,
                static_cast<uint32_t>(w), static_cast<uint32_t>(h),
                static_cast<float>(key_x), static_cast<float>(key_y),
                safe_scale, window_dip, shell_cfg, 1.0f, /*draw_rim=*/true,
                lx, ly, frost.bitmap, frost.width, frost.height);

            // 2. L1 Floating Glass Panels & L2 Crystal/Frosted Reading Panes.
            last_panel_veils_.fill({});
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
                if (resolved.zone_id >= 0 &&
                    static_cast<size_t>(resolved.zone_id) < WindowGlassLumaGrid::kMaxPanelVeils) {
                    last_panel_veils_[static_cast<size_t>(resolved.zone_id)] = {
                        panel_cfg.tint, panel_cfg.vibrancy, panel_cfg.tint.a > 0.001f};
                }
                if (luma_grid) luma_grid->SetPanelVeil(resolved.zone_id, panel_cfg.tint, panel_cfg.vibrancy);
                const D2D1_RECT_F panel_px = D2D1::RectF(
                    resolved.rect_dip.left * safe_scale,
                    resolved.rect_dip.top * safe_scale,
                    resolved.rect_dip.right * safe_scale,
                    resolved.rect_dip.bottom * safe_scale);
                float plx = -1.0f, ply = -1.0f;
                ComputeGlassLightOrigin(settings, origin, panel_px, allow_pointer, plx, ply);
                ok &= renderer.DrawTile(
                    factory.Get(), target, source, size.width, size.height,
                    static_cast<uint32_t>(w), static_cast<uint32_t>(h),
                    static_cast<float>(key_x), static_cast<float>(key_y),
                    safe_scale, resolved.rect_dip, panel_cfg, 1.0f, resolved.draw_rim,
                    plx, ply, frost.bitmap, frost.width, frost.height);
            }

            renderer.EndFrame();
            target->SetTransform(prev_xf);
            target->SetDpi(prev_dpi_x, prev_dpi_y);
            return ok;
        };

        if (!stationary || static_cast<uint64_t>(key.width) * key.height > 4096ULL * 2160) {
            return paint(live_, dc, true);
        }

        if (!valid_) {
            if (!cache_dc_) {
                Microsoft::WRL::ComPtr<ID2D1Device> device;
                dc->GetDevice(device.GetAddressOf());
                if (!device || FAILED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &cache_dc_))) {
                    return paint(live_, dc, false);
                }
            }
            if (!cached_ || cached_->GetPixelSize().width != key.width ||
                cached_->GetPixelSize().height != key.height) {
                cached_.Reset();
                const auto props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_TARGET,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                if (FAILED(cache_dc_->CreateBitmap(D2D1::SizeU(key.width, key.height), nullptr, 0, props, &cached_))) {
                    return paint(live_, dc, false);
                }
            }
            cache_dc_->SetTarget(cached_.Get());
            cache_dc_->SetDpi(96.0f, 96.0f);
            cache_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
            cache_dc_->BeginDraw();
            cache_dc_->Clear(D2D1::ColorF(0, 0.0f));
            const bool painted = paint(bake_, cache_dc_.Get(), false);
            const HRESULT hr = cache_dc_->EndDraw();
            cache_dc_->SetTarget(nullptr);
            valid_ = painted && SUCCEEDED(hr);
            if (!valid_) return paint(live_, dc, false);
            live_.TrimCaches();
            bake_.TrimUnusedShadows();
        }
        if (luma_grid) {
            if (last_shell_veil_.a > 0.001f) {
                luma_grid->SetShellVeil(last_shell_veil_, last_shell_vibrancy_);
            }
            for (size_t zi = 0; zi < last_panel_veils_.size(); ++zi) {
                if (last_panel_veils_[zi].active) {
                    luma_grid->SetPanelVeil(static_cast<int>(zi),
                                            last_panel_veils_[zi].tint,
                                            last_panel_veils_[zi].vibrancy);
                }
            }
        }
        dc->DrawBitmap(cached_.Get(), window_px);
        return true;
    }

    // Legacy 2-panel overload preserved for compatibility.
    bool Draw(HWND hwnd, ID2D1DeviceContext* dc, ID2D1Bitmap1* source,
              const D2D1_RECT_F& rect, const GlassPanelBounds& panels, float scale,
              bool dark, const WindowGlassSettings& settings,
              WindowGlassLumaGrid* luma_grid = nullptr) {
        std::array<GlassPanelSpec, 2> specs{};
        size_t count = 0;
        for (size_t i = 0; i < panels.size(); ++i) {
            const auto& r = panels[i];
            if (r.right > r.left && r.bottom > r.top) {
                specs[count++] = MakeL1FloatingGlassPanelPx(
                    r, scale, i == 0 ? GlassZoneId::Toolbar : GlassZoneId::SidebarCard);
            }
        }
        return DrawLayers(hwnd, dc, source, rect,
                          std::span<const GlassPanelSpec>(specs.data(), count),
                          scale, dark, settings, luma_grid);
    }
};

} // namespace pulse::ui
