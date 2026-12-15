#pragma once
// window_glass_surface.h — Unified GPU Tahoe Liquid Glass engine for Pulse windows:
//   - Optical config builders aligned 1:1 to desktop::render::MakeTileGlassConfig
//   - WindowGlassFrostCache (0-bake Clear/Prism, non-blocking async 16x16 luma, 64x64 static CPU mip)
//   - Shared detail::GlassLayerEngine (L0+L1+L2 plan, integer L0 cutout, SOURCE_COPY L0, Rim-Only strips)
//   - WindowRefractedUnderlay (0-cache live WGC/video), WindowGlassPlate (static wallpaper), MenuFlyoutGlass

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
#include <cstdio>
#include <cstring>
#include <span>

namespace pulse::ui {

namespace detail {
inline Microsoft::WRL::ComPtr<ID2D1Bitmap1> MakeGlassBitmap(
    ID2D1DeviceContext* dc, uint32_t w, uint32_t h, D2D1_BITMAP_OPTIONS opts) noexcept {
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
    const auto bp = D2D1::BitmapProperties1(
        opts, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
    return SUCCEEDED(dc->CreateBitmap({w, h}, nullptr, 0, &bp, &bmp)) ? bmp : nullptr;
}
inline Microsoft::WRL::ComPtr<ID2D1Factory1> QueryD2dFactory1(ID2D1DeviceContext* dc) noexcept {
    Microsoft::WRL::ComPtr<ID2D1Factory> base; Microsoft::WRL::ComPtr<ID2D1Factory1> f1;
    if (dc) { dc->GetFactory(&base); if (base) base.As(&f1); }
    return f1;
}
struct ScopedDcState {
    ID2D1DeviceContext* dc; float dx = 96.f, dy = 96.f; D2D1_UNIT_MODE unit; D2D1_MATRIX_3X2_F xf{};
    explicit ScopedDcState(ID2D1DeviceContext* c) noexcept : dc(c), unit(c->GetUnitMode()) { dc->GetDpi(&dx, &dy); dc->GetTransform(&xf); }
    ~ScopedDcState() noexcept { dc->SetTransform(xf); dc->SetUnitMode(unit); dc->SetDpi(dx, dy); }
    void SetPixels96() noexcept { dc->SetDpi(96.f, 96.f); dc->SetUnitMode(D2D1_UNIT_MODE_PIXELS); dc->SetTransform(D2D1::Matrix3x2F::Identity()); }
    void SetDips(float s) noexcept { dc->SetUnitMode(D2D1_UNIT_MODE_DIPS); dc->SetDpi(96.f * s, 96.f * s); dc->SetTransform(D2D1::Matrix3x2F::Identity()); }
};
template <class Fn>
inline bool DrawOnTarget(ID2D1DeviceContext* dc, ID2D1Bitmap1* t, Fn&& fn) noexcept {
    dc->SetTarget(t); dc->SetDpi(96.f, 96.f); dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->BeginDraw(); fn();
    const HRESULT hr = dc->EndDraw(); dc->SetTarget(nullptr);
    return SUCCEEDED(hr);
}
inline void SyncLumaPanels(WindowGlassLumaGrid* grid, const WindowGlassSettings& s, std::span<const GlassPanelSpec> panels) noexcept {
    if (!grid) return;
    grid->SetGlassSettings(s); grid->ClearPanelZones();
    for (const auto& p : panels)
        if (p.rect_dip.right > p.rect_dip.left && p.rect_dip.bottom > p.rect_dip.top) grid->MarkPanelZone(p.zone_id);
}
} // namespace detail

inline float WindowGlassQuarterBlurSigma(const WindowGlassSettings& settings, float scale) noexcept {
    auto s = settings; s.Normalize();
    static constexpr float kQ[4] = {2.35f, 3.60f, 5.20f, 1.85f};
    const float q = s.custom ? (1.80f + 3.90f * std::clamp(s.frost / 100.f, 0.f, 1.f)) : kQ[detail::GlassPresetSlot(s.preset)];
    return std::clamp(q * std::clamp(scale, 0.75f, 2.5f), 1.0f, 14.0f);
}

inline desktop::render::TileGlassConfig WindowTileGlassConfig(const WindowGlassSettings& settings, float, bool dark) noexcept {
    auto s = settings; s.Normalize();
    desktop::model::BeautifySettings o{};
    desktop::model::ApplyGlassPreset(uint8_t(s.preset), o);
    o.dark_mode = dark; o.card_opacity_percent = uint8_t(std::clamp(s.opacity, 0, 100));
    if (s.custom) {
        o.glass_reference = false; o.glass_preset = 4; o.glass_thickness = uint8_t(s.thickness);
        o.glass_ior_x100 = uint16_t(std::lround(s.ior * 100.0));
        o.glass_dispersion = uint8_t(s.dispersion); o.glass_glare = uint8_t(s.glare); o.glass_frost = uint8_t(s.frost);
    }
    auto cfg = desktop::render::MakeTileGlassConfig(o, 10.0f);
    cfg.enable_drop_shadow = cfg.sharp_sampling = false; cfg.dark_appearance = dark;
    cfg.enable_surface_rim = true; cfg.dither_noise_alpha = 0.020f;
    if (!s.custom) { cfg.tint = TintGlass(cfg.tint, dark); return cfg; }

    const float f = std::clamp(s.frost / 100.f, 0.f, 1.f), ef = (s.frost <= 4) ? 0.f : (s.frost - 4) / 96.f;
    const float op = std::clamp(s.opacity / 100.f, 0.f, 1.f), bf = dark ? 0.16f : 0.08f;
    cfg.min_blur_dip = 12.6f * ef; cfg.frost_amount = std::clamp(bf + (0.98f - bf) * ef, 0.f, 0.98f);
    cfg.vibrancy = std::clamp(1.72f + 0.16f * (1.f - f), 1.64f, 1.90f);
    cfg.bezel_min_dip = 6.0f; cfg.bezel_max_dip = std::clamp(cfg.bezel_max_dip, 10.f, 36.f);
    cfg.max_displacement_dip = std::clamp(28.f + s.thickness * 0.92f, 24.f, 64.f);
    cfg.rim_intensity = std::clamp(cfg.rim_intensity * 1.24f, 0.f, 1.36f);
    cfg.enable_chromatic_aberration = cfg.chromatic_spread > 0.001f;
    const float hi = (op > 0.60f) ? ((op - 0.60f) / 0.40f) : 0.f;
    const float os = (op <= 0.60f) ? (0.40f + 0.60f * (op / 0.60f)) : (1.f + 0.36f * hi);
    const float ba = std::clamp(WindowGlassShellVeilRange(s).min_veil * os + hi * 0.28f, 0.04f, 0.72f);
    cfg.tint = TintGlass(dark ? D2D1_COLOR_F{0.078f, 0.090f, 0.122f, ba} : D2D1_COLOR_F{0.985f, 0.992f, 1.f, ba}, dark);
    cfg.white_veil_alpha = dark ? 0.f : ((0.075f + 0.045f * f) * (0.70f + 0.30f * op));
    return cfg;
}

inline desktop::render::TileGlassConfig WindowTileGlassShellConfig(
    const WindowGlassSettings& s, const GlassBackdropZoneMetrics& m, float corner_radius_dip = 8.0f) noexcept {
    auto cfg = WindowTileGlassConfig(s, 1.0f, m.light_ink);
    cfg.corner_radius_dip = std::max(0.0f, corner_radius_dip); cfg.tint = m.VeilTintColor();
    if (s.custom) cfg.white_veil_alpha = m.light_ink ? 0.f : ((0.075f + 0.045f * WindowGlassFrostTier(s)) * (1.f - m.dark_t));
    return cfg;
}

inline desktop::render::TileGlassConfig WindowTileGlassPanelConfig(
    const WindowGlassSettings& s, const GlassBackdropZoneMetrics& m, const GlassPanelSpec& spec) noexcept {
    const auto res = ResolveGlassPanelSpec(spec, s);
    const float ft = WindowGlassFrostTier(s);
    auto cfg = WindowTileGlassConfig(s, 1.0f, m.light_ink);
    cfg.corner_radius_dip = std::max(0.0f, res.radius_dip); cfg.tint = m.VeilTintColor();
    cfg.min_blur_dip += std::max(0.0f, res.extra_blur_dip);
    const bool clear = !s.custom && (s.preset == 5 || s.preset == 2), flat = (res.bezel_scale <= 0.01f);
    if (flat) {
        if (clear) {
            cfg.bezel_min_dip = 5.f; cfg.bezel_max_dip = 12.f; cfg.refraction_strength = std::min(cfg.refraction_strength, 0.50f);
            cfg.max_displacement_dip = std::min(cfg.max_displacement_dip, 24.f); cfg.chromatic_spread *= 0.80f;
        } else {
            cfg.refraction_strength = cfg.max_displacement_dip = cfg.chromatic_spread = 0.f;
            cfg.bezel_min_dip = cfg.bezel_max_dip = 1.f; cfg.vibrancy = 1.68f - 0.12f * ft;
        }
    } else {
        const float bs = std::clamp(res.bezel_scale, 0.10f, 1.50f);
        cfg.bezel_min_dip = std::max(5.f, cfg.bezel_min_dip * bs); cfg.bezel_max_dip = std::clamp(cfg.bezel_max_dip * bs, 12.f, 26.f);
        cfg.max_displacement_dip = std::clamp(cfg.max_displacement_dip * bs, 22.f, 48.f);
        cfg.chromatic_spread *= std::min(1.f, bs); cfg.vibrancy = std::clamp(cfg.vibrancy + 0.04f, 1.68f, 2.04f);
    }
    cfg.enable_chromatic_aberration = (cfg.chromatic_spread > 0.001f);
    if (!clear && cfg.frost_amount < 0.30f) cfg.frost_amount = std::min(0.24f, cfg.frost_amount + (flat ? 0.05f : 0.04f));
    if (s.custom) cfg.white_veil_alpha = m.light_ink ? 0.f : (((flat ? 0.065f : (m.mixed ? 0.10f : 0.08f)) + (flat ? 0.045f : 0.05f) * ft) * (1.f - m.dark_t));
    cfg.enable_drop_shadow = !flat && res.elevated; cfg.shadow_blur_dip = 18.f; cfg.shadow_offset_y_dip = 8.f;
    cfg.shadow_opacity = m.light_ink ? 0.38f : 0.22f; cfg.enable_surface_rim = res.draw_rim;
    cfg.rim_intensity = !res.draw_rim ? 0.f : flat ? (cfg.rim_intensity * (clear ? 1.f : (0.86f - 0.14f * ft)))
                                                   : std::min(1.34f, cfg.rim_intensity * 1.05f);
    return cfg;
}

inline bool WindowGlassNeedsFrostTexture(const WindowGlassSettings& settings, std::span<const GlassPanelSpec> panels) noexcept {
    auto s = settings; s.Normalize();
    auto needs = [](bool sharp, float fa, float mb) noexcept { return !sharp && std::max(0.6f + 11.f * std::clamp(fa, 0.f, 1.f), mb) > 2.6f; };
    const auto lb = WindowTileGlassConfig(s, 1.f, false), db = WindowTileGlassConfig(s, 1.f, true);
    if (needs(lb.sharp_sampling, lb.frost_amount, lb.min_blur_dip) || needs(db.sharp_sampling, db.frost_amount, db.min_blur_dip)) return true;
    const bool clear = !s.custom && (s.preset == 5 || s.preset == 2);
    const float mf = std::max(lb.frost_amount, db.frost_amount), mmb = std::max(lb.min_blur_dip, db.min_blur_dip);
    for (const auto& sp : panels) {
        if (sp.rect_dip.right <= sp.rect_dip.left || sp.rect_dip.bottom <= sp.rect_dip.top) continue;
        const auto res = ResolveGlassPanelSpec(sp, s);
        const float pf = (!clear && mf < 0.30f) ? std::min(0.24f, mf + (res.bezel_scale <= 0.01f ? 0.05f : 0.04f)) : mf;
        if (needs(false, pf, mmb + std::max(0.f, res.extra_blur_dip))) return true;
    }
    return false;
}

inline void ComputeGlassLightOrigin(const WindowGlassSettings& s, POINT org, const D2D1_RECT_F& b, bool allow_ptr, float& lx, float& ly) noexcept {
    lx = ly = -1.f;
    const float w = b.right - b.left, h = b.bottom - b.top;
    if (w <= 1.f || h <= 1.f) return;
    if (s.angle != -45) {
        const float rad = (s.angle - 90) * 0.01745329252f, r = 0.48f * std::min(w, h);
        lx = 0.5f + r * std::cos(rad) / w; ly = 0.5f + r * std::sin(rad) / h;
    }
    POINT pt{};
    if (allow_ptr && s.pointer && GetCursorPos(&pt)) {
        const float x = (pt.x - org.x) - b.left, y = (pt.y - org.y) - b.top;
        if (x >= 0.f && x < w && y >= 0.f && y < h) { lx = x / w; ly = y / h; }
    }
}

class WindowGlassFrostCache {
public:
    static constexpr uint32_t kStaticMipSide = 64;
    struct FrostResult { ID2D1Bitmap1* bitmap = nullptr; uint32_t width = 0, height = 0; };

