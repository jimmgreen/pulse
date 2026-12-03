#pragma once
// window_glass_preview_thumbs.h — Cached studio 3D silk-wave backdrops (decoded via WIC from
// embedded JPEG assets, with procedural fallback) + real GPU TileLiquidGlassRenderer preview
// thumbnails for Settings > Appearance:
//   - 5 Window-Effect thumbnails (None / Acrylic / Mica / Mica Alt / Liquid Glass)
//   - 4 Liquid Glass Style capsule thumbnails (Clear Drop / Classic / Velvet Mist / Prism)
// All bitmaps are baked once per (size, polarity, DPI, relevant style key) into offscreen
// D2D targets so steady-state frame rendering is a single DrawBitmap blit (0ms GPU shader cost).

#include "window_glass_settings.h"
#include "window_glass_theme.h"
#include "window_glass_thumb_walls.h"
#ifdef PULSE_WINDOW_GLASS
#include "host/render/tile_liquid_glass.h"
#endif

#include <d2d1_1.h>
#include <d2d1effects.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "windowscodecs.lib")

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace pulse::ui {

class WindowGlassPreviewThumbs {
public:
    void Reset() noexcept {
        bound_device_ = nullptr;
        bake_dc_.Reset();
        blur_fx_.Reset();
        sat_fx_.Reset();
        for (auto& bmp : decoded_wall_src_) bmp.Reset();
        decoded_wall_attempted_ = {false, false};
        for (auto& slot : backdrop_slots_) slot = {};
        for (auto& entry : effect_cache_) entry = {};
        for (auto& entry : style_cache_) entry = {};
#ifdef PULSE_WINDOW_GLASS
        glass_renderer_.Reset();
#endif
    }

    // Draws one of the 5 Window-Effect preview thumbnails clipped cleanly to `radius_px`.
    // `effect_index`: 0=None, 1=Acrylic, 2=Mica, 3=Mica Alt, 4=Liquid Glass.
    bool DrawWindowEffectThumb(ID2D1DeviceContext* dc,
                               const D2D1_RECT_F& dest_px,
                               int effect_index,
                               bool dark_wall,
                               bool enabled,
                               float scale,
                               float radius_dip,
                               D2D1_COLOR_F accent,
                               const WindowGlassSettings& glass_settings) noexcept {
        if (!dc || effect_index < 0 || effect_index >= 5) return false;
        const float w_f = dest_px.right - dest_px.left;
        const float h_f = dest_px.bottom - dest_px.top;
        if (w_f < 8.0f || h_f < 8.0f) return false;

        if (!BindDevice(dc)) return false;

        const uint32_t w_px = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(std::lround(w_f)), 16, 1024));
        const uint32_t h_px = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(std::lround(h_f)), 16, 1024));
        const float safe_scale = std::clamp(scale, 0.5f, 4.0f);
        const int scale_q = static_cast<int>(std::lround(safe_scale * 100.0f));
        const int radius_q = static_cast<int>(std::lround(std::clamp(radius_dip, 0.0f, 32.0f) * 4.0f));
        const uint32_t accent_rgba = PackColorRgba(accent);
        const uint64_t liquid_sig = (effect_index == 4) ? ComputeLiquidSignature(glass_settings) : 0ull;

        auto& entry = effect_cache_[static_cast<size_t>(effect_index)];
        const EffectKey key{w_px, h_px, dark_wall, enabled, scale_q, radius_q, accent_rgba, liquid_sig};
        if (!entry.bitmap || !(entry.key == key)) {
            const BackdropSet* bg = EnsureBackdrop(0, w_px, h_px, dark_wall, safe_scale, /*need_mica=*/true);
            if (!bg || !bg->wall) return false;
            if (!BakeEffectThumb(entry, key, *bg, effect_index, safe_scale, radius_dip, accent, glass_settings)) {
                return false;
            }
        }

        dc->DrawBitmap(entry.bitmap.Get(), dest_px, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        return true;
    }

    // Draws one of the 4 Liquid Glass Style capsule thumbnails clipped cleanly to `radius_dip`.
    // `preset_index`: 0=Clear Drop (5), 1=Classic (1), 2=Velvet Mist (3), 3=Prism (2).
    bool DrawLiquidGlassStyleThumb(ID2D1DeviceContext* dc,
                                   const D2D1_RECT_F& dest_px,
                                   int preset_index,
                                   bool dark_wall,
                                   float scale,
                                   float radius_dip) noexcept {
        if (!dc || preset_index < 0 || preset_index >= 4) return false;
        const float w_f = dest_px.right - dest_px.left;
        const float h_f = dest_px.bottom - dest_px.top;
        if (w_f < 8.0f || h_f < 8.0f) return false;

        if (!BindDevice(dc)) return false;

        const uint32_t w_px = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(std::lround(w_f)), 16, 1024));
        const uint32_t h_px = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(std::lround(h_f)), 16, 1024));
        const float safe_scale = std::clamp(scale, 0.5f, 4.0f);
        const int scale_q = static_cast<int>(std::lround(safe_scale * 100.0f));
        const int radius_q = static_cast<int>(std::lround(std::clamp(radius_dip, 0.0f, 32.0f) * 4.0f));

        auto& entry = style_cache_[static_cast<size_t>(preset_index)];
        const StyleKey key{w_px, h_px, dark_wall, scale_q, radius_q};
        if (!entry.bitmap || !(entry.key == key)) {
            const BackdropSet* bg = EnsureBackdrop(1, w_px, h_px, dark_wall, safe_scale, /*need_mica=*/false);
            if (!bg || !bg->wall) return false;
            if (!BakeStyleThumb(entry, key, *bg, preset_index, safe_scale, radius_dip)) {
                return false;
            }
        }

        dc->DrawBitmap(entry.bitmap.Get(), dest_px, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        return true;
    }

    uint64_t BackdropBakeCountForTest() const noexcept { return backdrop_bake_count_; }
    uint64_t ThumbBakeCountForTest() const noexcept { return thumb_bake_count_; }
    bool UsedEmbeddedWallpaperForTest(bool dark_wall) const noexcept {
        return decoded_wall_src_[dark_wall ? 1u : 0u] != nullptr;
    }

