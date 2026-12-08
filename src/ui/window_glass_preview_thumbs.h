#pragma once
// window_glass_preview_thumbs.h — Cached studio backdrops (WIC-decoded embedded JPEGs) +
// real GPU TileLiquidGlassRenderer preview thumbnails for Settings > Appearance.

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
        bound_device_.Reset(); bake_dc_.Reset(); blur_fx_.Reset(); sat_fx_.Reset();
        for (auto& b : decoded_wall_src_) b.Reset();
        decoded_wall_attempted_ = {false, false};
        for (auto& s : backdrop_slots_) s = {};
        for (auto& e : effect_cache_) e = {};
        for (auto& e : style_cache_) e = {};
#ifdef PULSE_WINDOW_GLASS
        glass_renderer_.Reset();
#endif
    }

    // `effect_index`: 0=None, 1=Acrylic, 2=Mica, 3=Mica Alt, 4=Liquid Glass.
    bool DrawWindowEffectThumb(ID2D1DeviceContext* dc, const D2D1_RECT_F& dest_px, int effect_index,
                               bool dark_wall, bool enabled, float scale, float radius_dip,
                               D2D1_COLOR_F accent, const WindowGlassSettings& glass_settings) noexcept {
        if (effect_index < 0 || effect_index >= 5) return false;
        return DrawCachedThumb(dc, dest_px, effect_cache_[size_t(effect_index)], 0, true, dark_wall, enabled,
            scale, radius_dip, PackRgba(accent), effect_index == 4 ? ComputeLiquidSig(glass_settings) : 0ull,
            [&](ID2D1Factory* f, const BackdropSet& bg, const ThumbKey& k, const D2D1_RECT_F& full, float s, float) {
                PaintEffect(f, bg, k, full, effect_index, s, accent, glass_settings);
            });
    }

    // `preset_index`: 0=Clear Drop (5), 1=Classic (1), 2=Velvet Mist (3), 3=Prism (2).
    bool DrawLiquidGlassStyleThumb(ID2D1DeviceContext* dc, const D2D1_RECT_F& dest_px,
                                   int preset_index, bool dark_wall, float scale, float radius_dip) noexcept {
        if (preset_index < 0 || preset_index >= 4) return false;
        return DrawCachedThumb(dc, dest_px, style_cache_[size_t(preset_index)], 1, false, dark_wall, true,
            scale, radius_dip, 0u, 0ull,
            [&](ID2D1Factory* f, const BackdropSet& bg, const ThumbKey& k, const D2D1_RECT_F& full, float s, float out_r) {
                PaintStyle(f, bg, k, full, preset_index, s, out_r);
            });
    }

    uint64_t BackdropBakeCountForTest() const noexcept { return backdrop_bake_count_; }
    uint64_t ThumbBakeCountForTest() const noexcept { return thumb_bake_count_; }
    bool UsedEmbeddedWallpaperForTest(bool dark_wall) const noexcept { return decoded_wall_src_[dark_wall ? 1u : 0u] != nullptr; }