    void Reset() noexcept {
        bake_dc_.Reset(); scale_fx_.Reset(); blur_fx_.Reset();
        fs_ = {}; ls_ = {}; mip_source_.Reset(); mip_valid_ = false;
        bound_device_ = nullptr; bound_gpu_ = nullptr;
    }
    uint64_t BakeCount() const noexcept { return bake_count_; }
    uint32_t AllocWidth() const noexcept { return fs_.alloc_w; }
    uint32_t AllocHeight() const noexcept { return fs_.alloc_h; }
    bool IsLiveStream(uint64_t now_ms = 0) const noexcept {
        if (!ls_.live || ls_.gen_tick == 0) return false;
        const uint64_t now = now_ms ? now_ms : GetTickCount64();
        return now >= ls_.gen_tick && (now - ls_.gen_tick) < 180u;
    }
    // Under an active live stream (60Hz video/WGC), incoming frames naturally harvest the 80ms
    // throttled luma readback; reporting pending would kill fg_cache_bmp_ & PartialRedrawSafe.
    bool LumaPending(uint64_t serial) const noexcept {
        if (IsLiveStream()) return false;
        return ls_.pending || ls_.deferred || (serial != 0 && ls_.luma_gen != serial);
    }

    void TrimCaches(uint32_t w, uint32_t h) noexcept {
        if (!fs_.bmp) return;
        const uint32_t qw = w ? std::max(16u, (w + 3u) / 4u) : 0u, qh = h ? std::max(16u, (h + 3u) / 4u) : 0u;
        if (!qw || !qh || uint64_t(fs_.alloc_w) * fs_.alloc_h * 2u > uint64_t(qw) * qh * 3u) fs_ = {};
    }

    FrostResult Bake(ID2D1DeviceContext* dc, ID2D1Bitmap1* source, float sigma_q, bool force_rebake, uint64_t source_gen = 0) noexcept {
        if (!EnsureDevice(dc) || !source) return {};
        const auto sz = source->GetPixelSize();
        if (!sz.width || !sz.height) return {};
        const uint32_t qw = std::max(16u, (sz.width + 3u) / 4u), qh = std::max(16u, (sz.height + 3u) / 4u);
        const float sigma = std::clamp(sigma_q, 1.0f, 16.0f);
        const bool gen_ok = (source_gen != 0) ? (fs_.gen == source_gen) : (fs_.gen == 0);
        if (!force_rebake && fs_.bmp && fs_.src.Get() == source && fs_.src_w == sz.width && fs_.src_h == sz.height &&
            fs_.w == qw && fs_.h == qh && std::fabs(fs_.sigma - sigma) < 0.05f && gen_ok)
            return {fs_.bmp.Get(), fs_.w, fs_.h};

        if (!fs_.bmp || qw > fs_.alloc_w || qh > fs_.alloc_h) {
            const uint32_t aw = std::max(qw, fs_.alloc_w), ah = std::max(qh, fs_.alloc_h);
            fs_.bmp = detail::MakeGlassBitmap(bake_dc_.Get(), aw, ah, D2D1_BITMAP_OPTIONS_TARGET);
            if (!fs_.bmp) { fs_.alloc_w = fs_.alloc_h = 0; return {}; }
            fs_.alloc_w = aw; fs_.alloc_h = ah;
        }
        if (!scale_fx_ && SUCCEEDED(bake_dc_->CreateEffect(CLSID_D2D1Scale, &scale_fx_))) {
            scale_fx_->SetValue(D2D1_SCALE_PROP_INTERPOLATION_MODE, D2D1_SCALE_INTERPOLATION_MODE_LINEAR);
            scale_fx_->SetValue(D2D1_SCALE_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
        }
        if (!blur_fx_ && SUCCEEDED(bake_dc_->CreateEffect(CLSID_D2D1GaussianBlur, &blur_fx_))) {
            blur_fx_->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_SPEED);
            blur_fx_->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
        }
        if (!scale_fx_ || !blur_fx_) return {};
        scale_fx_->SetInput(0, source);
        scale_fx_->SetValue(D2D1_SCALE_PROP_SCALE, D2D1::Vector2F(float(qw) / sz.width, float(qh) / sz.height));
        Microsoft::WRL::ComPtr<ID2D1Image> scaled; scale_fx_->GetOutput(&scaled);
        blur_fx_->SetInput(0, scaled.Get()); blur_fx_->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, sigma);
        const bool ok = detail::DrawOnTarget(bake_dc_.Get(), fs_.bmp.Get(), [&] {
            bake_dc_->DrawImage(blur_fx_.Get(), {0, 0}, {0, 0, float(qw), float(qh)}, D2D1_INTERPOLATION_MODE_LINEAR, D2D1_COMPOSITE_MODE_SOURCE_COPY);
        });
        scale_fx_->SetInput(0, nullptr); blur_fx_->SetInput(0, nullptr);
        if (!ok) return {};
        fs_.w = qw; fs_.h = qh; fs_.src = source; fs_.src_w = sz.width; fs_.src_h = sz.height;
        fs_.gen = source_gen; fs_.sigma = sigma; ++bake_count_;
        return {fs_.bmp.Get(), fs_.w, fs_.h};
    }