private:
    struct BackdropKey {
        uint32_t w_px = 0, h_px = 0;
        bool dark_wall = false;
        int scale_q = 0;
        bool has_mica = false;
        bool operator==(const BackdropKey&) const = default;
    };

    struct BackdropSet {
        BackdropKey key{};
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> wall;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> frost_mid;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> frost_heavy;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> acrylic_blur;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> mica_blur;
    };

    struct EffectKey {
        uint32_t w_px = 0, h_px = 0;
        bool dark_wall = false;
        bool enabled = true;
        int scale_q = 0;
        int radius_q = 0;
        uint32_t accent_rgba = 0;
        uint64_t liquid_sig = 0;
        bool operator==(const EffectKey&) const = default;
    };

    struct EffectCacheEntry {
        EffectKey key{};
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;
    };

    struct StyleKey {
        uint32_t w_px = 0, h_px = 0;
        bool dark_wall = false;
        int scale_q = 0;
        int radius_q = 0;
        bool operator==(const StyleKey&) const = default;
    };

    struct StyleCacheEntry {
        StyleKey key{};
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;
    };

    static D2D1_COLOR_F SrgbHex(uint32_t rgb, float alpha = 1.0f) noexcept {
        return D2D1::ColorF(
            static_cast<float>((rgb >> 16) & 0xFFu) / 255.0f,
            static_cast<float>((rgb >> 8) & 0xFFu) / 255.0f,
            static_cast<float>(rgb & 0xFFu) / 255.0f,
            alpha);
    }

    static uint32_t PackColorRgba(D2D1_COLOR_F c) noexcept {
        const auto byte = [](float v) -> uint32_t {
            return static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(v * 255.0f)), 0, 255));
        };
        return (byte(c.r) << 24) | (byte(c.g) << 16) | (byte(c.b) << 8) | byte(c.a);
    }

    static uint64_t ComputeLiquidSignature(const WindowGlassSettings& raw) noexcept {
        WindowGlassSettings s = raw;
        s.Normalize();
        uint64_t h = 0x9e3779b97f4a7c15ull;
        auto mix = [&](uint64_t v) {
            h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        };
        mix(static_cast<uint64_t>(s.preset));
        mix(static_cast<uint64_t>(s.custom ? 1 : 0));
        mix(static_cast<uint64_t>(s.opacity));
        mix(static_cast<uint64_t>(s.thickness));
        mix(static_cast<uint64_t>(std::lround(s.ior * 100.0)));
        mix(static_cast<uint64_t>(s.dispersion));
        mix(static_cast<uint64_t>(s.glare));
        mix(static_cast<uint64_t>(s.angle + 360));
        mix(static_cast<uint64_t>(s.frost));
        return h;
    }

    bool BindDevice(ID2D1DeviceContext* dc) noexcept {
        Microsoft::WRL::ComPtr<ID2D1Device> dev;
        dc->GetDevice(&dev);
        if (!dev) return false;
        if (dev.Get() != bound_device_) {
            Reset();
            bound_device_ = dev.Get();
        }
        if (!bake_dc_) {
            if (FAILED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &bake_dc_)) || !bake_dc_) {
                return false;
            }
        }
        return true;
    }

    Microsoft::WRL::ComPtr<ID2D1Bitmap1> CreateTargetBitmap(uint32_t w_px, uint32_t h_px) noexcept {
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
        const auto props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        if (FAILED(bake_dc_->CreateBitmap(D2D1::SizeU(w_px, h_px), nullptr, 0, &props, &bmp))) {
            return nullptr;
        }
        return bmp;
    }

    bool BakeGaussianBlur(ID2D1Bitmap1* source,
                          uint32_t w_px,
                          uint32_t h_px,
                          float sigma_px,
                          float saturation,
                          Microsoft::WRL::ComPtr<ID2D1Bitmap1>& out_bmp) noexcept {
        if (!bake_dc_ || !source) return false;
        if (!out_bmp || out_bmp->GetPixelSize().width != w_px || out_bmp->GetPixelSize().height != h_px) {
            out_bmp = CreateTargetBitmap(w_px, h_px);
            if (!out_bmp) return false;
        }
        if (!blur_fx_) {
            if (FAILED(bake_dc_->CreateEffect(CLSID_D2D1GaussianBlur, &blur_fx_)) || !blur_fx_) return false;
            blur_fx_->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED);
            blur_fx_->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
        }
        blur_fx_->SetInput(0, source);
        blur_fx_->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, std::clamp(sigma_px, 0.5f, 48.0f));

        ID2D1Image* draw_img = nullptr;
        Microsoft::WRL::ComPtr<ID2D1Image> blur_out;
        Microsoft::WRL::ComPtr<ID2D1Image> sat_out;
        blur_fx_->GetOutput(&blur_out);
        draw_img = blur_out.Get();

        if (std::fabs(saturation - 1.0f) > 0.01f) {
            if (!sat_fx_) {
                bake_dc_->CreateEffect(CLSID_D2D1Saturation, &sat_fx_);
            }
            if (sat_fx_) {
                sat_fx_->SetInput(0, blur_out.Get());
                sat_fx_->SetValue(D2D1_SATURATION_PROP_SATURATION, std::clamp(saturation, 0.0f, 2.0f));
                sat_fx_->GetOutput(&sat_out);
                if (sat_out) draw_img = sat_out.Get();
            }
        }

        bake_dc_->SetTarget(out_bmp.Get());
        bake_dc_->SetDpi(96.0f, 96.0f);
        bake_dc_->SetUnitMode(D2D1_UNIT_MODE_DIPS);
        bake_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
        bake_dc_->BeginDraw();
        bake_dc_->DrawImage(
            draw_img,
            D2D1::Point2F(0.0f, 0.0f),
            D2D1::RectF(0.0f, 0.0f, static_cast<float>(w_px), static_cast<float>(h_px)),
            D2D1_INTERPOLATION_MODE_LINEAR,
            D2D1_COMPOSITE_MODE_SOURCE_COPY);
        const HRESULT hr = bake_dc_->EndDraw();
        bake_dc_->SetTarget(nullptr);
        blur_fx_->SetInput(0, nullptr);
        if (sat_fx_) sat_fx_->SetInput(0, nullptr);
        return SUCCEEDED(hr);
    }

    // Renders the sweeping silk-ribbon wallpaper (faithful to WALLS.light / WALLS.dark
    // in settings_glass reference) at native physical pixel resolution.
    bool BakeSilkRibbonWallpaper(ID2D1Bitmap1* target,
                                 uint32_t w_px,
                                 uint32_t h_px,
                                 bool dark_wall) noexcept {
        if (!bake_dc_ || !target) return false;
        Microsoft::WRL::ComPtr<ID2D1Factory> factory;
        bake_dc_->GetFactory(&factory);
        if (!factory) return false;

        const float W = static_cast<float>(w_px);
        const float H = static_cast<float>(h_px);

        // Cover-fit 1440x900 SVG viewBox, biased gently toward y=0.68 so all 4 sweeping
        // ribbons cut vibrantly across both 1.75:1 effect tiles and 2.5:1 style capsules.
        const float cover = (std::max)(W / 1440.0f, H / 900.0f);
        const float tx = (W - 1440.0f * cover) * 0.5f;
        const float ty = (H - 900.0f * cover) * 0.68f;
        const D2D1_MATRIX_3X2_F svg_xf =
            D2D1::Matrix3x2F::Scale(cover, cover) * D2D1::Matrix3x2F::Translation(tx, ty);

        bake_dc_->SetTarget(target);
        bake_dc_->SetDpi(96.0f, 96.0f);
        bake_dc_->SetUnitMode(D2D1_UNIT_MODE_DIPS);
        bake_dc_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        bake_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
        bake_dc_->BeginDraw();

        // 1. Diagonal background gradient.
        {
            const auto stops = dark_wall
                ? std::array<D2D1_GRADIENT_STOP, 3>{{
                    {0.00f, SrgbHex(0x060A1C)},
                    {0.55f, SrgbHex(0x0A1230)},
                    {1.00f, SrgbHex(0x120A26)},
                }}
                : std::array<D2D1_GRADIENT_STOP, 3>{{
                    {0.00f, SrgbHex(0xEEF2FA)},
                    {0.55f, SrgbHex(0xE3EAF7)},
                    {1.00f, SrgbHex(0xF4EEF5)},
                }};
            Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> sc;
            Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> br;
            if (SUCCEEDED(bake_dc_->CreateGradientStopCollection(stops.data(), 3, &sc)) &&
                SUCCEEDED(bake_dc_->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(W, H)),
                    sc.Get(), &br))) {
                bake_dc_->FillRectangle(D2D1::RectF(0.0f, 0.0f, W, H), br.Get());
            }
        }

        bake_dc_->SetTransform(svg_xf);

        // 2. Soft luminous bokeh ellipses.
        auto draw_bokeh = [&](float cx, float cy, float rx, float ry, uint32_t hex, float peak_a) {
            const D2D1_GRADIENT_STOP stops[4] = {
                {0.00f, SrgbHex(hex, peak_a)},
                {0.38f, SrgbHex(hex, peak_a * 0.62f)},
                {0.72f, SrgbHex(hex, peak_a * 0.18f)},
                {1.00f, SrgbHex(hex, 0.0f)},
            };
            Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> sc;
            Microsoft::WRL::ComPtr<ID2D1RadialGradientBrush> br;
            if (SUCCEEDED(bake_dc_->CreateGradientStopCollection(stops, 4, &sc)) &&
                SUCCEEDED(bake_dc_->CreateRadialGradientBrush(
                    D2D1::RadialGradientBrushProperties(D2D1::Point2F(cx, cy), D2D1::Point2F(0.0f, 0.0f), rx, ry),
                    sc.Get(), &br))) {
                bake_dc_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rx, ry), br.Get());
            }
        };
        if (dark_wall) {
            draw_bokeh(1020.0f, 420.0f, 680.0f, 460.0f, 0x2F5BFF, 0.56f);
            draw_bokeh(420.0f, 760.0f, 620.0f, 380.0f, 0x8A3DFF, 0.46f);
        } else {
            draw_bokeh(1020.0f, 420.0f, 680.0f, 460.0f, 0x7FA4FF, 0.62f);
            draw_bokeh(420.0f, 760.0f, 620.0f, 380.0f, 0xD2A8FF, 0.54f);
            draw_bokeh(340.0f, 280.0f, 520.0f, 320.0f, 0xB4CBFF, 0.34f);
        }

        // 3. Four overlapping sweeping silk ribbons (exact cubic Beziers from WALLS.light / WALLS.dark).
        struct RibbonSpec {
            D2D1_POINT_2F t0, t1, t2, t3, t4, t5, t6; // top curve: M t0 C t1, t2, t3 C t4, t5, t6
            D2D1_POINT_2F b0, b1, b2, b3, b4, b5, b6; // bottom curve: L b0 C b1, b2, b3 C b4, b5, b6 Z
            float y_min, y_max;
            float opacity;
            uint32_t lt0, lt1, lt2;
            uint32_t dk0, dk1, dk2;
        };
        static constexpr RibbonSpec kRibbons[4] = {
            // b3: lilac / purple
            {
                {-80.0f, 615.0f}, {500.0f, 565.0f}, {740.0f, 890.0f}, {990.0f, 378.0f},
                {1240.0f, -134.0f}, {1350.0f, 140.0f}, {1540.0f, 240.0f},
                {1540.0f, 292.0f}, {1350.0f, 226.0f}, {1150.0f, 446.0f}, {990.0f, 472.0f},
                {830.0f, 498.0f}, {500.0f, 729.0f}, {-80.0f, 691.0f},
                200.0f, 740.0f, 0.90f,
                0x8A56E8, 0xC490FF, 0xF3CCE8,
                0x3B1A8C, 0x8C4DF0, 0xE0A8FF,
            },
            // b1: violet / indigo
            {
                {-80.0f, 690.0f}, {380.0f, 644.0f}, {620.0f, 943.0f}, {930.0f, 472.0f},
                {1240.0f, 1.0f}, {1350.0f, 253.0f}, {1540.0f, 345.0f},
                {1540.0f, 411.0f}, {1350.0f, 361.0f}, {1090.0f, 576.0f}, {930.0f, 592.0f},
                {770.0f, 608.0f}, {380.0f, 834.0f}, {-80.0f, 786.0f},
                300.0f, 840.0f, 0.93f,
                0x5646EB, 0x9483FF, 0xD5C9FF,
                0x2A1C9E, 0x6A4DFF, 0xB49BFF,
            },
            // b0: royal blue
            {
                {-80.0f, 760.0f}, {320.0f, 718.0f}, {560.0f, 991.0f}, {900.0f, 560.0f},
                {1240.0f, 129.0f}, {1350.0f, 361.0f}, {1540.0f, 445.0f},
                {1540.0f, 528.0f}, {1350.0f, 496.0f}, {1060.0f, 706.0f}, {900.0f, 710.0f},
                {740.0f, 714.0f}, {320.0f, 940.0f}, {-80.0f, 880.0f},
                400.0f, 930.0f, 0.96f,
                0x2B6BEB, 0x67A1FF, 0xB4D3FF,
                0x1238B8, 0x3C7BFF, 0x7FB6FF,
            },
            // b2: azure / cyan
            {
                {-80.0f, 835.0f}, {440.0f, 799.0f}, {680.0f, 1033.0f}, {960.0f, 664.0f},
                {1240.0f, 295.0f}, {1350.0f, 493.0f}, {1540.0f, 565.0f},
                {1540.0f, 636.0f}, {1350.0f, 610.0f}, {1120.0f, 790.0f}, {960.0f, 794.0f},
                {800.0f, 798.0f}, {440.0f, 991.0f}, {-80.0f, 939.0f},
                520.0f, 980.0f, 0.92f,
                0x1B89E2, 0x62C2FF, 0xBFEAFF,
                0x0B4FB8, 0x1FA3E0, 0x8EE3FF,
            },
        };

        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> shadow_br;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> spec_br;
        bake_dc_->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, dark_wall ? 0.13f : 0.045f), &shadow_br);
        bake_dc_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, dark_wall ? 0.22f : 0.42f), &spec_br);

        const float stroke_svg_w = (std::max)(1.6f, 0.95f / cover);

        for (const auto& r : kRibbons) {
            Microsoft::WRL::ComPtr<ID2D1PathGeometry> fill_geo;
            Microsoft::WRL::ComPtr<ID2D1GeometrySink> fill_sink;
            if (FAILED(factory->CreatePathGeometry(&fill_geo)) || FAILED(fill_geo->Open(&fill_sink))) {
                continue;
            }
            fill_sink->BeginFigure(r.t0, D2D1_FIGURE_BEGIN_FILLED);
            fill_sink->AddBezier(D2D1::BezierSegment(r.t1, r.t2, r.t3));
            fill_sink->AddBezier(D2D1::BezierSegment(r.t4, r.t5, r.t6));
            fill_sink->AddLine(r.b0);
            fill_sink->AddBezier(D2D1::BezierSegment(r.b1, r.b2, r.b3));
            fill_sink->AddBezier(D2D1::BezierSegment(r.b4, r.b5, r.b6));
            fill_sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            if (FAILED(fill_sink->Close())) continue;

            // Soft multi-pass shadow beneath ribbon.
            if (shadow_br) {
                static constexpr float kShadowDy[4] = {12.0f, 22.0f, 34.0f, 46.0f};
                static constexpr float kShadowMul[4] = {0.95f, 0.85f, 0.60f, 0.35f};
                const float base_a = dark_wall ? 0.14f : 0.052f;
                for (int s = 0; s < 4; ++s) {
                    shadow_br->SetOpacity(base_a * kShadowMul[s]);
                    bake_dc_->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, kShadowDy[s]) * svg_xf);
                    bake_dc_->FillGeometry(fill_geo.Get(), shadow_br.Get());
                }
                bake_dc_->SetTransform(svg_xf);
            }

            // Primary silk gradient (bottom-left -> top-right).
            {
                const D2D1_GRADIENT_STOP stops[3] = {
                    {0.00f, SrgbHex(dark_wall ? r.dk0 : r.lt0, r.opacity)},
                    {0.55f, SrgbHex(dark_wall ? r.dk1 : r.lt1, r.opacity)},
                    {1.00f, SrgbHex(dark_wall ? r.dk2 : r.lt2, r.opacity)},
                };
                Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> sc;
                Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> br;
                if (SUCCEEDED(bake_dc_->CreateGradientStopCollection(stops, 3, &sc)) &&
                    SUCCEEDED(bake_dc_->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(
                            D2D1::Point2F(-80.0f, r.y_max), D2D1::Point2F(1540.0f, r.y_min)),
                        sc.Get(), &br))) {
                    bake_dc_->FillGeometry(fill_geo.Get(), br.Get());
                }
            }

            // Vertical silk volume sheen (v0..v3).
            {
                const D2D1_GRADIENT_STOP stops[3] = {
                    {0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, dark_wall ? 0.28f : 0.60f)},
                    {0.35f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)},
                    {1.00f, D2D1::ColorF(0.0f, 0.0f, 0.0f, dark_wall ? 0.18f : 0.08f)},
                };
                Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> sc;
                Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> br;
                if (SUCCEEDED(bake_dc_->CreateGradientStopCollection(stops, 3, &sc)) &&
                    SUCCEEDED(bake_dc_->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(
                            D2D1::Point2F(720.0f, r.y_min), D2D1::Point2F(720.0f, r.y_max)),
                        sc.Get(), &br))) {
                    bake_dc_->FillGeometry(fill_geo.Get(), br.Get());
                }
            }

            // Top specular hairline along upper curve.
            if (spec_br) {
                Microsoft::WRL::ComPtr<ID2D1PathGeometry> top_geo;
                Microsoft::WRL::ComPtr<ID2D1GeometrySink> top_sink;
                if (SUCCEEDED(factory->CreatePathGeometry(&top_geo)) && SUCCEEDED(top_geo->Open(&top_sink))) {
                    top_sink->BeginFigure(r.t0, D2D1_FIGURE_BEGIN_HOLLOW);
                    top_sink->AddBezier(D2D1::BezierSegment(r.t1, r.t2, r.t3));
                    top_sink->AddBezier(D2D1::BezierSegment(r.t4, r.t5, r.t6));
                    top_sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    if (SUCCEEDED(top_sink->Close())) {
                        bake_dc_->DrawGeometry(top_geo.Get(), spec_br.Get(), stroke_svg_w);
                    }
                }
            }
        }

        bake_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
        const HRESULT hr = bake_dc_->EndDraw();
        bake_dc_->SetTarget(nullptr);
        return SUCCEEDED(hr);
    }

    // Decodes the embedded Light or Dark studio JPEG wallpaper once per device via in-memory WIC.
    ID2D1Bitmap1* EnsureDecodedWallBitmap(bool dark_wall) noexcept {
        if (!bake_dc_) return nullptr;
        const size_t idx = dark_wall ? 1u : 0u;
        if (decoded_wall_src_[idx]) return decoded_wall_src_[idx].Get();
        if (decoded_wall_attempted_[idx]) return nullptr;
        decoded_wall_attempted_[idx] = true;

        std::vector<BYTE> pixels;
        UINT img_w = 0;
        UINT img_h = 0;
        {
            struct ComScope {
                bool uninit = false;
                ~ComScope() noexcept {
                    if (uninit) CoUninitialize();
                }
            } com_scope;

            Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
            HRESULT hr = CoCreateInstance(
                CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
            if (hr == CO_E_NOTINITIALIZED) {
                const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                if (SUCCEEDED(co_hr)) {
                    com_scope.uninit = true;
                }
                if (SUCCEEDED(co_hr) || co_hr == RPC_E_CHANGED_MODE) {
                    hr = CoCreateInstance(
                        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
                }
            }
            if (FAILED(hr) || !wic) return nullptr;

            const unsigned char* raw = dark_wall ? kThumbWallDarkJpg : kThumbWallLightJpg;
            const size_t raw_size = dark_wall ? sizeof(kThumbWallDarkJpg) : sizeof(kThumbWallLightJpg);
            if (!raw || raw_size == 0) return nullptr;

            std::vector<BYTE> jpeg_buf;
            try {
                jpeg_buf.assign(raw, raw + raw_size);
            } catch (...) {
                return nullptr;
            }

            Microsoft::WRL::ComPtr<IWICStream> stream;
            if (FAILED(wic->CreateStream(&stream)) || !stream) return nullptr;
            if (FAILED(stream->InitializeFromMemory(jpeg_buf.data(), static_cast<DWORD>(jpeg_buf.size())))) {
                return nullptr;
            }

            Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
            if (FAILED(wic->CreateDecoderFromStream(
                    stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) || !decoder) {
                return nullptr;
            }

            Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
            if (FAILED(decoder->GetFrame(0, &frame)) || !frame) return nullptr;

            Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
            if (FAILED(wic->CreateFormatConverter(&converter)) || !converter) return nullptr;
            if (FAILED(converter->Initialize(
                    frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                    WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                return nullptr;
            }

            if (FAILED(converter->GetSize(&img_w, &img_h)) || img_w == 0 || img_h == 0 ||
                img_w > 4096 || img_h > 4096) {
                return nullptr;
            }
            const UINT stride = img_w * 4u;
            const size_t byte_len = static_cast<size_t>(stride) * static_cast<size_t>(img_h);
            try {
                pixels.resize(byte_len);
            } catch (...) {
                return nullptr;
            }
            if (FAILED(converter->CopyPixels(nullptr, stride, static_cast<UINT>(byte_len), pixels.data()))) {
                return nullptr;
            }
        }

        const auto props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
        if (FAILED(bake_dc_->CreateBitmap(
                D2D1::SizeU(img_w, img_h), pixels.data(), img_w * 4u, &props, &bmp)) || !bmp) {
            return nullptr;
        }

        decoded_wall_src_[idx] = bmp;
        return decoded_wall_src_[idx].Get();
    }

    // Renders the studio 3D sculptural wallpaper into `target` using aspect-preserving center-fill
    // high-quality cubic resampling, falling back cleanly to the procedural ribbons if WIC fails.
    bool BakeStudioWallpaper(ID2D1Bitmap1* target,
                             uint32_t w_px,
                             uint32_t h_px,
                             bool dark_wall) noexcept {
        if (!bake_dc_ || !target || w_px == 0 || h_px == 0) return false;
        ID2D1Bitmap1* src_bmp = EnsureDecodedWallBitmap(dark_wall);
        if (!src_bmp) {
            return BakeSilkRibbonWallpaper(target, w_px, h_px, dark_wall);
        }

        const D2D1_SIZE_U src_sz = src_bmp->GetPixelSize();
        if (src_sz.width == 0 || src_sz.height == 0) {
            return BakeSilkRibbonWallpaper(target, w_px, h_px, dark_wall);
        }

        const float sw = static_cast<float>(src_sz.width);
        const float sh = static_cast<float>(src_sz.height);
        const float dw = static_cast<float>(w_px);
        const float dh = static_cast<float>(h_px);
        const float src_ar = sw / sh;
        const float dst_ar = dw / dh;

        D2D1_RECT_F src_rc{};
        if (dst_ar > src_ar) {
            // Destination is wider than source: keep full width, gently center-crop height.
            const float crop_h = sw / dst_ar;
            const float crop_y = (sh - crop_h) * 0.5f;
            src_rc = D2D1::RectF(0.0f, crop_y, sw, crop_y + crop_h);
        } else {
            // Destination is taller/narrower than source: keep full height, gently center-crop width.
            const float crop_w = sh * dst_ar;
            const float crop_x = (sw - crop_w) * 0.5f;
            src_rc = D2D1::RectF(crop_x, 0.0f, crop_x + crop_w, sh);
        }

        const D2D1_RECT_F dst_rc = D2D1::RectF(0.0f, 0.0f, dw, dh);
        bake_dc_->SetTarget(target);
        bake_dc_->SetDpi(96.0f, 96.0f);
        bake_dc_->SetUnitMode(D2D1_UNIT_MODE_DIPS);
        bake_dc_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        bake_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
        bake_dc_->BeginDraw();
        bake_dc_->DrawBitmap(
            src_bmp, &dst_rc, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, &src_rc);
        const HRESULT hr = bake_dc_->EndDraw();
        bake_dc_->SetTarget(nullptr);
        return SUCCEEDED(hr);
    }

    const BackdropSet* EnsureBackdrop(size_t slot_index,
                                      uint32_t w_px,
                                      uint32_t h_px,
                                      bool dark_wall,
                                      float scale,
                                      bool need_mica) noexcept {
        auto& slot = backdrop_slots_[slot_index];
        const int scale_q = static_cast<int>(std::lround(scale * 100.0f));
        const bool same_base = slot.wall &&
            slot.key.w_px == w_px && slot.key.h_px == h_px &&
            slot.key.dark_wall == dark_wall && slot.key.scale_q == scale_q;
        if (same_base && (!need_mica || slot.key.has_mica)) {
            return &slot;
        }

        if (!same_base) {
            slot.wall = CreateTargetBitmap(w_px, h_px);
            if (!slot.wall || !BakeStudioWallpaper(slot.wall.Get(), w_px, h_px, dark_wall)) {
                slot = {};
                return nullptr;
            }
            // Medium frost (for Classic Liquid style & Liquid Glass effect thumbnail)
            if (!BakeGaussianBlur(slot.wall.Get(), w_px, h_px, 2.7f * scale, 1.08f, slot.frost_mid)) {
                slot.frost_mid.Reset();
            }
            // Deep velvety frost (for Velvet Mist style)
            if (!BakeGaussianBlur(slot.wall.Get(), w_px, h_px, 8.2f * scale, 1.12f, slot.frost_heavy)) {
                slot.frost_heavy.Reset();
            }
            slot.key = BackdropKey{w_px, h_px, dark_wall, scale_q, false};
            ++backdrop_bake_count_;
        }

        if (need_mica && !slot.key.has_mica) {
            if (!BakeGaussianBlur(slot.wall.Get(), w_px, h_px, 4.2f * scale, 1.55f, slot.acrylic_blur)) {
                slot.acrylic_blur.Reset();
            }
            if (!BakeGaussianBlur(slot.wall.Get(), w_px, h_px, 16.5f * scale, 1.58f, slot.mica_blur)) {
                slot.mica_blur.Reset();
            }
            slot.key.has_mica = true;
        }
        return &slot;
    }

    // Draws subtle inner radial catchlight + top inner edge shine matching `paintLight()` in reference.
    static void DrawGlassInnerSheen(ID2D1DeviceContext* dc,
                                    ID2D1Factory* factory,
                                    const D2D1_RECT_F& rect_px,
                                    float radius_px,
                                    float scale,
                                    bool dark_wall,
                                    float glare_norm,
                                    float angle_deg) noexcept {
        if (!dc || !factory || glare_norm <= 0.01f) return;
        const float w = rect_px.right - rect_px.left;
        const float h = rect_px.bottom - rect_px.top;
        if (w < 4.0f || h < 4.0f) return;
        const float r = (std::min)({radius_px, w * 0.5f, h * 0.5f});

        Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> clip;
        if (FAILED(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(rect_px, r, r), &clip)) || !clip) {
            return;
        }
        dc->PushLayer(D2D1::LayerParameters1(rect_px, clip.Get()), nullptr);

        // Radial top-left catchlight glow along light angle.
        const float rad = (180.0f + angle_deg) * 0.01745329252f;
        const float cx = rect_px.left + w * (0.50f - std::sin(rad) * 0.42f);
        const float cy = rect_px.top + h * (0.50f + std::cos(rad) * 0.42f);
        const float peak = std::clamp(glare_norm * (dark_wall ? 0.14f : 0.22f), 0.0f, 0.32f);
        const D2D1_GRADIENT_STOP stops[3] = {
            {0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, peak)},
            {0.48f, D2D1::ColorF(1.0f, 1.0f, 1.0f, peak * 0.28f)},
            {1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)},
        };
        Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> sc;
        Microsoft::WRL::ComPtr<ID2D1RadialGradientBrush> rbr;
        if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 3, &sc)) &&
            SUCCEEDED(dc->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(
                    D2D1::Point2F(cx, cy), D2D1::Point2F(0.0f, 0.0f), w * 0.72f, h * 0.75f),
                sc.Get(), &rbr))) {
            dc->FillRectangle(rect_px, rbr.Get());
        }

        // Crisp 1px top catchlight line + subtle bottom inner shade.
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> top_br;
        const float top_a = std::clamp(glare_norm * (dark_wall ? 0.34f : 0.56f), 0.0f, 0.72f);
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, top_a), &top_br))) {
            const float pad = (std::min)(r * 0.75f, w * 0.32f);
            if (rect_px.right - rect_px.left > pad * 2.0f + 2.0f) {
                dc->DrawLine(
                    D2D1::Point2F(rect_px.left + pad, rect_px.top + 0.85f * scale),
                    D2D1::Point2F(rect_px.right - pad, rect_px.top + 0.85f * scale),
                    top_br.Get(), (std::max)(1.0f, 0.9f * scale));
            }
        }

        dc->PopLayer();
    }

    // Lush D2D fallback when GPU TileLiquidGlassRenderer is unavailable or disabled at build time.
    static void DrawGlassFallbackShape(ID2D1DeviceContext* dc,
                                       ID2D1Factory* factory,
                                       const BackdropSet& bg,
                                       uint32_t w_px,
                                       uint32_t h_px,
                                       const D2D1_RECT_F& shape_px,
                                       float radius_px,
                                       float scale,
                                       bool dark_wall,
                                       int frost_tier, // 0=clear, 1=mid, 2=heavy
                                       bool prism_boost,
                                       float glare_norm) noexcept {
        if (!dc || !factory || !bg.wall) return;
        const float w = shape_px.right - shape_px.left;
        const float h = shape_px.bottom - shape_px.top;
        const float r = (std::min)({radius_px, w * 0.5f, h * 0.5f});

        // Soft drop shadow beneath shape.
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> sh_br;
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, dark_wall ? 0.24f : 0.10f), &sh_br))) {
            for (int k = 1; k <= 3; ++k) {
                const float expand = static_cast<float>(k) * 1.4f * scale;
                const float dy = static_cast<float>(k) * 1.3f * scale;
                sh_br->SetOpacity((dark_wall ? 0.14f : 0.06f) / static_cast<float>(k));
                const D2D1_RECT_F sr = D2D1::RectF(
                    shape_px.left - expand * 0.5f, shape_px.top + dy,
                    shape_px.right + expand * 0.5f, shape_px.bottom + dy + expand * 0.6f);
                dc->FillRoundedRectangle(D2D1::RoundedRect(sr, r + expand * 0.3f, r + expand * 0.3f), sh_br.Get());
            }
        }

        Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> clip;
        if (FAILED(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(shape_px, r, r), &clip)) || !clip) {
            return;
        }
        dc->PushLayer(D2D1::LayerParameters1(shape_px, clip.Get()), nullptr);

        ID2D1Bitmap1* src = (frost_tier == 2 && bg.frost_heavy) ? bg.frost_heavy.Get()
                          : (frost_tier == 1 && bg.frost_mid) ? bg.frost_mid.Get()
                          : bg.wall.Get();
        // Slight radial magnification inside capsule simulates convex lens bend.
        const float zoom = prism_boost ? 1.18f : (frost_tier == 0 ? 1.10f : 1.06f);
        const float cx = (shape_px.left + shape_px.right) * 0.5f;
        const float cy = (shape_px.top + shape_px.bottom) * 0.5f;
        const D2D1_RECT_F full = D2D1::RectF(
            cx - cx * zoom, cy - cy * zoom,
            cx + (static_cast<float>(w_px) - cx) * zoom,
            cy + (static_cast<float>(h_px) - cy) * zoom);
        dc->DrawBitmap(src, full, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);

        // Body tint.
        const float tint_a = frost_tier == 2 ? (dark_wall ? 0.34f : 0.42f)
                           : frost_tier == 1 ? (dark_wall ? 0.18f : 0.22f)
                           : (dark_wall ? 0.05f : 0.07f);
        const D2D1_COLOR_F tint = dark_wall
            ? D2D1::ColorF(0.08f, 0.10f, 0.16f, tint_a)
            : D2D1::ColorF(0.98f, 0.99f, 1.00f, tint_a);
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> tint_br;
        if (SUCCEEDED(dc->CreateSolidColorBrush(tint, &tint_br))) {
            dc->FillRectangle(shape_px, tint_br.Get());
        }

        if (prism_boost) {
            // Subtle spectral rainbow inner rim for fallback Prism visibility.
            const D2D1_GRADIENT_STOP pstops[4] = {
                {0.00f, D2D1::ColorF(0.35f, 0.85f, 1.00f, 0.45f)},
                {0.35f, D2D1::ColorF(0.75f, 0.45f, 1.00f, 0.35f)},
                {0.70f, D2D1::ColorF(1.00f, 0.45f, 0.65f, 0.42f)},
                {1.00f, D2D1::ColorF(1.00f, 0.88f, 0.40f, 0.45f)},
            };
            Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> psc;
            Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> pbr;
            if (SUCCEEDED(dc->CreateGradientStopCollection(pstops, 4, &psc)) &&
                SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(shape_px.left, shape_px.top),
                        D2D1::Point2F(shape_px.right, shape_px.bottom)),
                    psc.Get(), &pbr))) {
                const D2D1_RECT_F inner = D2D1::RectF(
                    shape_px.left + 2.0f * scale, shape_px.top + 2.0f * scale,
                    shape_px.right - 2.0f * scale, shape_px.bottom - 2.0f * scale);
                dc->DrawRoundedRectangle(D2D1::RoundedRect(inner, (std::max)(0.0f, r - 2.0f * scale), (std::max)(0.0f, r - 2.0f * scale)),
                                         pbr.Get(), 2.2f * scale);
            }
        }

        dc->PopLayer();

        DrawGlassInnerSheen(dc, factory, shape_px, r, scale, dark_wall, glare_norm, prism_boost ? -38.0f : -45.0f);
        DrawGlassCapsuleSpecularRim(dc, shape_px, r, scale, dark_wall, true);
    }

    static void ComputeDiagonalLightOrigin(float angle_deg,
                                           const D2D1_RECT_F& rect_px,
                                           float& lx,
                                           float& ly) noexcept {
        const float w = (std::max)(1.0f, rect_px.right - rect_px.left);
        const float h = (std::max)(1.0f, rect_px.bottom - rect_px.top);
        // angle_deg = -45 => top-left diagonal (-0.707, -0.707); -38 => steeper top-left.
        const float rad = (angle_deg - 90.0f) * 0.01745329252f;
        const float dx = std::cos(rad);
        const float dy = std::sin(rad);
        const float step = 0.42f * (std::min)(w, h);
        lx = std::clamp(0.5f + (dx * step) / w, 0.02f, 0.98f);
        ly = std::clamp(0.5f + (dy * step) / h, 0.02f, 0.98f);
    }

    // Draws the miniature inset window chrome (.plate::before titlebar bar + .plate::after right pane card).
    static void DrawMiniWindowChrome(ID2D1DeviceContext* dc,
                                     const D2D1_RECT_F& plate_px,
                                     float scale,
                                     bool dark_wall,
                                     bool liquid_translucent) noexcept {
        const float pw = plate_px.right - plate_px.left;
        const float ph = plate_px.bottom - plate_px.top;
        if (pw < 18.0f * scale || ph < 14.0f * scale) return;

        // Top-left titlebar bar pill (.plate::before)
        const float bar_w = std::clamp(pw * 0.24f, 12.0f * scale, 24.0f * scale);
        const float bar_h = (std::max)(2.0f, 3.0f * scale);
        const D2D1_RECT_F bar_rc = D2D1::RectF(
            plate_px.left + 7.0f * scale,
            plate_px.top + 7.0f * scale,
            plate_px.left + 7.0f * scale + bar_w,
            plate_px.top + 7.0f * scale + bar_h);
        const D2D1_COLOR_F bar_col = dark_wall
            ? D2D1::ColorF(0.84f, 0.89f, 0.96f, liquid_translucent ? 0.50f : 0.36f)
            : D2D1::ColorF(0.35f, 0.39f, 0.45f, liquid_translucent ? 0.46f : 0.42f);
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br;
        if (SUCCEEDED(dc->CreateSolidColorBrush(bar_col, &br))) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(bar_rc, bar_h * 0.5f, bar_h * 0.5f), br.Get());
        }

        // Right-side mini pane card (.plate::after)
        const float pane_w = std::clamp(pw * 0.42f, 14.0f * scale, pw * 0.48f);
        const float inset = 6.0f * scale;
        const D2D1_RECT_F pane_rc = D2D1::RectF(
            plate_px.right - inset - pane_w,
            plate_px.top + inset,
            plate_px.right - inset,
            plate_px.bottom - inset);
        if (pane_rc.right > pane_rc.left + 4.0f && pane_rc.bottom > pane_rc.top + 4.0f) {
            const float pr = (liquid_translucent ? 4.5f : 3.0f) * scale;
            const D2D1_COLOR_F pane_fill = liquid_translucent
                ? (dark_wall ? D2D1::ColorF(0.14f, 0.17f, 0.24f, 0.52f)
                             : D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.58f))
                : (dark_wall ? SrgbHex(0x2A2D33, 0.94f)
                             : SrgbHex(0xFFFFFF, 0.95f));
            const D2D1_COLOR_F pane_stroke = liquid_translucent
                ? (dark_wall ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f)
                             : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.65f))
                : (dark_wall ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f)
                             : SrgbHex(0xE2E6EB, 1.0f));
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> fill_br;
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> stroke_br;
            if (SUCCEEDED(dc->CreateSolidColorBrush(pane_fill, &fill_br))) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(pane_rc, pr, pr), fill_br.Get());
            }
            if (SUCCEEDED(dc->CreateSolidColorBrush(pane_stroke, &stroke_br))) {
                dc->DrawRoundedRectangle(D2D1::RoundedRect(pane_rc, pr, pr), stroke_br.Get(), (std::max)(1.0f, 0.85f * scale));
            }
        }
    }

    bool BakeEffectThumb(EffectCacheEntry& entry,
                         const EffectKey& key,
                         const BackdropSet& bg,
                         int effect_index,
                         float scale,
                         float radius_dip,
                         D2D1_COLOR_F accent,
                         const WindowGlassSettings& glass_settings) noexcept {
        Microsoft::WRL::ComPtr<ID2D1Factory> factory;
        bake_dc_->GetFactory(&factory);
        if (!factory) return false;

        if (!entry.bitmap || entry.bitmap->GetPixelSize().width != key.w_px ||
            entry.bitmap->GetPixelSize().height != key.h_px) {
            entry.bitmap = CreateTargetBitmap(key.w_px, key.h_px);
            if (!entry.bitmap) return false;
        }

        const float W = static_cast<float>(key.w_px);
        const float H = static_cast<float>(key.h_px);
        const D2D1_RECT_F full_px = D2D1::RectF(0.0f, 0.0f, W, H);
        const float outer_r = (std::min)({radius_dip * scale, W * 0.5f, H * 0.5f});

        Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> outer_clip;
        if (FAILED(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(full_px, outer_r, outer_r), &outer_clip))) {
            return false;
        }

        bake_dc_->SetTarget(entry.bitmap.Get());
        bake_dc_->SetDpi(96.0f, 96.0f);
        bake_dc_->SetUnitMode(D2D1_UNIT_MODE_DIPS);
        bake_dc_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        bake_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
        bake_dc_->BeginDraw();
        bake_dc_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        bake_dc_->PushLayer(D2D1::LayerParameters1(full_px, outer_clip.Get()), nullptr);

        // 1. Crisp sweeping silk-ribbon wallpaper backdrop.
        bake_dc_->DrawBitmap(bg.wall.Get(), full_px, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);

        // 2. Miniature inset window plate (.plate).
        const float inset_x = std::clamp(W * 0.11f, 8.0f * scale, 14.0f * scale);
        const float inset_y = std::clamp(H * 0.15f, 8.0f * scale, 12.0f * scale);
        const D2D1_RECT_F plate_px = D2D1::RectF(inset_x, inset_y, W - inset_x, H - inset_y);
        const float plate_r = (effect_index == 4 ? 9.0f : 5.5f) * scale;

        const D2D1_COLOR_F title_col = key.dark_wall ? SrgbHex(0x1C1F24) : SrgbHex(0xEEF1F5);
        const D2D1_COLOR_F accent_clean = D2D1::ColorF(accent.r, accent.g, accent.b, 1.0f);

        if (effect_index == 4) {
            // 液态玻璃: REAL GPU TileLiquidGlassRenderer window plate over silk ribbons!
            bool gpu_drawn = false;
#ifdef PULSE_WINDOW_GLASS
            Microsoft::WRL::ComPtr<ID2D1Factory1> factory1;
            if (SUCCEEDED(factory.As(&factory1)) && factory1) {
                WindowGlassSettings s = glass_settings;
                s.Normalize();
                desktop::render::TileGlassConfig cfg{};
                cfg.corner_radius_dip = plate_r / scale;
                cfg.dark_appearance = key.dark_wall;
                cfg.index_of_refraction = std::clamp(static_cast<float>(s.ior) + 0.14f, 1.44f, 2.05f);
                cfg.bezel_slope = 2.85f;
                cfg.refraction_strength = 0.88f;
                cfg.bezel_ratio = 0.34f;
                cfg.bezel_min_dip = 5.5f;
                cfg.bezel_max_dip = 14.0f;
                cfg.max_displacement_dip = 22.0f;
                cfg.enable_chromatic_aberration = true;
                cfg.chromatic_spread = std::clamp(0.11f + static_cast<float>(s.dispersion) * 0.008f, 0.11f, 0.30f);
                // Keep the Liquid Glass effect tile crystal-clear & luminous so refraction pops unmistakably.
                cfg.sharp_sampling = (s.frost < 12);
                cfg.frost_amount = std::clamp(0.06f + static_cast<float>(s.frost) * 0.0032f, 0.06f, 0.28f);
                cfg.min_blur_dip = (s.frost < 12) ? 0.0f : (3.8f + static_cast<float>(s.frost) * 0.045f);
                cfg.vibrancy = 1.62f;
                const float tint_a = key.dark_wall ? 0.12f : 0.14f;
                cfg.tint = key.dark_wall
                    ? D2D1::ColorF(0.08f, 0.10f, 0.16f, tint_a)
                    : D2D1::ColorF(0.97f, 0.985f, 1.00f, tint_a);
                cfg.white_veil_alpha = key.dark_wall ? 0.03f : 0.07f;
                cfg.dither_noise_alpha = 0.012f;
                cfg.enable_surface_rim = true;
                cfg.rim_intensity = 1.24f;
                cfg.enable_drop_shadow = true;
                cfg.shadow_blur_dip = 7.0f;
                cfg.shadow_offset_y_dip = 3.5f;
                cfg.shadow_opacity = key.dark_wall ? 0.48f : 0.24f;

                const D2D1_RECT_F plate_dip = D2D1::RectF(
                    plate_px.left / scale, plate_px.top / scale,
                    plate_px.right / scale, plate_px.bottom / scale);
                float lx = -1.0f, ly = -1.0f;
                ComputeDiagonalLightOrigin(static_cast<float>(s.angle), plate_px, lx, ly);

                ID2D1Bitmap1* frost_src = (s.frost >= 40 && bg.frost_heavy) ? bg.frost_heavy.Get() : bg.frost_mid.Get();
                bake_dc_->SetDpi(96.0f * scale, 96.0f * scale);
                bake_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
                glass_renderer_.BeginFrame();
                gpu_drawn = glass_renderer_.DrawTile(
                    factory1.Get(), bake_dc_.Get(),
                    bg.wall.Get(), key.w_px, key.h_px,
                    key.w_px, key.h_px,
                    0.0f, 0.0f, scale,
                    plate_dip, cfg, 1.0f, /*draw_rim=*/true,
                    lx, ly,
                    frost_src, frost_src ? key.w_px : 0u, frost_src ? key.h_px : 0u);
                glass_renderer_.EndFrame();
                bake_dc_->SetDpi(96.0f, 96.0f);
                bake_dc_->SetUnitMode(D2D1_UNIT_MODE_DIPS);
                bake_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
            }
#else
            (void)glass_settings;
#endif
            if (!gpu_drawn) {
                DrawGlassFallbackShape(bake_dc_.Get(), factory.Get(), bg, key.w_px, key.h_px,
                                       plate_px, plate_r, scale, key.dark_wall, 0, false, 1.0f);
            } else {
                DrawGlassInnerSheen(bake_dc_.Get(), factory.Get(), plate_px, plate_r, scale,
                                    key.dark_wall, 0.95f, -45.0f);
            }
            DrawMiniWindowChrome(bake_dc_.Get(), plate_px, scale, key.dark_wall, /*liquid_translucent=*/true);
        } else {
            // Soft subtle elevation shadow under the mini window plate.
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> sh_br;
            if (SUCCEEDED(bake_dc_->CreateSolidColorBrush(
                    D2D1::ColorF(0.0f, 0.0f, 0.0f, key.dark_wall ? 0.34f : 0.14f), &sh_br))) {
                const D2D1_RECT_F sh_rc = D2D1::RectF(
                    plate_px.left, plate_px.top + 2.0f * scale,
                    plate_px.right, plate_px.bottom + 2.5f * scale);
                bake_dc_->FillRoundedRectangle(D2D1::RoundedRect(sh_rc, plate_r, plate_r), sh_br.Get());
            }

            Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> plate_clip;
            if (SUCCEEDED(factory->CreateRoundedRectangleGeometry(
                    D2D1::RoundedRect(plate_px, plate_r, plate_r), &plate_clip)) && plate_clip) {
                bake_dc_->PushLayer(D2D1::LayerParameters1(plate_px, plate_clip.Get()), nullptr);

                if (effect_index == 0) {
                    // 无: Solid opaque mini window cleanly blocking the silk ribbons.
                    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br;
                    if (SUCCEEDED(bake_dc_->CreateSolidColorBrush(title_col, &br))) {
                        bake_dc_->FillRectangle(plate_px, br.Get());
                    }
                } else if (effect_index == 1) {
                    // 亚克力: Medium Gaussian-blurred ribbons + translucent theme tint + fine frost sheen.
                    if (bg.acrylic_blur) {
                        bake_dc_->DrawBitmap(bg.acrylic_blur.Get(), full_px, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    }
                    const float tint_a = key.dark_wall ? 0.54f : 0.36f;
                    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br;
                    if (SUCCEEDED(bake_dc_->CreateSolidColorBrush(WithAlpha(title_col, tint_a), &br))) {
                        bake_dc_->FillRectangle(plate_px, br.Get());
                    }
                    // Subtle frosted micro-sheen characteristic of Acrylic noise/luminosity.
                    const D2D1_GRADIENT_STOP fstops[2] = {
                        {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, key.dark_wall ? 0.08f : 0.10f)},
                        {1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)},
                    };
                    Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> sc;
                    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> fbr;
                    if (SUCCEEDED(bake_dc_->CreateGradientStopCollection(fstops, 2, &sc)) &&
                        SUCCEEDED(bake_dc_->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(
                                D2D1::Point2F(plate_px.left, plate_px.top),
                                D2D1::Point2F(plate_px.right, plate_px.bottom)),
                            sc.Get(), &fbr))) {
                        bake_dc_->FillRectangle(plate_px, fbr.Get());
                    }
                } else if (effect_index == 2) {
                    // Mica: Heavily diffused atmospheric wallpaper glow + soft neutral surface tint.
                    if (bg.mica_blur) {
                        bake_dc_->DrawBitmap(bg.mica_blur.Get(), full_px, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    }
                    const D2D1_COLOR_F mica_tint = MixColor(title_col, accent_clean, 0.08f);
                    const float tint_a = key.dark_wall ? 0.74f : 0.64f;
                    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br;
                    if (SUCCEEDED(bake_dc_->CreateSolidColorBrush(WithAlpha(mica_tint, tint_a), &br))) {
                        bake_dc_->FillRectangle(plate_px, br.Get());
                    }
                } else {
                    // Mica Alt: Heavily diffused glow + noticeably richer accent-blended tint.
                    if (bg.mica_blur) {
                        bake_dc_->DrawBitmap(bg.mica_blur.Get(), full_px, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    }
                    const D2D1_COLOR_F alt_tint = MixColor(title_col, accent_clean, key.dark_wall ? 0.34f : 0.32f);
                    const float tint_a = key.dark_wall ? 0.68f : 0.62f;
                    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br;
                    if (SUCCEEDED(bake_dc_->CreateSolidColorBrush(WithAlpha(alt_tint, tint_a), &br))) {
                        bake_dc_->FillRectangle(plate_px, br.Get());
                    }
                }

                DrawMiniWindowChrome(bake_dc_.Get(), plate_px, scale, key.dark_wall, /*liquid_translucent=*/false);
                bake_dc_->PopLayer();
            }

            // Crisp hairline outline on the mini window plate.
            const D2D1_COLOR_F plate_stroke = key.dark_wall
                ? D2D1::ColorF(1.0f, 1.0f, 1.0f, effect_index == 1 ? 0.22f : 0.14f)
                : D2D1::ColorF(0.06f, 0.09f, 0.14f, effect_index == 0 ? 0.14f : 0.11f);
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> pstroke_br;
            if (SUCCEEDED(bake_dc_->CreateSolidColorBrush(plate_stroke, &pstroke_br))) {
                bake_dc_->DrawRoundedRectangle(D2D1::RoundedRect(plate_px, plate_r, plate_r),
                                               pstroke_br.Get(), (std::max)(1.0f, 0.9f * scale));
            }
        }

        // Disabled effect wash (e.g. Mica unsupported on older Windows).
        if (!key.enabled) {
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> dim_br;
            const D2D1_COLOR_F dim = key.dark_wall
                ? D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.55f)
                : D2D1::ColorF(0.94f, 0.95f, 0.97f, 0.58f);
            if (SUCCEEDED(bake_dc_->CreateSolidColorBrush(dim, &dim_br))) {
                bake_dc_->FillRectangle(full_px, dim_br.Get());
            }
        }

        bake_dc_->PopLayer();

        const HRESULT hr = bake_dc_->EndDraw();
        bake_dc_->SetTarget(nullptr);
        if (FAILED(hr)) return false;

        entry.key = key;
        ++thumb_bake_count_;
        return true;
    }

    bool BakeStyleThumb(StyleCacheEntry& entry,
                        const StyleKey& key,
                        const BackdropSet& bg,
                        int preset_index,
                        float scale,
                        float radius_dip) noexcept {
        Microsoft::WRL::ComPtr<ID2D1Factory> factory;
        bake_dc_->GetFactory(&factory);
        if (!factory) return false;

        if (!entry.bitmap || entry.bitmap->GetPixelSize().width != key.w_px ||
            entry.bitmap->GetPixelSize().height != key.h_px) {
            entry.bitmap = CreateTargetBitmap(key.w_px, key.h_px);
            if (!entry.bitmap) return false;
        }

        const float W = static_cast<float>(key.w_px);
        const float H = static_cast<float>(key.h_px);
        const D2D1_RECT_F full_px = D2D1::RectF(0.0f, 0.0f, W, H);
        const float outer_r = (std::min)({radius_dip * scale, W * 0.5f, H * 0.5f});

        Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> outer_clip;
        if (FAILED(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(full_px, outer_r, outer_r), &outer_clip))) {
            return false;
        }

        bake_dc_->SetTarget(entry.bitmap.Get());
        bake_dc_->SetDpi(96.0f, 96.0f);
        bake_dc_->SetUnitMode(D2D1_UNIT_MODE_DIPS);
        bake_dc_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        bake_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
        bake_dc_->BeginDraw();
        bake_dc_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        bake_dc_->PushLayer(D2D1::LayerParameters1(full_px, outer_clip.Get()), nullptr);

        // 1. Crisp sweeping silk-ribbon wallpaper backdrop.
        bake_dc_->DrawBitmap(bg.wall.Get(), full_px, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);

        // 2. Centered floating rounded-capsule droplet pill (.mpill: ~17% side margins, ~59% height).
        const float pill_mx = W * 0.17f;
        const float pill_h = std::clamp(H * 0.59f, 22.0f * scale, H - 14.0f * scale);
        const float pill_top = (H - pill_h) * 0.5f;
        const D2D1_RECT_F pill_px = D2D1::RectF(pill_mx, pill_top, W - pill_mx, pill_top + pill_h);
        const float pill_r = pill_h * 0.5f;

        bool gpu_drawn = false;
        float glare_norm = 0.90f;
        float angle_deg = -45.0f;