private:
    struct BackdropKey { uint32_t w = 0, h = 0; bool dark = false; int sq = 0; bool has_mica = false; bool operator==(const BackdropKey&) const = default; };
    struct BackdropSet { BackdropKey key{}; Microsoft::WRL::ComPtr<ID2D1Bitmap1> wall, frost_mid, frost_heavy, acrylic_blur, mica_blur; };
    struct ThumbKey { uint32_t w = 0, h = 0; bool dark = false, enabled = true; int sq = 0, rq = 0; uint32_t accent = 0; uint64_t sig = 0; bool operator==(const ThumbKey&) const = default; };
    struct CacheEntry { ThumbKey key{}; Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap; };
    struct GlassSpec {
        bool sharp; int fslot;
        float frost, min_b, ior, slope, refr, br, bmin, bmax, disp, ch, vib;
        float da, la, dv, lv, rim, shb, shdy, dsh, lsh, glare, angle;
    };

    static D2D1_COLOR_F Hex(uint32_t rgb, float a = 1.f) noexcept { return {((rgb >> 16) & 0xFFu) / 255.f, ((rgb >> 8) & 0xFFu) / 255.f, (rgb & 0xFFu) / 255.f, a}; }
    static uint32_t PackRgba(D2D1_COLOR_F c) noexcept {
        auto b = [](float v) { return uint32_t(std::clamp(int(std::lround(v * 255.f)), 0, 255)); };
        return (b(c.r) << 24) | (b(c.g) << 16) | (b(c.b) << 8) | b(c.a);
    }
    static uint64_t ComputeLiquidSig(const WindowGlassSettings& raw) noexcept {
        auto s = raw; s.Normalize(); uint64_t h = 0x9e3779b97f4a7c15ull;
        for (uint64_t v : {uint64_t(s.preset), uint64_t(s.custom), uint64_t(s.opacity), uint64_t(s.thickness),
                           uint64_t(std::lround(s.ior * 100.0)), uint64_t(s.dispersion), uint64_t(s.glare), uint64_t(s.angle + 360), uint64_t(s.frost)})
            h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        return h;
    }
    static Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> Solid(ID2D1DeviceContext* dc, D2D1_COLOR_F c) noexcept {
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br; dc->CreateSolidColorBrush(c, &br); return br;
    }
    static Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> Linear(ID2D1DeviceContext* dc, D2D1_POINT_2F p0, D2D1_POINT_2F p1, const D2D1_GRADIENT_STOP* st, UINT n) noexcept {
        Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> sc; Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> br;
        if (SUCCEEDED(dc->CreateGradientStopCollection(st, n, &sc))) dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(p0, p1), sc.Get(), &br);
        return br;
    }
    template <class Fn>
    static bool WithRoundClip(ID2D1DeviceContext* dc, ID2D1Factory* f, const D2D1_RECT_F& rc, float r, Fn&& fn) noexcept {
        Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> clip;
        if (FAILED(f->CreateRoundedRectangleGeometry(D2D1::RoundedRect(rc, r, r), &clip))) return false;
        dc->PushLayer(D2D1::LayerParameters1(rc, clip.Get()), nullptr); fn(); dc->PopLayer();
        return true;
    }

    bool BindDevice(ID2D1DeviceContext* dc) noexcept {
        Microsoft::WRL::ComPtr<ID2D1Device> dev; dc->GetDevice(&dev); if (!dev) return false;
        if (dev.Get() != bound_device_.Get()) { Reset(); bound_device_ = dev; }
        if (!bake_dc_ && FAILED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &bake_dc_))) return false;
        return bake_dc_ != nullptr;
    }
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> CreateTarget(uint32_t w, uint32_t h) noexcept {
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
        const auto bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
        return SUCCEEDED(bake_dc_->CreateBitmap({w, h}, nullptr, 0, &bp, &bmp)) ? bmp : nullptr;
    }
    template <class Fn>
    bool DrawToTarget(ID2D1Bitmap1* t, Fn&& fn) noexcept {
        bake_dc_->SetTarget(t); bake_dc_->SetDpi(96.f, 96.f); bake_dc_->SetUnitMode(D2D1_UNIT_MODE_DIPS);
        bake_dc_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE); bake_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
        bake_dc_->BeginDraw(); fn();
        const HRESULT hr = bake_dc_->EndDraw(); bake_dc_->SetTarget(nullptr);
        return SUCCEEDED(hr);
    }

    template <class Fn>
    bool DrawCachedThumb(ID2D1DeviceContext* dc, const D2D1_RECT_F& dest_px, CacheEntry& entry, size_t bg_slot,
                         bool need_mica, bool dark, bool enabled, float scale, float radius_dip, uint32_t accent_rgba, uint64_t sig, Fn&& paint) noexcept {
        const float wf = dest_px.right - dest_px.left, hf = dest_px.bottom - dest_px.top;
        if (!dc || wf < 8.f || hf < 8.f || !BindDevice(dc)) return false;
        const uint32_t w = uint32_t(std::clamp(int(std::lround(wf)), 16, 1024)), h = uint32_t(std::clamp(int(std::lround(hf)), 16, 1024));
        const float s = std::clamp(scale, 0.5f, 4.f);
        const ThumbKey key{w, h, dark, enabled, int(std::lround(s * 100.f)), int(std::lround(std::clamp(radius_dip, 0.f, 32.f) * 4.f)), accent_rgba, sig};
        if (!entry.bitmap || !(entry.key == key)) {
            const BackdropSet* bg = EnsureBackdrop(bg_slot, w, h, dark, s, need_mica);
            Microsoft::WRL::ComPtr<ID2D1Factory> f; bake_dc_->GetFactory(&f);
            if (!bg || !bg->wall || !f) return false;
            if (!entry.bitmap || entry.bitmap->GetPixelSize().width != w || entry.bitmap->GetPixelSize().height != h) entry.bitmap = CreateTarget(w, h);
            if (!entry.bitmap) return false;
            const D2D1_RECT_F full{0, 0, float(w), float(h)};
            const float out_r = std::min({radius_dip * s, full.right * 0.5f, full.bottom * 0.5f});
            bool drawn = false;
            if (!DrawToTarget(entry.bitmap.Get(), [&] {
                    bake_dc_->Clear(D2D1::ColorF(0, 0.f));
                    drawn = WithRoundClip(bake_dc_.Get(), f.Get(), full, out_r, [&] {
                        bake_dc_->DrawBitmap(bg->wall.Get(), full, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                        paint(f.Get(), *bg, key, full, s, out_r);
                    });
                }) || !drawn) return false;
            entry.key = key; ++thumb_bake_count_;
        }
        dc->DrawBitmap(entry.bitmap.Get(), dest_px, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        return true;
    }

    void BakeBlur(ID2D1Bitmap1* src, float sigma, float sat, Microsoft::WRL::ComPtr<ID2D1Bitmap1>& out) noexcept {
        const auto sz = src->GetPixelSize();
        if (!out || out->GetPixelSize().width != sz.width || out->GetPixelSize().height != sz.height) out = CreateTarget(sz.width, sz.height);
        if (!out) return;
        if (!blur_fx_ && SUCCEEDED(bake_dc_->CreateEffect(CLSID_D2D1GaussianBlur, &blur_fx_))) {
            blur_fx_->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED);
            blur_fx_->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
        }
        if (!blur_fx_) { out.Reset(); return; }
        blur_fx_->SetInput(0, src); blur_fx_->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, std::clamp(sigma, 0.5f, 48.f));
        Microsoft::WRL::ComPtr<ID2D1Image> bo, so; blur_fx_->GetOutput(&bo); ID2D1Image* img = bo.Get();
        if (std::fabs(sat - 1.f) > 0.01f) {
            if (!sat_fx_) bake_dc_->CreateEffect(CLSID_D2D1Saturation, &sat_fx_);
            if (sat_fx_) { sat_fx_->SetInput(0, bo.Get()); sat_fx_->SetValue(D2D1_SATURATION_PROP_SATURATION, std::clamp(sat, 0.f, 2.f)); sat_fx_->GetOutput(&so); if (so) img = so.Get(); }
        }
        if (!DrawToTarget(out.Get(), [&] { bake_dc_->DrawImage(img, {0, 0}, {0, 0, float(sz.width), float(sz.height)}, D2D1_INTERPOLATION_MODE_LINEAR, D2D1_COMPOSITE_MODE_SOURCE_COPY); })) out.Reset();
        blur_fx_->SetInput(0, nullptr); if (sat_fx_) sat_fx_->SetInput(0, nullptr);
    }

    ID2D1Bitmap1* EnsureDecodedWall(bool dark) noexcept {
        const size_t idx = dark ? 1u : 0u;
        if (decoded_wall_src_[idx] || decoded_wall_attempted_[idx]) return decoded_wall_src_[idx].Get();
        decoded_wall_attempted_[idx] = true;
        std::vector<BYTE> px; UINT iw = 0, ih = 0;
        {
            struct Com { bool u = false; ~Com() noexcept { if (u) CoUninitialize(); } } com;
            Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
            HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
            if (hr == CO_E_NOTINITIALIZED) {
                const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                if (SUCCEEDED(co)) com.u = true;
                if (SUCCEEDED(co) || co == RPC_E_CHANGED_MODE) hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
            }
            const unsigned char* raw = dark ? kThumbWallDarkJpg : kThumbWallLightJpg;
            const size_t rsz = dark ? sizeof(kThumbWallDarkJpg) : sizeof(kThumbWallLightJpg);
            Microsoft::WRL::ComPtr<IWICStream> st; Microsoft::WRL::ComPtr<IWICBitmapDecoder> dec;
            Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> fr; Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
            if (FAILED(hr) || !raw || !rsz || FAILED(wic->CreateStream(&st)) ||
                FAILED(st->InitializeFromMemory(const_cast<BYTE*>(raw), DWORD(rsz))) ||
                FAILED(wic->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &dec)) ||
                FAILED(dec->GetFrame(0, &fr)) || FAILED(wic->CreateFormatConverter(&conv)) ||
                FAILED(conv->Initialize(fr.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)) ||
                FAILED(conv->GetSize(&iw, &ih)) || !iw || !ih || iw > 4096 || ih > 4096) return nullptr;
            try { px.resize(size_t(iw) * ih * 4u); } catch (...) { return nullptr; }
            if (FAILED(conv->CopyPixels(nullptr, iw * 4u, UINT(px.size()), px.data()))) return nullptr;
        }
        const auto bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
        bake_dc_->CreateBitmap({iw, ih}, px.data(), iw * 4u, &bp, &decoded_wall_src_[idx]);
        return decoded_wall_src_[idx].Get();
    }

    const BackdropSet* EnsureBackdrop(size_t idx, uint32_t w, uint32_t h, bool dark, float s, bool need_mica) noexcept {
        auto& slot = backdrop_slots_[idx];
        const int sq = int(std::lround(s * 100.f));
        const bool same = slot.wall && slot.key.w == w && slot.key.h == h && slot.key.dark == dark && slot.key.sq == sq;
        if (same && (!need_mica || slot.key.has_mica)) return &slot;
        if (!same) {
            slot.wall = CreateTarget(w, h);
            const D2D1_RECT_F dst{0, 0, float(w), float(h)};
            const bool ok = slot.wall && DrawToTarget(slot.wall.Get(), [&] {
                if (ID2D1Bitmap1* src = EnsureDecodedWall(dark); src && src->GetPixelSize().width && src->GetPixelSize().height) {
                    const float sw = float(src->GetPixelSize().width), sh = float(src->GetPixelSize().height), sar = sw / sh, dar = dst.right / dst.bottom;
                    const D2D1_RECT_F sr = (dar > sar) ? D2D1_RECT_F{0, (sh - sw / dar) * 0.5f, sw, (sh + sw / dar) * 0.5f}
                                                       : D2D1_RECT_F{(sw - sh * dar) * 0.5f, 0, (sw + sh * dar) * 0.5f, sh};
                    bake_dc_->DrawBitmap(src, &dst, 1.f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, &sr);
                } else {
                    const D2D1_GRADIENT_STOP st[3] = {{0.f, Hex(dark ? 0x060A1Cu : 0xEEF2FAu)}, {0.5f, Hex(dark ? 0x2F5BFFu : 0x7FA4FFu)}, {1.f, Hex(dark ? 0x8A3DFFu : 0xD2A8FFu)}};
                    if (auto br = Linear(bake_dc_.Get(), {0, 0}, {dst.right, dst.bottom}, st, 3)) bake_dc_->FillRectangle(dst, br.Get());
                }
            });
            if (!ok) { slot = {}; return nullptr; }
            BakeBlur(slot.wall.Get(), 2.7f * s, 1.08f, slot.frost_mid);
            BakeBlur(slot.wall.Get(), 8.2f * s, 1.12f, slot.frost_heavy);
            slot.key = {w, h, dark, sq, false}; ++backdrop_bake_count_;
        }
        if (need_mica && !slot.key.has_mica) {
            BakeBlur(slot.wall.Get(), 4.2f * s, 1.55f, slot.acrylic_blur);
            BakeBlur(slot.wall.Get(), 16.5f * s, 1.58f, slot.mica_blur);
            slot.key.has_mica = true;
        }
        return &slot;
    }

    static void DrawInnerSheen(ID2D1DeviceContext* dc, ID2D1Factory* f, const D2D1_RECT_F& rc, float r_px, float s, bool dark, float glare, float angle) noexcept {
        const float w = rc.right - rc.left, h = rc.bottom - rc.top;
        if (glare <= 0.01f || w < 4.f || h < 4.f) return;
        const float r = std::min({r_px, w * 0.5f, h * 0.5f});
        WithRoundClip(dc, f, rc, r, [&] {
            const float rad = (180.f + angle) * 0.01745329252f, pk = std::clamp(glare * (dark ? 0.14f : 0.22f), 0.f, 0.32f);
            const D2D1_GRADIENT_STOP st[3] = {{0.f, {1, 1, 1, pk}}, {0.48f, {1, 1, 1, pk * 0.28f}}, {1.f, {1, 1, 1, 0}}};
            Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> sc; Microsoft::WRL::ComPtr<ID2D1RadialGradientBrush> rbr;
            if (SUCCEEDED(dc->CreateGradientStopCollection(st, 3, &sc)) &&
                SUCCEEDED(dc->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(
                    {rc.left + w * (0.5f - std::sin(rad) * 0.42f), rc.top + h * (0.5f + std::cos(rad) * 0.42f)}, {0, 0}, w * 0.72f, h * 0.75f), sc.Get(), &rbr)))
                dc->FillRectangle(rc, rbr.Get());
            const float pad = std::min(r * 0.75f, w * 0.32f);
            if (w > pad * 2.f + 2.f)
                if (auto br = Solid(dc, {1, 1, 1, std::clamp(glare * (dark ? 0.34f : 0.56f), 0.f, 0.72f)}))
                    dc->DrawLine({rc.left + pad, rc.top + 0.85f * s}, {rc.right - pad, rc.top + 0.85f * s}, br.Get(), std::max(1.f, 0.9f * s));
        });
    }

    bool DrawGlassShape(ID2D1Factory* f, const BackdropSet& bg, uint32_t w, uint32_t h, const D2D1_RECT_F& rc,
                        float r_px, float s, bool dark, const GlassSpec& sp, D2D1_COLOR_F tint, float light_angle, float sheen_angle) noexcept {
        bool gpu_ok = false;
#ifdef PULSE_WINDOW_GLASS
        Microsoft::WRL::ComPtr<ID2D1Factory1> f1;
        if (SUCCEEDED(f->QueryInterface(IID_PPV_ARGS(&f1)))) {
            desktop::render::TileGlassConfig cfg{};
            cfg.corner_radius_dip = r_px / s; cfg.dark_appearance = dark; cfg.sharp_sampling = sp.sharp;
            cfg.frost_amount = sp.frost; cfg.min_blur_dip = sp.min_b; cfg.index_of_refraction = sp.ior;
            cfg.bezel_slope = sp.slope; cfg.refraction_strength = sp.refr; cfg.bezel_ratio = sp.br;
            cfg.bezel_min_dip = sp.bmin; cfg.bezel_max_dip = sp.bmax; cfg.max_displacement_dip = sp.disp;
            cfg.enable_chromatic_aberration = true; cfg.chromatic_spread = sp.ch; cfg.vibrancy = sp.vib;
            cfg.tint = tint; cfg.white_veil_alpha = dark ? sp.dv : sp.lv; cfg.dither_noise_alpha = 0.012f;
            cfg.enable_surface_rim = true; cfg.rim_intensity = sp.rim;
            cfg.enable_drop_shadow = true; cfg.shadow_blur_dip = sp.shb; cfg.shadow_offset_y_dip = sp.shdy;
            cfg.shadow_opacity = dark ? sp.dsh : sp.lsh;
            ID2D1Bitmap1* fsrc = sp.fslot == 2 ? bg.frost_heavy.Get() : (sp.fslot == 1 ? bg.frost_mid.Get() : nullptr);
            const float rw = std::max(1.f, rc.right - rc.left), rh = std::max(1.f, rc.bottom - rc.top);
            const float rad = (light_angle - 90.f) * 0.01745329252f, step = 0.42f * std::min(rw, rh);
            bake_dc_->SetDpi(96.f * s, 96.f * s); bake_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
            glass_renderer_.BeginFrame();
            gpu_ok = glass_renderer_.DrawTile(f1.Get(), bake_dc_.Get(), bg.wall.Get(), w, h, w, h, 0.f, 0.f, s,
                {rc.left / s, rc.top / s, rc.right / s, rc.bottom / s}, cfg, 1.f, true,
                std::clamp(0.5f + std::cos(rad) * step / rw, 0.02f, 0.98f),
                std::clamp(0.5f + std::sin(rad) * step / rh, 0.02f, 0.98f), fsrc, fsrc ? w : 0u, fsrc ? h : 0u);
            glass_renderer_.EndFrame();
            bake_dc_->SetDpi(96.f, 96.f); bake_dc_->SetUnitMode(D2D1_UNIT_MODE_DIPS); bake_dc_->SetTransform(D2D1::Matrix3x2F::Identity());
        }
#else
        (void)light_angle;
#endif
        if (gpu_ok) { DrawInnerSheen(bake_dc_.Get(), f, rc, r_px, s, dark, sp.glare, sheen_angle); return true; }
        const float r = std::min({r_px, (rc.right - rc.left) * 0.5f, (rc.bottom - rc.top) * 0.5f});
        WithRoundClip(bake_dc_.Get(), f, rc, r, [&] {
            ID2D1Bitmap1* src = (sp.fslot == 2 && bg.frost_heavy) ? bg.frost_heavy.Get() : (sp.fslot == 1 && bg.frost_mid) ? bg.frost_mid.Get() : bg.wall.Get();
            bake_dc_->DrawBitmap(src, D2D1::RectF(0, 0, float(w), float(h)), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            if (auto br = Solid(bake_dc_.Get(), tint)) bake_dc_->FillRectangle(rc, br.Get());
        });
        DrawGlassCapsuleSpecularRim(bake_dc_.Get(), rc, r, s, dark, true);
        return false;
    }

    static void DrawMiniChrome(ID2D1DeviceContext* dc, const D2D1_RECT_F& pl, float s, bool dark, bool liq) noexcept {
        const float pw = pl.right - pl.left, ph = pl.bottom - pl.top;
        if (pw < 18.f * s || ph < 14.f * s) return;
        const float bw = std::clamp(pw * 0.24f, 12.f * s, 24.f * s), bh = std::max(2.f, 3.f * s);
        if (auto br = Solid(dc, dark ? D2D1_COLOR_F{0.84f, 0.89f, 0.96f, liq ? 0.50f : 0.36f} : D2D1_COLOR_F{0.35f, 0.39f, 0.45f, liq ? 0.46f : 0.42f}))
            dc->FillRoundedRectangle(D2D1::RoundedRect({pl.left + 7.f * s, pl.top + 7.f * s, pl.left + 7.f * s + bw, pl.top + 7.f * s + bh}, bh * 0.5f, bh * 0.5f), br.Get());
        const float panw = std::clamp(pw * 0.42f, 14.f * s, pw * 0.48f), ins = 6.f * s;
        const D2D1_RECT_F prc{pl.right - ins - panw, pl.top + ins, pl.right - ins, pl.bottom - ins};
        if (prc.right > prc.left + 4.f && prc.bottom > prc.top + 4.f) {
            const float pr = (liq ? 4.5f : 3.0f) * s;
            if (auto br = Solid(dc, liq ? (dark ? D2D1_COLOR_F{0.14f, 0.17f, 0.24f, 0.52f} : D2D1_COLOR_F{1, 1, 1, 0.58f}) : (dark ? Hex(0x2A2D33, 0.94f) : Hex(0xFFFFFF, 0.95f))))
                dc->FillRoundedRectangle(D2D1::RoundedRect(prc, pr, pr), br.Get());
            if (auto br = Solid(dc, liq ? (dark ? D2D1_COLOR_F{1, 1, 1, 0.24f} : D2D1_COLOR_F{1, 1, 1, 0.65f}) : (dark ? D2D1_COLOR_F{1, 1, 1, 0.10f} : Hex(0xE2E6EB))))
                dc->DrawRoundedRectangle(D2D1::RoundedRect(prc, pr, pr), br.Get(), std::max(1.f, 0.85f * s));
        }
    }

    void PaintEffect(ID2D1Factory* f, const BackdropSet& bg, const ThumbKey& k, const D2D1_RECT_F& full,
                     int fx, float s, D2D1_COLOR_F accent, const WindowGlassSettings& gs) noexcept {
        const float ix = std::clamp(full.right * 0.11f, 8.f * s, 14.f * s), iy = std::clamp(full.bottom * 0.15f, 8.f * s, 12.f * s);
        const D2D1_RECT_F pl{ix, iy, full.right - ix, full.bottom - iy};
        const float pr = (fx == 4 ? 9.0f : 5.5f) * s;
        const D2D1_COLOR_F tc = k.dark ? Hex(0x1C1F24) : Hex(0xEEF1F5);
        if (fx == 4) {
            auto st = gs; st.Normalize();
            const GlassSpec sp{st.frost < 12, (st.frost >= 40 && bg.frost_heavy) ? 2 : 1,
                std::clamp(0.06f + st.frost * 0.0032f, 0.06f, 0.28f), (st.frost < 12) ? 0.f : (3.8f + st.frost * 0.045f),
                std::clamp(float(st.ior) + 0.14f, 1.44f, 2.05f), 2.85f, 0.88f, 0.34f, 5.5f, 14.f, 22.f,
                std::clamp(0.11f + st.dispersion * 0.008f, 0.11f, 0.30f), 1.62f,
                0.12f, 0.14f, 0.03f, 0.07f, 1.24f, 7.f, 3.5f, 0.48f, 0.24f, 0.95f, float(st.angle)};
            DrawGlassShape(f, bg, k.w, k.h, pl, pr, s, k.dark, sp,
                           k.dark ? D2D1_COLOR_F{0.08f, 0.10f, 0.16f, 0.12f} : D2D1_COLOR_F{0.97f, 0.985f, 1.f, 0.14f}, sp.angle, -45.f);
            DrawMiniChrome(bake_dc_.Get(), pl, s, k.dark, true);
        } else {
            if (auto sh = Solid(bake_dc_.Get(), {0, 0, 0, k.dark ? 0.34f : 0.14f}))
                bake_dc_->FillRoundedRectangle(D2D1::RoundedRect({pl.left, pl.top + 2.f * s, pl.right, pl.bottom + 2.5f * s}, pr, pr), sh.Get());
            WithRoundClip(bake_dc_.Get(), f, pl, pr, [&] {
                if (ID2D1Bitmap1* blur = (fx == 1) ? bg.acrylic_blur.Get() : (fx >= 2 ? bg.mica_blur.Get() : nullptr))
                    bake_dc_->DrawBitmap(blur, full, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                static constexpr float kMix[4][2] = {{0.f, 0.f}, {0.f, 0.f}, {0.08f, 0.08f}, {0.32f, 0.34f}};
                static constexpr float kAlp[4][2] = {{1.f, 1.f}, {0.36f, 0.54f}, {0.64f, 0.74f}, {0.62f, 0.68f}};
                const int d = k.dark ? 1 : 0;
                const D2D1_COLOR_F col = WithAlpha(kMix[fx][d] > 0.f ? MixColor(tc, {accent.r, accent.g, accent.b, 1.f}, kMix[fx][d]) : tc, kAlp[fx][d]);
                if (auto br = Solid(bake_dc_.Get(), col)) bake_dc_->FillRectangle(pl, br.Get());
                if (fx == 1) {
                    const D2D1_GRADIENT_STOP fs[2] = {{0.f, {1, 1, 1, k.dark ? 0.08f : 0.10f}}, {1.f, {1, 1, 1, 0}}};
                    if (auto fb = Linear(bake_dc_.Get(), {pl.left, pl.top}, {pl.right, pl.bottom}, fs, 2)) bake_dc_->FillRectangle(pl, fb.Get());
                }
                DrawMiniChrome(bake_dc_.Get(), pl, s, k.dark, false);
            });
            if (auto br = Solid(bake_dc_.Get(), k.dark ? D2D1_COLOR_F{1, 1, 1, fx == 1 ? 0.22f : 0.14f} : D2D1_COLOR_F{0.06f, 0.09f, 0.14f, fx == 0 ? 0.14f : 0.11f}))
                bake_dc_->DrawRoundedRectangle(D2D1::RoundedRect(pl, pr, pr), br.Get(), std::max(1.f, 0.9f * s));
        }
        if (!k.enabled)
            if (auto br = Solid(bake_dc_.Get(), k.dark ? D2D1_COLOR_F{0.08f, 0.09f, 0.12f, 0.55f} : D2D1_COLOR_F{0.94f, 0.95f, 0.97f, 0.58f}))
                bake_dc_->FillRectangle(full, br.Get());
    }

    void PaintStyle(ID2D1Factory* f, const BackdropSet& bg, const ThumbKey& k, const D2D1_RECT_F& full, int pi, float s, float out_r) noexcept {
        const float pmx = full.right * 0.17f, ph = std::clamp(full.bottom * 0.59f, 22.f * s, full.bottom - 14.f * s);
        const D2D1_RECT_F pill{pmx, (full.bottom - ph) * 0.5f, full.right - pmx, (full.bottom + ph) * 0.5f};
        const float pr = ph * 0.5f;
        static constexpr GlassSpec kS[4] = {
            {true,  0, 0.04f,  0.f, 1.44f, 2.65f, 0.80f, 0.34f, 5.0f, 11.5f, 16.f, 0.08f, 1.46f, 0.04f, 0.05f, 0.02f, 0.05f, 1.16f, 7.0f, 4.0f, 0.48f, 0.22f, 0.92f, -45.f},
            {false, 1, 0.24f,  8.4f, 1.48f, 2.60f, 0.82f, 0.36f, 5.5f, 12.5f, 18.f, 0.08f, 1.38f, 0.20f, 0.24f, 0.03f, 0.09f, 1.02f, 7.5f, 4.0f, 0.50f, 0.24f, 0.84f, -45.f},
            {false, 2, 0.62f, 11.0f, 1.36f, 2.20f, 0.56f, 0.30f, 4.5f, 10.0f, 11.f, 0.04f, 1.24f, 0.38f, 0.44f, 0.05f, 0.16f, 0.80f, 8.0f, 4.0f, 0.52f, 0.25f, 0.70f, -45.f},
            {true,  0, 0.00f,  0.f, 1.78f, 3.05f, 0.96f, 0.44f, 8.5f, 18.5f, 23.f, 0.28f, 1.68f, 0.03f, 0.03f, 0.02f, 0.04f, 1.38f, 8.5f, 4.5f, 0.56f, 0.26f, 1.15f, -38.f},
        };
        const GlassSpec& sp = kS[std::clamp(pi, 0, 3)];
        const D2D1_COLOR_F tint = k.dark
            ? D2D1_COLOR_F{pi == 2 ? 0.11f : (pi == 3 ? 0.06f : 0.08f), pi == 2 ? 0.13f : (pi == 3 ? 0.08f : 0.10f), pi == 2 ? 0.19f : (pi == 3 ? 0.14f : 0.16f), sp.da}
            : D2D1_COLOR_F{pi == 1 || pi == 2 ? 0.97f : 0.98f, pi == 1 || pi == 2 ? 0.985f : 0.99f, 1.f, sp.la};
        if (DrawGlassShape(f, bg, k.w, k.h, pill, pr, s, k.dark, sp, tint, sp.angle, sp.angle) && pi == 3) {
            const D2D1_GRADIENT_STOP ps[4] = {
                {0.00f, {0.42f, 0.90f, 1.00f, k.dark ? 0.24f : 0.18f}}, {0.34f, {0.70f, 0.50f, 1.00f, k.dark ? 0.14f : 0.11f}},
                {0.68f, {1.00f, 0.48f, 0.74f, k.dark ? 0.20f : 0.14f}}, {1.00f, {1.00f, 0.86f, 0.46f, k.dark ? 0.24f : 0.18f}}};
            if (auto pb = Linear(bake_dc_.Get(), {pill.left, pill.top}, {pill.right, pill.bottom}, ps, 4)) {
                const float ins = 1.75f * s, ir = std::max(0.f, pr - ins);
                bake_dc_->DrawRoundedRectangle(D2D1::RoundedRect({pill.left + ins, pill.top + ins, pill.right - ins, pill.bottom - ins}, ir, ir), pb.Get(), std::max(1.f, 1.2f * s));
            }
        }
        const float ins = 0.5f * s;
        if (auto br = Solid(bake_dc_.Get(), k.dark ? D2D1_COLOR_F{1, 1, 1, 0.12f} : D2D1_COLOR_F{0.06f, 0.09f, 0.14f, 0.09f}))
            bake_dc_->DrawRoundedRectangle(D2D1::RoundedRect({ins, ins, full.right - ins, full.bottom - ins},
                std::max(0.f, out_r - ins), std::max(0.f, out_r - ins)), br.Get(), std::max(1.f, 0.85f * s));
    }

    Microsoft::WRL::ComPtr<ID2D1Device> bound_device_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> bake_dc_;
    Microsoft::WRL::ComPtr<ID2D1Effect> blur_fx_, sat_fx_;
    std::array<Microsoft::WRL::ComPtr<ID2D1Bitmap1>, 2> decoded_wall_src_{};
    std::array<bool, 2> decoded_wall_attempted_{false, false};
    std::array<BackdropSet, 2> backdrop_slots_{};
    std::array<CacheEntry, 5> effect_cache_{};
    std::array<CacheEntry, 4> style_cache_{};
#ifdef PULSE_WINDOW_GLASS
    desktop::render::TileLiquidGlassRenderer glass_renderer_;
#endif
    uint64_t backdrop_bake_count_ = 0, thumb_bake_count_ = 0;
};

} // namespace pulse::ui