    void SampleLumaFromBitmap(ID2D1DeviceContext* dc, ID2D1Bitmap1* src_bmp, uint32_t sw, uint32_t sh,
                              WindowGlassLumaGrid& grid, const D2D1_RECT_F& crop_px, bool async_live,
                              ID3D11Device* gpu = nullptr, HWND notify_hwnd = nullptr, UINT frame_msg = 0,
                              uint64_t source_gen = 0, bool suppress_notify = false) noexcept {
        if (!EnsureDevice(dc) || !src_bmp || !sw || !sh) return;
        D2D1_RECT_F sr{std::clamp(crop_px.left, 0.f, float(sw)), std::clamp(crop_px.top, 0.f, float(sh)),
                       std::clamp(crop_px.right, 0.f, float(sw)), std::clamp(crop_px.bottom, 0.f, float(sh))};
        if (sr.right <= sr.left + 0.5f || sr.bottom <= sr.top + 0.5f) sr = {0.f, 0.f, float(sw), float(sh)};

        const uint64_t now = GetTickCount64();
        if (source_gen && source_gen != ls_.seen_gen) { ls_.live = (ls_.gen_tick && (now - ls_.gen_tick) < 120u); ls_.gen_tick = now; ls_.seen_gen = source_gen; }
        else if (ls_.gen_tick && (now - ls_.gen_tick) >= 180u) ls_.live = false;
        const bool crop_chg = std::fabs(sr.left - ls_.crop.left) > 0.5f || std::fabs(sr.top - ls_.crop.top) > 0.5f ||
                              std::fabs(sr.right - ls_.crop.right) > 0.5f || std::fabs(sr.bottom - ls_.crop.bottom) > 0.5f;
        const bool gen_chg = (source_gen == 0) || (source_gen != ls_.luma_gen);
        constexpr uint32_t kS = uint32_t(WindowGlassLumaGrid::kGridSide);
        const D2D1_RECT_F dst{0.f, 0.f, float(kS), float(kS)};
        auto draw_16 = [&]() noexcept {
            return detail::DrawOnTarget(bake_dc_.Get(), ls_.rt.Get(), [&] {
                bake_dc_->DrawBitmap(src_bmp, &dst, 1.f, D2D1_INTERPOLATION_MODE_MULTI_SAMPLE_LINEAR, &sr);
            });
        };

        if (gpu && EnsureD3dStaging(gpu, kS)) {
            Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx; gpu->GetImmediateContext(&ctx);
            if (ctx) {
                auto map_slot = [&](unsigned slot, UINT flags, bool& shifted) noexcept {
                    D3D11_MAPPED_SUBRESOURCE m{};
                    if (FAILED(ctx->Map(ls_.stage[slot].Get(), 0, D3D11_MAP_READ, flags, &m))) return false;
                    shifted = grid.UpdateGridPbgra(static_cast<const uint8_t*>(m.pData), m.RowPitch, kS);
                    ctx->Unmap(ls_.stage[slot].Get(), 0);
                    return true;
                };
                bool shifted = false;
                if (!async_live || !grid.Valid()) {
                    ls_.pending = ls_.deferred = ls_.harvest_posted = false;
                    if (draw_16()) { ctx->CopyResource(ls_.stage[0].Get(), ls_.tex.Get()); if (map_slot(0, 0, shifted)) { ls_.rb_tick = now; ls_.luma_gen = source_gen; ls_.crop = sr; } }
                    return;
                }
                if (ls_.pending && map_slot(ls_.slot, D3D11_MAP_FLAG_DO_NOT_WAIT, shifted)) {
                    ls_.pending = ls_.harvest_posted = false;
                    if (shifted && !suppress_notify && !ls_.live && notify_hwnd && frame_msg) PostMessageW(notify_hwnd, frame_msg, 0, 0);
                }
                if (!ls_.pending && (gen_chg || crop_chg || ls_.deferred)) {
                    if (now - ls_.rb_tick >= 80u) {
                        if (draw_16()) {
                            ls_.slot ^= 1u; ctx->CopyResource(ls_.stage[ls_.slot].Get(), ls_.tex.Get());
                            ls_.pending = true; ls_.deferred = false; ls_.rb_tick = now; ls_.luma_gen = source_gen; ls_.crop = sr;
                            if (!suppress_notify && !ls_.live && !ls_.harvest_posted && (source_gen != 0 || crop_chg) && notify_hwnd && frame_msg) {
                                ls_.harvest_posted = true; PostMessageW(notify_hwnd, frame_msg, 0, 0);
                            }
                        }
                    } else {
                        ls_.deferred = true;
                    }
                }
                return;
            }
        }
        if (async_live && grid.Valid()) {
            if (!gen_chg && !crop_chg && !ls_.deferred) return;
            if (now - ls_.rb_tick < 100u) { ls_.deferred = true; return; }
        }
        if (ls_.from_d3d) { ls_.rt.Reset(); ls_.from_d3d = false; }
        if (!ls_.rt) ls_.rt = detail::MakeGlassBitmap(bake_dc_.Get(), kS, kS, D2D1_BITMAP_OPTIONS_TARGET);
        if (!ls_.cpu) ls_.cpu = detail::MakeGlassBitmap(bake_dc_.Get(), kS, kS, D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW);
        if (ReadD2dMapped(ls_.rt.Get(), ls_.cpu.Get(), src_bmp, kS, &sr, [&](const D2D1_MAPPED_RECT& m) {
                grid.UpdateGridPbgra(m.bits, m.pitch, kS);
            })) { ls_.deferred = false; ls_.rb_tick = now; ls_.luma_gen = source_gen; ls_.crop = sr; }
    }

    bool SampleStaticWallpaperCpu(ID2D1DeviceContext* dc, ID2D1Bitmap1* source, WindowGlassLumaGrid& grid,
                                  float u0, float v0, float u1, float v1) noexcept {
        if (!EnsureDevice(dc) || !source) return false;
        if (!mip_valid_ || mip_source_.Get() != source) {
            mip_valid_ = false; mip_source_.Reset();
            auto rt = detail::MakeGlassBitmap(bake_dc_.Get(), kStaticMipSide, kStaticMipSide, D2D1_BITMAP_OPTIONS_TARGET);
            auto cpu = detail::MakeGlassBitmap(bake_dc_.Get(), kStaticMipSide, kStaticMipSide, D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW);
            if (!ReadD2dMapped(rt.Get(), cpu.Get(), source, kStaticMipSide, nullptr, [&](const D2D1_MAPPED_RECT& m) {
                    for (uint32_t y = 0; y < kStaticMipSide; ++y)
                        std::memcpy(static_mip_.data() + y * kStaticMipSide, m.bits + size_t(y) * m.pitch, kStaticMipSide * 4u);
                })) return false;
            mip_source_ = source; mip_valid_ = true;
        }
        u0 = std::clamp(u0, 0.f, 1.f); u1 = std::clamp(u1, u0, 1.f); v0 = std::clamp(v0, 0.f, 1.f); v1 = std::clamp(v1, v0, 1.f);
        if (u1 - u0 < 1e-4f || v1 - v0 < 1e-4f) { u0 = v0 = 0.f; u1 = v1 = 1.f; }
        constexpr size_t kS = WindowGlassLumaGrid::kGridSide;
        std::array<uint32_t, kS * kS> out{};
        for (size_t gy = 0; gy < kS; ++gy) {
            const uint32_t y0 = std::min(kStaticMipSide - 1u, uint32_t(std::floor((v0 + float(gy) / kS * (v1 - v0)) * kStaticMipSide)));
            const uint32_t y1 = std::clamp(uint32_t(std::ceil((v0 + float(gy + 1u) / kS * (v1 - v0)) * kStaticMipSide)), y0 + 1u, kStaticMipSide);
            for (size_t gx = 0; gx < kS; ++gx) {
                const uint32_t x0 = std::min(kStaticMipSide - 1u, uint32_t(std::floor((u0 + float(gx) / kS * (u1 - u0)) * kStaticMipSide)));
                const uint32_t x1 = std::clamp(uint32_t(std::ceil((u0 + float(gx + 1u) / kS * (u1 - u0)) * kStaticMipSide)), x0 + 1u, kStaticMipSide);
                uint32_t sb = 0, sg = 0, sr = 0, sa = 0, n = (x1 - x0) * (y1 - y0);
                for (uint32_t y = y0; y < y1; ++y)
                    for (uint32_t x = x0; x < x1; ++x) {
                        const uint32_t p = static_mip_[y * kStaticMipSide + x];
                        sb += p & 255u; sg += (p >> 8) & 255u; sr += (p >> 16) & 255u; sa += p >> 24;
                    }
                const uint32_t h = n >> 1;
                out[gy * kS + gx] = ((sb + h) / n) | (((sg + h) / n) << 8) | (((sr + h) / n) << 16) | (((sa + h) / n) << 24);
            }
        }
        grid.UpdateGridPbgra(reinterpret_cast<const uint8_t*>(out.data()), uint32_t(kS * 4u), kS);
        return true;
    }

private:
    struct FrostState {
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp, src;
        uint32_t alloc_w = 0, alloc_h = 0, w = 0, h = 0, src_w = 0, src_h = 0;
        uint64_t gen = 0; float sigma = -1.f;
    };
    struct LumaState {
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> rt, cpu;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex, stage[2];
        uint64_t rb_tick = 0, luma_gen = 0, seen_gen = 0, gen_tick = 0;
        bool pending = false, deferred = false, harvest_posted = false, from_d3d = false, live = false;
        unsigned slot = 0; D2D1_RECT_F crop{};
    };