#ifdef PULSE_WINDOW_GLASS
        Microsoft::WRL::ComPtr<ID2D1Factory1> factory1;
        if (SUCCEEDED(factory.As(&factory1)) && factory1) {
            desktop::render::TileGlassConfig cfg{};
            cfg.corner_radius_dip = pill_r / scale;
            cfg.dark_appearance = key.dark_wall;
            cfg.enable_surface_rim = true;
            cfg.enable_drop_shadow = true;
            cfg.dither_noise_alpha = 0.012f;

            ID2D1Bitmap1* frost_src = nullptr;

            switch (preset_index) {
            case 0: // 清透水滴 (preset 5): crystal-clear water-drop capsule, sharp bent ribbons, crisp rim
                cfg.sharp_sampling = true;
                cfg.frost_amount = 0.04f;
                cfg.min_blur_dip = 0.0f;
                cfg.index_of_refraction = 1.44f;
                cfg.bezel_slope = 2.65f;
                cfg.refraction_strength = 0.80f;
                cfg.bezel_ratio = 0.34f;
                cfg.bezel_min_dip = 5.0f;
                cfg.bezel_max_dip = 11.5f;
                cfg.max_displacement_dip = 16.0f;
                cfg.enable_chromatic_aberration = true;
                cfg.chromatic_spread = 0.08f;
                cfg.vibrancy = 1.46f;
                cfg.tint = key.dark_wall
                    ? D2D1::ColorF(0.08f, 0.10f, 0.16f, 0.04f)
                    : D2D1::ColorF(0.98f, 0.99f, 1.00f, 0.05f);
                cfg.white_veil_alpha = key.dark_wall ? 0.02f : 0.05f;
                cfg.rim_intensity = 1.16f;
                cfg.shadow_blur_dip = 7.0f;
                cfg.shadow_offset_y_dip = 4.0f;
                cfg.shadow_opacity = key.dark_wall ? 0.48f : 0.22f;
                glare_norm = 0.92f;
                angle_deg = -45.0f;
                break;

            case 1: // 标准液态 (preset 1): balanced creamy softening + clear curved bevel refraction
                cfg.sharp_sampling = false;
                cfg.frost_amount = 0.24f; // < 0.30 keeps radiant clear_style specular rim
                cfg.min_blur_dip = 8.4f;  // frost_mix ~ 0.77 blending cleanly to frost_mid
                cfg.index_of_refraction = 1.48f;
                cfg.bezel_slope = 2.60f;
                cfg.refraction_strength = 0.82f;
                cfg.bezel_ratio = 0.36f;
                cfg.bezel_min_dip = 5.5f;
                cfg.bezel_max_dip = 12.5f;
                cfg.max_displacement_dip = 18.0f;
                cfg.enable_chromatic_aberration = true;
                cfg.chromatic_spread = 0.08f;
                cfg.vibrancy = 1.38f;
                cfg.tint = key.dark_wall
                    ? D2D1::ColorF(0.08f, 0.10f, 0.16f, 0.20f)
                    : D2D1::ColorF(0.97f, 0.985f, 1.00f, 0.24f);
                cfg.white_veil_alpha = key.dark_wall ? 0.03f : 0.09f;
                cfg.rim_intensity = 1.02f;
                cfg.shadow_blur_dip = 7.5f;
                cfg.shadow_offset_y_dip = 4.0f;
                cfg.shadow_opacity = key.dark_wall ? 0.50f : 0.24f;
                frost_src = bg.frost_mid.Get();
                glare_norm = 0.84f;
                angle_deg = -45.0f;
                break;

            case 2: // 柔雾凝脂 (preset 3): deep creamy velvety frost diffusing ribbons into pastel glow
                cfg.sharp_sampling = false;
                cfg.frost_amount = 0.62f;
                cfg.min_blur_dip = 11.0f; // frost_mix = 1.00 -> 100% silky velvety frost_heavy
                cfg.index_of_refraction = 1.36f;
                cfg.bezel_slope = 2.20f;
                cfg.refraction_strength = 0.56f;
                cfg.bezel_ratio = 0.30f;
                cfg.bezel_min_dip = 4.5f;
                cfg.bezel_max_dip = 10.0f;
                cfg.max_displacement_dip = 11.0f;
                cfg.enable_chromatic_aberration = true;
                cfg.chromatic_spread = 0.04f;
                cfg.vibrancy = 1.24f;
                cfg.tint = key.dark_wall
                    ? D2D1::ColorF(0.11f, 0.13f, 0.19f, 0.38f)
                    : D2D1::ColorF(0.97f, 0.985f, 1.00f, 0.44f);
                cfg.white_veil_alpha = key.dark_wall ? 0.05f : 0.16f;
                cfg.rim_intensity = 0.80f;
                cfg.shadow_blur_dip = 8.0f;
                cfg.shadow_offset_y_dip = 4.0f;
                cfg.shadow_opacity = key.dark_wall ? 0.52f : 0.25f;
                frost_src = bg.frost_heavy.Get();
                glare_norm = 0.70f;
                angle_deg = -45.0f;
                break;

            case 3: // 流光棱镜 (preset 2): razor-clear interior + deep jewel bevel + refined RGB dispersion + luminous glare
            default:
                cfg.sharp_sampling = true;
                cfg.frost_amount = 0.0f;
                cfg.min_blur_dip = 0.0f;
                cfg.index_of_refraction = 1.78f;
                cfg.bezel_slope = 3.05f;
                cfg.refraction_strength = 0.96f;
                cfg.bezel_ratio = 0.44f;
                cfg.bezel_min_dip = 8.5f;
                cfg.bezel_max_dip = 18.5f;
                cfg.max_displacement_dip = 23.0f;
                cfg.enable_chromatic_aberration = true;
                cfg.chromatic_spread = 0.28f;
                cfg.vibrancy = 1.68f;
                cfg.tint = key.dark_wall
                    ? D2D1::ColorF(0.06f, 0.08f, 0.14f, 0.03f)
                    : D2D1::ColorF(0.98f, 0.99f, 1.00f, 0.03f);
                cfg.white_veil_alpha = key.dark_wall ? 0.02f : 0.04f;
                cfg.rim_intensity = 1.38f;
                cfg.shadow_blur_dip = 8.5f;
                cfg.shadow_offset_y_dip = 4.5f;
                cfg.shadow_opacity = key.dark_wall ? 0.56f : 0.26f;
                glare_norm = 1.15f;
                angle_deg = -38.0f;
                break;
            }

            const D2D1_RECT_F pill_dip = D2D1::RectF(
                pill_px.left / scale, pill_px.top / scale,
                pill_px.right / scale, pill_px.bottom / scale);
            float lx = -1.0f, ly = -1.0f;
            ComputeDiagonalLightOrigin(angle_deg, pill_px, lx, ly);

            bake_dc_->SetDpi(96.0f * scale, 96.0f * scale);
            bake_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
            glass_renderer_.BeginFrame();
            gpu_drawn = glass_renderer_.DrawTile(
                factory1.Get(), bake_dc_.Get(),
                bg.wall.Get(), key.w_px, key.h_px,
                key.w_px, key.h_px,
                0.0f, 0.0f, scale,
                pill_dip, cfg, 1.0f, /*draw_rim=*/true,
                lx, ly,
                frost_src, frost_src ? key.w_px : 0u, frost_src ? key.h_px : 0u);
            glass_renderer_.EndFrame();
            bake_dc_->SetDpi(96.0f, 96.0f);
            bake_dc_->SetUnitMode(D2D1_UNIT_MODE_DIPS);
            bake_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
        }