    template <class Fn>
    bool ReadD2dMapped(ID2D1Bitmap1* rt, ID2D1Bitmap1* cpu, ID2D1Bitmap1* src, uint32_t side, const D2D1_RECT_F* crop, Fn&& fn) noexcept {
        const D2D1_RECT_F dst{0.f, 0.f, float(side), float(side)};
        if (!rt || !cpu || !detail::DrawOnTarget(bake_dc_.Get(), rt, [&] { bake_dc_->DrawBitmap(src, &dst, 1.f, D2D1_INTERPOLATION_MODE_MULTI_SAMPLE_LINEAR, crop); }) ||
            FAILED(cpu->CopyFromBitmap(nullptr, rt, nullptr))) return false;
        D2D1_MAPPED_RECT m{};
        if (FAILED(cpu->Map(D2D1_MAP_OPTIONS_READ, &m))) return false;
        fn(m); cpu->Unmap();
        return true;
    }
    bool EnsureDevice(ID2D1DeviceContext* dc) noexcept {
        Microsoft::WRL::ComPtr<ID2D1Device> dev; if (!dc) return false; dc->GetDevice(&dev); if (!dev) return false;
        if (dev.Get() != bound_device_) { Reset(); bound_device_ = dev.Get(); }
        if (!bake_dc_ && FAILED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &bake_dc_))) return false;
        return bake_dc_ != nullptr;
    }
    bool EnsureD3dStaging(ID3D11Device* gpu, uint32_t kS) noexcept {
        if (gpu != bound_gpu_ || !ls_.from_d3d) { ls_.rt.Reset(); ls_.cpu.Reset(); ls_.tex.Reset(); ls_.stage[0].Reset(); ls_.stage[1].Reset(); ls_.pending = ls_.from_d3d = false; bound_gpu_ = gpu; }
        if (ls_.tex && ls_.rt && ls_.stage[0] && ls_.stage[1]) return true;
        D3D11_TEXTURE2D_DESC d{kS, kS, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        if (SUCCEEDED(gpu->CreateTexture2D(&d, nullptr, &ls_.tex)) && ls_.tex) {
            Microsoft::WRL::ComPtr<IDXGISurface> surf;
            const auto bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
            if (SUCCEEDED(ls_.tex.As(&surf)) && SUCCEEDED(bake_dc_->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &ls_.rt))) ls_.from_d3d = true;
        }
        d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        gpu->CreateTexture2D(&d, nullptr, &ls_.stage[0]); gpu->CreateTexture2D(&d, nullptr, &ls_.stage[1]);
        return ls_.tex && ls_.rt && ls_.stage[0] && ls_.stage[1];
    }

    ID2D1Device* bound_device_ = nullptr; ID3D11Device* bound_gpu_ = nullptr;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> bake_dc_;
    Microsoft::WRL::ComPtr<ID2D1Effect> scale_fx_, blur_fx_;
    FrostState fs_{}; LumaState ls_{};
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> mip_source_;
    std::array<uint32_t, kStaticMipSide * kStaticMipSide> static_mip_{};
    bool mip_valid_ = false; uint64_t bake_count_ = 0;
};

namespace detail {
inline GlassBackdropZoneMetrics StatelessFallbackMetrics(bool dark, const WindowGlassSettings& s, float lo, float hi) noexcept {
    WindowGlassLumaGrid tmp; tmp.SetGlassSettings(s); return tmp.SampleZone({0, 0, 1, 1}, {1, 1}, dark, -1, lo, hi);
}
inline size_t ComputeL0CutoutStripsPx(std::span<const GlassPanelSpec> panels, const D2D1_RECT_F& clip_px,
                                      float s, std::array<D2D1_RECT_F, 24>& out_strips) noexcept {
    const float cl = std::ceil(clip_px.left), ct = std::ceil(clip_px.top), cr = std::floor(clip_px.right), cb = std::floor(clip_px.bottom);
    if (cr <= cl + 32.f || cb <= ct + 32.f) return 0;
    std::array<D2D1_RECT_F, 24> cur{}; cur[0] = {cl, ct, cr, cb}; size_t cnt = 1; bool any_cut = false;
    for (const auto& sp : panels) {
        const float w = sp.rect_dip.right - sp.rect_dip.left, h = sp.rect_dip.bottom - sp.rect_dip.top;
        if (w < 4.f || h < 4.f) continue;
        const float r_px = std::clamp(sp.radius_dip, 0.f, std::min(w, h) * 0.5f) * s;
        const float hl = std::max(cl, std::ceil(sp.rect_dip.left * s + 2.f)), ht = std::max(ct, std::ceil(sp.rect_dip.top * s + r_px + 2.f));
        const float hr = std::min(cr, std::floor(sp.rect_dip.right * s - 2.f)), hb = std::min(cb, std::floor(sp.rect_dip.bottom * s - r_px - 2.f));
        if (hr <= hl + 16.f || hb <= ht + 16.f || (hr - hl) * (hb - ht) < 4096.f) continue;
        std::array<D2D1_RECT_F, 24> next{}; size_t ncnt = 0; bool overflow = false;
        auto push = [&](float l, float t, float r, float b) { if (r <= l || b <= t) return; if (ncnt < next.size()) next[ncnt++] = {l, t, r, b}; else overflow = true; };
        for (size_t i = 0; i < cnt; ++i) {
            const auto& a = cur[i];
            const float il = std::max(a.left, hl), it = std::max(a.top, ht), ir = std::min(a.right, hr), ib = std::min(a.bottom, hb);
            if (ir <= il || ib <= it) { push(a.left, a.top, a.right, a.bottom); continue; }
            push(a.left, a.top, a.right, it); push(a.left, ib, a.right, a.bottom);
            push(a.left, it, il, ib);         push(ir, it, a.right, ib);
        }
        if (!overflow) { cur = next; cnt = ncnt; any_cut = true; }
    }
    if (!any_cut || !cnt) return 0;
    for (size_t i = 0; i < cnt; ++i) out_strips[i] = cur[i];
    return cnt;
}

struct SavedVeils {
    D2D1_COLOR_F shell{}; float shell_vib = 1.f;
    std::array<D2D1_COLOR_F, WindowGlassLumaGrid::kMaxPanelVeils> p_tint{};
    std::array<float, WindowGlassLumaGrid::kMaxPanelVeils> p_vib{};
    void ApplyTo(WindowGlassLumaGrid* grid) const noexcept {
        if (!grid) return;
        if (shell.a > 0.001f) grid->SetShellVeil(shell, shell_vib);
        for (size_t i = 0; i < p_tint.size(); ++i)
            if (p_tint[i].a > 0.001f) grid->SetPanelVeil(int(i), p_tint[i], p_vib[i]);
    }
};

struct GlassLayerPlan {
    static constexpr size_t kMaxPanels = 8;
    struct Entry { GlassPanelSpec spec{}; desktop::render::TileGlassConfig cfg{}; };
    D2D1_RECT_F win_dip{};
    desktop::render::TileGlassConfig shell_cfg{};
    std::array<Entry, kMaxPanels> panels{};
    size_t panel_count = 0;
    SavedVeils veils{};
};

// The shader applies a white veil after tinting, followed by zero-mean noise
// around 50% gray. Fold both into the sampled backdrop, never the draw config.
inline D2D1_COLOR_F ClearPanelTextTint(const desktop::render::TileGlassConfig& cfg) noexcept {
    const float white = cfg.white_veil_alpha * std::min(1.f, 2.f * std::max(0.15f, cfg.frost_amount));
    const float noise = cfg.dither_noise_alpha;
    const float tint = cfg.tint.a * (1.f - white) * (1.f - noise);
    const float neutral = white * (1.f - noise) + 0.5f * noise;
    const float alpha = tint + white * (1.f - noise) + noise;
    if (alpha <= 0.f) return {};
    return {(cfg.tint.r * tint + neutral) / alpha, (cfg.tint.g * tint + neutral) / alpha,
            (cfg.tint.b * tint + neutral) / alpha, alpha};
}

// Distinguish a busy pane from one edge cutting through the filename.
// The latter needs help only inside the pane, not across the shell.
inline float ClearPanelPatternWeight(const WindowGlassLumaGrid& grid, D2D1_RECT_F win,
                                     const GlassPanelSpec& panel, float* name_edge = nullptr) noexcept {
    if (name_edge) *name_edge = 0.f;
    const float step = (win.right - win.left) / WindowGlassLumaGrid::kGridSide;
    const auto& r = panel.rect_dip;
    if (step <= 0.f || r.right - r.left < 3.f * step) return 0.f;
    float weight = 0.f, crossings = 0.f;
    for (float f : {0.2f, 0.5f, 0.8f}) {
        const float y = r.top + (r.bottom - r.top) * f;
        float previous = 0.f, edges = 0.f, low = 1.f, high = 0.f;
        bool have_previous = false;
        for (size_t i = 0; i < WindowGlassLumaGrid::kGridSide; ++i) {
            const float x = win.left + (float(i) + 0.5f) * step;
            if (x < r.left || x >= r.right) continue;
            const auto bg = grid.ClearBackdropAt({x - 0.5f, y - 0.5f, x + 0.5f, y + 0.5f},
                win, static_cast<GlassZoneId>(panel.zone_id));
            const float luma = desktop::render::text_contrast::PerceivedLuma({bg.r, bg.g, bg.b});
            // The details renderer samples up to 168 DIPs after the icon.
            // A cell straddling an endpoint averages the two sides of an
            // edge. Include the neighbouring centre to see its full extent.
            if (x + step >= r.left + 48.f && x - step < r.left + 216.f) {
                low = std::min(low, luma);
                high = std::max(high, luma);
            }
            if (have_previous) edges += std::max(0.f, std::fabs(luma - previous) - 0.34f);
            previous = luma;
            have_previous = true;
        }
        weight += std::clamp(edges - 0.8f, 0.f, 1.f);
        crossings += std::clamp((std::min(0.46f - low, high - 0.46f) - 0.06f) * 8.f, 0.f, 1.f);
    }
    if (name_edge) *name_edge = std::clamp((crossings - 1.f) * 0.5f, 0.f, 1.f);
    return weight / 3.f;
}

inline GlassLayerPlan ComputeGlassLayerPlan(const D2D1_RECT_F& window_px, float scale, float shell_radius_dip, bool theme_dark,
                                            std::span<const GlassPanelSpec> panels, const WindowGlassSettings& settings,
                                            WindowGlassLumaGrid* luma_grid) noexcept {
    GlassLayerPlan plan{};
    const float s = std::max(0.5f, scale);
    plan.win_dip = GlassRectPxToDip(window_px, s);
    const D2D1_SIZE_F win_sz = GlassSizePxToDip(window_px, s);
    const auto sr = WindowGlassShellVeilRange(settings);
    const auto shell_m = luma_grid ? luma_grid->SampleZone(plan.win_dip, win_sz, theme_dark, GlassZoneId::Shell, sr.min_veil, sr.max_veil)
                                   : StatelessFallbackMetrics(theme_dark, settings, sr.min_veil, sr.max_veil);
    plan.shell_cfg = WindowTileGlassShellConfig(settings, shell_m, shell_radius_dip);
    if (luma_grid) luma_grid->SetShellVeil(plan.shell_cfg.tint, plan.shell_cfg.vibrancy);
    plan.veils = {plan.shell_cfg.tint, plan.shell_cfg.vibrancy, {}, {}};

    float strongest_pattern = 0.f;
    for (const auto& spec : panels) {
        if (plan.panel_count >= GlassLayerPlan::kMaxPanels) break;
        if (spec.rect_dip.right <= spec.rect_dip.left || spec.rect_dip.bottom <= spec.rect_dip.top) continue;
        const auto res = ResolveGlassPanelSpec(spec, settings);
        const auto pm = luma_grid ? luma_grid->SampleZone(res.rect_dip, win_sz, theme_dark, res.zone_id, res.min_veil_alpha, res.max_veil_alpha)
                                  : StatelessFallbackMetrics(theme_dark, settings, res.min_veil_alpha, res.max_veil_alpha);
        auto pcfg = WindowTileGlassPanelConfig(settings, pm, res);
        const bool clear_list = !settings.custom && settings.preset == 5 &&
            (res.zone_id == int(GlassZoneId::FilePane) || res.zone_id == int(GlassZoneId::FilePane2));
        // One output code of noise breaks up 8-bit banding without pushing
        // individual midtone pixels across the black/white ink boundary.
        if (clear_list) pcfg.dither_noise_alpha = 1.f / 255.f;
        if (clear_list && luma_grid && pm.valid && pm.spread > 0.35f) {
            float name_edge = 0.f;
            const float pattern = ClearPanelPatternWeight(*luma_grid, plan.win_dip, res, &name_edge);
            pcfg.tint.a = std::max({pcfg.tint.a, (pm.light_ink ? 0.76f : 0.66f) * pattern,
                                    (pm.light_ink ? 0.68f : 0.55f) * name_edge});
            strongest_pattern = std::max(strongest_pattern, pattern);
        }
        const auto text_tint = clear_list ? ClearPanelTextTint(pcfg) : pcfg.tint;
        if (luma_grid) luma_grid->SetPanelVeil(res.zone_id, text_tint, pcfg.vibrancy);
        if (res.zone_id >= 0 && size_t(res.zone_id) < WindowGlassLumaGrid::kMaxPanelVeils) {
            plan.veils.p_tint[size_t(res.zone_id)] = text_tint; plan.veils.p_vib[size_t(res.zone_id)] = pcfg.vibrancy;
        }
        plan.panels[plan.panel_count++] = {res, pcfg};
    }
    // The same busy background can extend under the toolbar and sidebar.
    // Reuse the pane result and keep the foreground and cached plan in sync.
    if (strongest_pattern > 0.f && shell_m.spread > 0.5f && luma_grid) {
        auto& tint = plan.shell_cfg.tint;
        tint.a = std::max(tint.a, (shell_m.light_ink ? 0.76f : 0.66f) * strongest_pattern);
        luma_grid->SetShellVeil(tint, plan.shell_cfg.vibrancy);
        plan.veils.shell = tint;
    }
    return plan;
}

inline size_t CollectGlassRimStripsPx(const D2D1_RECT_F& win_px, float shell_radius_dip, const GlassLayerPlan& plan,
                                      float scale, const D2D1_RECT_F& clip_px, RECT* out, size_t max_out) noexcept {
    if (!out || !max_out) return 0;
    const float s = std::max(0.5f, scale);
    const LONG bl = LONG(std::floor(clip_px.left)), bt = LONG(std::floor(clip_px.top));
    const LONG br = LONG(std::ceil(clip_px.right)), bb = LONG(std::ceil(clip_px.bottom));
    if (br <= bl || bb <= bt) return 0;
    size_t count = 0;
    auto emit_tile = [&](const D2D1_RECT_F& r_px, float rad_px) noexcept -> bool {
        std::array<D2D1_RECT_F, 4> strips{};
        const size_t n = desktop::render::ComputeTileRimStripsPx(r_px, clip_px, rad_px, s, strips);
        for (size_t i = 0; i < n; ++i) {
            const RECT rc{std::max(bl, LONG(std::floor(strips[i].left))), std::max(bt, LONG(std::floor(strips[i].top))),
                          std::min(br, LONG(std::ceil(strips[i].right))), std::min(bb, LONG(std::ceil(strips[i].bottom)))};
            if (rc.right <= rc.left || rc.bottom <= rc.top) continue;
            bool contained = false;
            for (size_t k = 0; k < count; ++k) {
                if (out[k].left <= rc.left && out[k].top <= rc.top && out[k].right >= rc.right && out[k].bottom >= rc.bottom) {
                    contained = true; break;
                }
            }
            if (contained) continue;
            if (count >= max_out) return false;
            out[count++] = rc;
        }
        return true;
    };
    if (!emit_tile(win_px, shell_radius_dip * s)) return max_out + 1u;
    for (size_t i = 0; i < plan.panel_count; ++i) {
        const auto& pe = plan.panels[i];
        if (!pe.spec.draw_rim) continue;
        const D2D1_RECT_F pr{pe.spec.rect_dip.left * s, pe.spec.rect_dip.top * s, pe.spec.rect_dip.right * s, pe.spec.rect_dip.bottom * s};
        if (!emit_tile(pr, pe.spec.radius_dip * s)) return max_out + 1u;
    }
    return count;
}

struct GlassLayerContext {
    ID2D1Factory1* factory; ID2D1DeviceContext* dc; ID2D1Bitmap1* source;
    uint32_t src_w, src_h, logical_w, logical_h;
    float ox, oy; POINT client_origin; D2D1_RECT_F window_px, clip_px;
    float scale; bool allow_pointer, enable_l0_cutout, opaque_copy_l0;
    WindowGlassFrostCache::FrostResult frost;
};

inline bool DrawGlassLayerPlan(desktop::render::TileLiquidGlassRenderer& renderer, const GlassLayerContext& ctx,
                               const GlassLayerPlan& plan, const WindowGlassSettings& settings,
                               const D2D1_RECT_F* filter_rect_px = nullptr) noexcept {
    const float s = std::max(0.5f, ctx.scale);
    ScopedDcState dc_guard(ctx.dc); dc_guard.SetDips(s);
    renderer.BeginFrame();

    float lx = -1.f, ly = -1.f;
    ComputeGlassLightOrigin(settings, ctx.client_origin, ctx.window_px, ctx.allow_pointer, lx, ly);
    std::array<GlassPanelSpec, GlassLayerPlan::kMaxPanels> pspecs{};
    for (size_t i = 0; i < plan.panel_count; ++i) pspecs[i] = plan.panels[i].spec;
    std::array<D2D1_RECT_F, 24> strips{};
    const size_t strip_cnt = (ctx.enable_l0_cutout && !filter_rect_px)
        ? ComputeL0CutoutStripsPx({pspecs.data(), plan.panel_count}, ctx.clip_px, s, strips) : 0;
    auto draw = [&](const D2D1_RECT_F& r_dip, const desktop::render::TileGlassConfig& cfg, bool rim, float x, float y,
                    std::span<const D2D1_RECT_F> cs = {}, bool opaque_copy = false) noexcept {
        return renderer.DrawTile(ctx.factory, ctx.dc, ctx.source, ctx.src_w, ctx.src_h, ctx.logical_w, ctx.logical_h,
                                 ctx.ox, ctx.oy, s, r_dip, cfg, 1.f, rim, x, y, ctx.frost.bitmap, ctx.frost.width, ctx.frost.height, cs, opaque_copy);
    };
    bool ok = draw(plan.win_dip, plan.shell_cfg, true, lx, ly, {strips.data(), strip_cnt}, ctx.opaque_copy_l0), any_failed = false;
    for (size_t i = 0; i < plan.panel_count; ++i) {
        const auto& pe = plan.panels[i];
        const D2D1_RECT_F p_px{pe.spec.rect_dip.left * s, pe.spec.rect_dip.top * s, pe.spec.rect_dip.right * s, pe.spec.rect_dip.bottom * s};
        if (filter_rect_px) {
            const float pad = pe.cfg.enable_drop_shadow ? (48.f * s) : 2.f;
            if (p_px.right + pad <= filter_rect_px->left || p_px.left - pad >= filter_rect_px->right ||
                p_px.bottom + pad <= filter_rect_px->top || p_px.top - pad >= filter_rect_px->bottom) continue;
        }
        float plx = -1.f, ply = -1.f;
        ComputeGlassLightOrigin(settings, ctx.client_origin, p_px, ctx.allow_pointer, plx, ply);
        const bool p_ok = draw(pe.spec.rect_dip, pe.cfg, pe.spec.draw_rim, plx, ply);
        any_failed |= !p_ok; ok |= p_ok;
    }
    if (any_failed && strip_cnt > 0) draw(plan.win_dip, plan.shell_cfg, true, lx, ly, {}, ctx.opaque_copy_l0);
    renderer.EndFrame();
    return ok;
}

// Unified engine shared by live WindowRefractedUnderlay and static WindowGlassPlate.
struct GlassLayerEngine {
    desktop::render::TileLiquidGlassRenderer renderer;
    WindowGlassFrostCache frost;
    void Reset() noexcept { renderer.Reset(); frost.Reset(); }
    void TrimCaches(uint32_t w, uint32_t h, bool keep_effects = false) noexcept {
        if (keep_effects) renderer.TrimUnusedShadows(); else renderer.TrimCaches();
        frost.TrimCaches(w, h);
    }
    WindowGlassFrostCache::FrostResult BakeIfNeeded(ID2D1DeviceContext* dc, ID2D1Bitmap1* src, float scale,
                                                    const WindowGlassSettings& settings, std::span<const GlassPanelSpec> panels,
                                                    bool force_rebake, uint64_t source_gen = 0) noexcept {
        return WindowGlassNeedsFrostTexture(settings, panels)
            ? frost.Bake(dc, src, WindowGlassQuarterBlurSigma(settings, scale), force_rebake, source_gen)
            : WindowGlassFrostCache::FrostResult{};
    }
};
} // namespace detail