#endif

        if (!gpu_drawn) {
            const int tier = preset_index == 2 ? 2 : preset_index == 1 ? 1 : 0;
            DrawGlassFallbackShape(bake_dc_.Get(), factory.Get(), bg, key.w_px, key.h_px,
                                   pill_px, pill_r, scale, key.dark_wall, tier, preset_index == 3, glare_norm);
        } else {
            DrawGlassInnerSheen(bake_dc_.Get(), factory.Get(), pill_px, pill_r, scale,
                                key.dark_wall, glare_norm, angle_deg);
            // Delicate jewel-like caustic edge glint on Prism to complement GPU RGB dispersion without neon clipping.
            if (preset_index == 3) {
                const D2D1_GRADIENT_STOP pstops[4] = {
                    {0.00f, D2D1::ColorF(0.42f, 0.90f, 1.00f, key.dark_wall ? 0.24f : 0.18f)},
                    {0.34f, D2D1::ColorF(0.70f, 0.50f, 1.00f, key.dark_wall ? 0.14f : 0.11f)},
                    {0.68f, D2D1::ColorF(1.00f, 0.48f, 0.74f, key.dark_wall ? 0.20f : 0.14f)},
                    {1.00f, D2D1::ColorF(1.00f, 0.86f, 0.46f, key.dark_wall ? 0.24f : 0.18f)},
                };
                Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> psc;
                Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> pbr;
                if (SUCCEEDED(bake_dc_->CreateGradientStopCollection(pstops, 4, &psc)) &&
                    SUCCEEDED(bake_dc_->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(
                            D2D1::Point2F(pill_px.left, pill_px.top),
                            D2D1::Point2F(pill_px.right, pill_px.bottom)),
                        psc.Get(), &pbr))) {
                    const float inset = 1.75f * scale;
                    const D2D1_RECT_F ir = D2D1::RectF(
                        pill_px.left + inset, pill_px.top + inset,
                        pill_px.right - inset, pill_px.bottom - inset);
                    const float irad = (std::max)(0.0f, pill_r - inset);
                    bake_dc_->DrawRoundedRectangle(D2D1::RoundedRect(ir, irad, irad),
                                                   pbr.Get(), (std::max)(1.0f, 1.2f * scale));
                }
            }
        }

        // Subtle hairline inner rim on the outer thumbnail so bright light ribbons separate cleanly from light cards.
        {
            const D2D1_COLOR_F rim = key.dark_wall
                ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f)
                : D2D1::ColorF(0.06f, 0.09f, 0.14f, 0.09f);
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br;
            if (SUCCEEDED(bake_dc_->CreateSolidColorBrush(rim, &br))) {
                const float inset = 0.5f * scale;
                const D2D1_RECT_F ir = D2D1::RectF(inset, inset, W - inset, H - inset);
                bake_dc_->DrawRoundedRectangle(D2D1::RoundedRect(ir, (std::max)(0.0f, outer_r - inset), (std::max)(0.0f, outer_r - inset)),
                                               br.Get(), (std::max)(1.0f, 0.85f * scale));
            }
        }

        bake_dc_->PopLayer();

        const HRESULT hr = bake_dc_->EndDraw();
        bake_dc_->SetTarget(nullptr);
        if (FAILED(hr)) return false;

        entry.key = key;
        ++thumb_bake_count_;
        return true;
    }

    ID2D1Device* bound_device_ = nullptr;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> bake_dc_;
    Microsoft::WRL::ComPtr<ID2D1Effect> blur_fx_;
    Microsoft::WRL::ComPtr<ID2D1Effect> sat_fx_;
    std::array<Microsoft::WRL::ComPtr<ID2D1Bitmap1>, 2> decoded_wall_src_{};
    std::array<bool, 2> decoded_wall_attempted_{false, false};
    std::array<BackdropSet, 2> backdrop_slots_{};
    std::array<EffectCacheEntry, 5> effect_cache_{};
    std::array<StyleCacheEntry, 4> style_cache_{};
#ifdef PULSE_WINDOW_GLASS
    desktop::render::TileLiquidGlassRenderer glass_renderer_;
#endif
    uint64_t backdrop_bake_count_ = 0;
    uint64_t thumb_bake_count_ = 0;
};

} // namespace pulse::ui