class WindowRefractedUnderlay {
    detail::GlassLayerEngine eng_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> context_;
    bool enable_l0_cutout_ = true;

    struct Prep {
        Microsoft::WRL::ComPtr<ID2D1Factory1> factory;
        ID2D1Bitmap1* source = nullptr;
        D2D1_SIZE_U px{}; UINT lw = 0, lh = 0; float ox = 0.f, oy = 0.f; POINT org{};
        D2D1_RECT_F win_px{}, clip{}; float s = 1.f;
        WindowGlassFrostCache::FrostResult frost{};
    };
    bool Prepare(ID2D1DeviceContext* dc, ID2D1Bitmap1* src, RECT scr, POINT org, const D2D1_RECT_F& b, float scale,
                 const WindowGlassSettings& settings, std::span<const GlassPanelSpec> panels,
                 uint64_t source_gen, bool force_rebake, bool exact_px, Prep& out) noexcept {
        if (!dc || !src || !(scale > 0.f) || b.right <= b.left || b.bottom <= b.top || scr.right <= scr.left || scr.bottom <= scr.top) return false;
        out.px = src->GetPixelSize(); out.lw = UINT(scr.right - scr.left); out.lh = UINT(scr.bottom - scr.top);
        out.clip = Coverage(scr, org, b);
        if (!out.px.width || !out.px.height || !out.lw || !out.lh || out.clip.left >= out.clip.right || out.clip.top >= out.clip.bottom) return false;
        if (exact_px && (out.px.width != out.lw || out.px.height != out.lh)) return false;
        if (context_.Get() != dc) { Reset(); context_ = dc; }
        out.factory = detail::QueryD2dFactory1(dc); if (!out.factory) return false;
        out.source = src; out.ox = float(org.x - scr.left); out.oy = float(org.y - scr.top);
        out.org = org; out.win_px = b; out.s = std::max(0.5f, scale);
        out.frost = eng_.BakeIfNeeded(dc, src, out.s, settings, panels, force_rebake, source_gen);
        return true;
    }
    void SampleLuma(ID2D1DeviceContext* dc, const Prep& p, std::span<const GlassPanelSpec> panels,
                    const WindowGlassSettings& settings, WindowGlassLumaGrid* luma_grid, ID3D11Device* gpu,
                    HWND notify_hwnd, UINT frame_msg, uint64_t source_gen, bool suppress_notify) noexcept {
        if (!luma_grid) return;
        detail::SyncLumaPanels(luma_grid, settings, panels);
        ID2D1Bitmap1* ls = p.frost.bitmap ? p.frost.bitmap : p.source;
        const uint32_t sw = p.frost.bitmap ? p.frost.width : p.px.width, sh = p.frost.bitmap ? p.frost.height : p.px.height;
        eng_.frost.SampleLumaFromBitmap(dc, ls, sw, sh, *luma_grid,
            {(p.clip.left + p.ox) / p.lw * sw, (p.clip.top + p.oy) / p.lh * sh, (p.clip.right + p.ox) / p.lw * sw, (p.clip.bottom + p.oy) / p.lh * sh},
            true, gpu, notify_hwnd, frame_msg, source_gen, suppress_notify);
    }

public:
    struct FastPathPrep { Prep prep{}; detail::GlassLayerPlan plan{}; };

    static D2D1_RECT_F Coverage(RECT src, POINT org, D2D1_RECT_F b) noexcept {
        return {std::max(b.left, float(src.left - org.x)), std::max(b.top, float(src.top - org.y)),
                std::min(b.right, float(src.right - org.x)), std::min(b.bottom, float(src.bottom - org.y))};
    }
    void Reset() noexcept { eng_.Reset(); context_.Reset(); }
    void TrimCaches(uint32_t w, uint32_t h) noexcept { eng_.TrimCaches(w, h, true); }
    bool IsLiveStream() const noexcept { return eng_.frost.IsLiveStream(); }
    bool NeedsLumaSettle(uint64_t source_gen, const WindowGlassLumaGrid* grid = nullptr) const noexcept {
        return eng_.frost.LumaPending(source_gen) || (grid && grid->HasUnconvergedPolarity());
    }
    void SetL0CutoutEnabledForTest(bool e) noexcept { enable_l0_cutout_ = e; }
    uint64_t FrostBakeCountForTest() const noexcept { return eng_.frost.BakeCount(); }
    D2D1_SIZE_U FrostAllocSizeForTest() const noexcept { return {eng_.frost.AllocWidth(), eng_.frost.AllocHeight()}; }

    // Pre-samples async luma + computes CPU veil plan BEFORE executing any GPU shader (fixes CE-I4 double draw).
    bool PrepareFastPath(ID2D1DeviceContext* dc, ID2D1Bitmap1* source, RECT scr, POINT org, D2D1_RECT_F win_px,
                         std::span<const GlassPanelSpec> panels, float scale, bool theme_dark, const WindowGlassSettings& settings,
                         WindowGlassLumaGrid* luma_grid, ID3D11Device* gpu, HWND notify_hwnd, UINT frame_msg,
                         uint64_t source_gen, float shell_radius_dip, bool suppress_notify, FastPathPrep& out) noexcept {
        if (!Prepare(dc, source, scr, org, win_px, scale, settings, panels, source_gen, source_gen == 0, false, out.prep)) return false;
        SampleLuma(dc, out.prep, panels, settings, luma_grid, gpu, notify_hwnd, frame_msg, source_gen, suppress_notify);
        out.plan = detail::ComputeGlassLayerPlan(win_px, out.prep.s, shell_radius_dip, theme_dark, panels, settings, luma_grid);
        return true;
    }

    bool DrawPrepared(ID2D1DeviceContext* dc, const FastPathPrep& fp, const WindowGlassSettings& settings, bool opaque_copy = false) noexcept {
        detail::ScopedDcState g(dc); g.SetPixels96();
        dc->PushAxisAlignedClip(fp.prep.clip, D2D1_ANTIALIAS_MODE_ALIASED);
        const detail::GlassLayerContext lctx{fp.prep.factory.Get(), dc, fp.prep.source, fp.prep.px.width, fp.prep.px.height,
            fp.prep.lw, fp.prep.lh, fp.prep.ox, fp.prep.oy, fp.prep.org, fp.prep.win_px, fp.prep.clip, fp.prep.s,
            true, enable_l0_cutout_, opaque_copy, fp.prep.frost};
        const bool ok = detail::DrawGlassLayerPlan(eng_.renderer, lctx, fp.plan, settings);
        dc->PopAxisAlignedClip();
        return ok;
    }

    // Updates ONLY the thin perimeter rim strips (~13-15px) for pointer-glare movement with pixel-exactness
    // inside each strip and zero GPU/ROP work on >95% interior pixels.
    bool DrawRimOnly(ID2D1DeviceContext* dc, ID2D1Bitmap1* source, RECT scr, POINT org, D2D1_RECT_F win_px,
                     std::span<const GlassPanelSpec> panels, float scale, bool theme_dark, const WindowGlassSettings& settings,
                     WindowGlassLumaGrid* luma_grid, uint64_t source_gen, float shell_radius_dip,
                     ID2D1Bitmap1* fg_overlay, RECT* out_dirty, UINT max_dirty, UINT& out_count) noexcept {
        out_count = 0;
        Prep p{};
        if (!out_dirty || !max_dirty || !Prepare(dc, source, scr, org, win_px, scale, settings, panels, source_gen, false, false, p)) return false;
        detail::SyncLumaPanels(luma_grid, settings, panels);
        const auto plan = detail::ComputeGlassLayerPlan(win_px, p.s, shell_radius_dip, theme_dark, panels, settings, luma_grid);
        const size_t cnt = detail::CollectGlassRimStripsPx(win_px, shell_radius_dip, plan, p.s, p.clip, out_dirty, max_dirty);
        if (cnt == 0 || cnt > max_dirty) return false;

        detail::ScopedDcState g(dc); g.SetPixels96();
        const detail::GlassLayerContext lctx{p.factory.Get(), dc, p.source, p.px.width, p.px.height, p.lw, p.lh,
            p.ox, p.oy, p.org, p.win_px, p.clip, p.s, true, false, false, p.frost};
        for (size_t i = 0; i < cnt; ++i) {
            const D2D1_RECT_F rf{float(out_dirty[i].left), float(out_dirty[i].top), float(out_dirty[i].right), float(out_dirty[i].bottom)};
            dc->PushAxisAlignedClip(rf, D2D1_ANTIALIAS_MODE_ALIASED);
            dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
            const bool ok = detail::DrawGlassLayerPlan(eng_.renderer, lctx, plan, settings, &rf);
            if (ok && fg_overlay) {
                g.SetPixels96();
                dc->DrawBitmap(fg_overlay, rf, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, rf);
            }
            dc->PopAxisAlignedClip();
            if (!ok) return false;
        }
        out_count = UINT(cnt);
        return true;
    }

    bool DrawLayers(ID2D1DeviceContext* dc, ID2D1Bitmap1* source, RECT scr, POINT org, D2D1_RECT_F win_px,
                    std::span<const GlassPanelSpec> panels, float scale, bool theme_dark, const WindowGlassSettings& settings,
                    WindowGlassLumaGrid* luma_grid = nullptr, ID3D11Device* gpu = nullptr, HWND notify_hwnd = nullptr,
                    UINT frame_msg = 0, uint64_t source_gen = 0, float shell_radius_dip = 8.0f, bool opaque_copy = false) {
        FastPathPrep fp{};
        if (!PrepareFastPath(dc, source, scr, org, win_px, panels, scale, theme_dark, settings,
                             luma_grid, gpu, notify_hwnd, frame_msg, source_gen, shell_radius_dip, false, fp)) return false;
        return DrawPrepared(dc, fp, settings, opaque_copy);
    }

    bool Draw(ID2D1DeviceContext* dc, ID2D1Bitmap1* sharp, RECT scr, POINT org, D2D1_RECT_F bounds_px,
              float scale, bool dark, const WindowGlassSettings& settings) {
        Prep p{}; if (!Prepare(dc, sharp, scr, org, bounds_px, scale, settings, {}, 0, true, true, p)) return false;
        detail::GlassLayerPlan plan{};
        plan.win_dip = GlassRectPxToDip(bounds_px, p.s);
        plan.shell_cfg = WindowTileGlassConfig(settings, p.s, dark);
        return DrawPrepared(dc, {std::move(p), plan}, settings, false);
    }
};

class WindowGlassPlate {
    static constexpr size_t kMaxPanels = 8;
    struct Key {
        ID2D1Device* device = nullptr; ID2D1Bitmap1* bitmap = nullptr;
        LONG x = 0, y = 0, w = 0, h = 0; UINT width = 0, height = 0;
        float scale = 1.f, shell_radius = 8.f; bool dark = false; uint64_t tint_key = 0;
        WindowGlassSettings settings{}; uint8_t panel_count = 0;
        std::array<GlassPanelSpec, kMaxPanels> panels{};
        bool operator==(const Key&) const = default;
    };
    detail::GlassLayerEngine eng_;
    Microsoft::WRL::ComPtr<ID2D1Device> device_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> cache_dc_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> cached_, source_;
    Key last_{}; bool valid_ = false; uint64_t luma_sig_ = 0; detail::SavedVeils veils_{};

    static uint64_t Mix(uint64_t h, uint64_t v) noexcept { return h ^ (v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2)); }

public:
    void Reset() noexcept {
        eng_.Reset(); device_.Reset(); cache_dc_.Reset(); cached_.Reset(); source_.Reset();
        last_ = {}; valid_ = false; luma_sig_ = 0; veils_ = {};
    }
    void TrimCaches() noexcept { eng_.TrimCaches(last_.width, last_.height, !(valid_ && cached_)); }

    bool DrawLayers(HWND hwnd, ID2D1DeviceContext* dc, ID2D1Bitmap1* source, const D2D1_RECT_F& win_px,
                    std::span<const GlassPanelSpec> panels, float scale, bool theme_dark, const WindowGlassSettings& settings,
                    WindowGlassLumaGrid* luma_grid = nullptr, float shell_radius_dip = 8.0f) {
        if (!hwnd || !dc || !source || !(scale > 0.f) || win_px.left != 0.f || win_px.top != 0.f || win_px.right <= 0.f || win_px.bottom <= 0.f) return false;
        MONITORINFO mon{sizeof(mon)}; POINT origin{};
        if (!ClientToScreen(hwnd, &origin) || !GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mon)) return false;
#ifdef PULSE_WITH_SELFTEST
        if (wchar_t spot[32]{}; GetEnvironmentVariableW(L"PULSE_TEST_GLASS_ORIGIN", spot, 32)) {
            POINT at{};
            if (swscanf_s(spot, L"%ld,%ld", &at.x, &at.y) == 2 && GetMonitorInfoW(MonitorFromPoint(at, MONITOR_DEFAULTTONEAREST), &mon)) origin = at;
        }
#endif
        const auto sz = source->GetPixelSize(); Microsoft::WRL::ComPtr<ID2D1Device> dev; dc->GetDevice(&dev);
        if (!sz.width || !sz.height || !dev) return false;
        if (last_.device && last_.device != dev.Get()) Reset();

        const auto& m = mon.rcMonitor;
        const float cover = std::max(float(m.right - m.left) / sz.width, float(m.bottom - m.top) / sz.height);
        const LONG w = std::max(1L, std::lround(sz.width * cover)), h = std::max(1L, std::lround(sz.height * cover));
        const LONG kx = origin.x - m.left + (w - (m.right - m.left)) / 2, ky = origin.y - m.top + (h - (m.bottom - m.top)) / 2;
        const UINT ww = UINT(std::ceil(win_px.right)), wh = UINT(std::ceil(win_px.bottom));
        const float s = std::max(0.5f, scale);

        Key key{dev.Get(), source, kx, ky, w, h, ww, wh, s, shell_radius_dip, theme_dark, GlassTintKey(), settings, uint8_t(std::min(panels.size(), kMaxPanels)), {}};
        for (size_t i = 0; i < key.panel_count; ++i) key.panels[i] = panels[i];

        const bool stationary = (panels.size() <= kMaxPanels) && (key == last_);
        detail::SyncLumaPanels(luma_grid, settings, panels);
        if (stationary && valid_ && cached_ && (!luma_grid || (luma_grid->Valid() && !luma_grid->HasUnconvergedPolarity()))) {
            veils_.ApplyTo(luma_grid);
            dc->DrawBitmap(cached_.Get(), win_px);
            return true;
        }
        if (!stationary) { valid_ = false; last_ = key; device_ = dev; source_ = source; }

        const auto frost = eng_.BakeIfNeeded(dc, source, s, settings, panels, false);
        if (luma_grid) {
            const uint64_t sig = Mix(Mix(Mix(Mix(0x14650fb0739d0383ULL, reinterpret_cast<uintptr_t>(source)),
                (uint64_t(uint32_t(kx)) << 32) | uint32_t(ky)), (uint64_t(uint32_t(w)) << 32) | uint32_t(h)), (uint64_t(ww) << 32) | uint64_t(wh));
            if (!luma_grid->Valid() || sig != luma_sig_) {
                const float u0 = float(kx) / w, v0 = float(ky) / h, u1 = float(kx + LONG(ww)) / w, v1 = float(ky + LONG(wh)) / h;
                if (!eng_.frost.SampleStaticWallpaperCpu(dc, source, *luma_grid, u0, v0, u1, v1)) {
                    ID2D1Bitmap1* ls = frost.bitmap ? frost.bitmap : source;
                    const uint32_t sw = frost.bitmap ? frost.width : sz.width, sh = frost.bitmap ? frost.height : sz.height;
                    eng_.frost.SampleLumaFromBitmap(dc, ls, sw, sh, *luma_grid, {u0 * sw, v0 * sh, u1 * sw, v1 * sh}, false);
                }
                luma_sig_ = sig;
            }
        }

        const auto plan = detail::ComputeGlassLayerPlan(win_px, s, shell_radius_dip, theme_dark, panels, settings, luma_grid);
        veils_ = plan.veils;
        auto paint_on = [&](ID2D1DeviceContext* tgt, bool allow_ptr, bool opaque_copy) {
            auto f = detail::QueryD2dFactory1(tgt); if (!f) return false;
            const detail::GlassLayerContext lctx{f.Get(), tgt, source, sz.width, sz.height, uint32_t(w), uint32_t(h),
                float(kx), float(ky), origin, win_px, win_px, s, allow_ptr, true, opaque_copy, frost};
            return detail::DrawGlassLayerPlan(eng_.renderer, lctx, plan, settings);
        };
        if (!stationary || (luma_grid && luma_grid->HasUnconvergedPolarity()) || uint64_t(ww) * wh > 4096ULL * 2160) return paint_on(dc, true, false);
        if (!cache_dc_) dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &cache_dc_);
        if (cache_dc_ && (!cached_ || cached_->GetPixelSize().width != ww || cached_->GetPixelSize().height != wh))
            cached_ = detail::MakeGlassBitmap(cache_dc_.Get(), ww, wh, D2D1_BITMAP_OPTIONS_TARGET);
        if (!cache_dc_ || !cached_) return paint_on(dc, false, false);

        bool painted = false;
        valid_ = detail::DrawOnTarget(cache_dc_.Get(), cached_.Get(), [&] { painted = paint_on(cache_dc_.Get(), false, true); }) && painted;
        if (!valid_) return paint_on(dc, false, false);
        eng_.renderer.TrimCaches(); dc->DrawBitmap(cached_.Get(), win_px);
        return true;
    }
};

class MenuFlyoutGlass {
    detail::GlassLayerEngine eng_;
    WindowGlassLumaGrid luma_;
    uint64_t serial_ = 0; unsigned settle_frames_ = 0;
public:
    bool NeedsSettle() { return eng_.frost.LumaPending(serial_) && settle_frames_++ < 8; }
    bool CopyGrid16(uint32_t out_pbgra[256]) const noexcept {
        if (!luma_.Valid()) return false;
        luma_.ExportGrid16Pbgra(out_pbgra);
        return true;
    }
    bool Draw(ID2D1DeviceContext* dc, ID3D11Device* gpu, ID2D1Bitmap1* source, uint64_t serial,
              POINT owner, POINT popup, const D2D1_RECT_F& card, float radius, float scale,
              bool dark, const WindowGlassSettings& settings, bool& light_ink, float opacity = 1.0f,
              GlassBackdropZoneMetrics* out_bands16 = nullptr, bool sample_ink = true) {
        if (!dc || !source || scale <= 0.f) return false;
        const auto sz = source->GetPixelSize();
        const float dx = float(popup.x - owner.x), dy = float(popup.y - owner.y);
        const D2D1_RECT_F box{card.left + dx, card.top + dy, card.right + dx, card.bottom + dy};
        auto factory = detail::QueryD2dFactory1(dc);
        if (!factory || box.left < 0 || box.top < 0 || box.right > sz.width || box.bottom > sz.height) return false;

        const auto panel = ResolveGlassPanelSpec(MakeL1FloatingGlassPanelPx(card, scale, GlassZoneId::FloatingPill, radius / scale), settings);
        const auto blurred = eng_.BakeIfNeeded(dc, source, scale, settings, {&panel, 1}, false, serial);
        if (WindowGlassNeedsFrostTexture(settings, {&panel, 1}) && !blurred.bitmap) return false;
        GlassBackdropZoneMetrics m{};
        if (sample_ink) {
            ID2D1Bitmap1* ls = blurred.bitmap ? blurred.bitmap : source;
            const uint32_t sw = blurred.bitmap ? blurred.width : sz.width, sh = blurred.bitmap ? blurred.height : sz.height;
            const float fx = float(sw) / sz.width, fy = float(sh) / sz.height;
            if (serial_ != serial) { serial_ = serial; settle_frames_ = 0; }
            luma_.BeginFrame(GetTickCount64(), settings);
            eng_.frost.SampleLumaFromBitmap(dc, ls, sw, sh, luma_, {box.left * fx, box.top * fy, box.right * fx, box.bottom * fy}, true, gpu, nullptr, 0, serial);
            m = luma_.SampleZone({0, 0, 1, 1}, {1, 1}, dark, -1, panel.min_veil_alpha, panel.max_veil_alpha);
            if (out_bands16) luma_.SampleRectBands({0.f, 0.f, 1.f, 1.f}, dark, settings, out_bands16);
        } else {
            m.light_ink = dark;
            m.dark_t = dark ? 1.f : 0.f;
        }
        auto cfg = WindowTileGlassPanelConfig(settings, m, panel); cfg.enable_drop_shadow = false;
        detail::ScopedDcState g(dc); g.SetDips(scale);
        eng_.renderer.BeginFrame();
        const bool ok = eng_.renderer.DrawTile(factory.Get(), dc, source, sz.width, sz.height, sz.width, sz.height,
            dx, dy, scale, panel.rect_dip, cfg, opacity, true, -1, -1, blurred.bitmap, blurred.width, blurred.height);
        eng_.renderer.EndFrame(); light_ink = m.light_ink;
        return ok;
    }
};

} // namespace pulse::ui
