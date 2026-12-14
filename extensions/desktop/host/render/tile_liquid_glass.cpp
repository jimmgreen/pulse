// tile_liquid_glass.cpp - macOS Tahoe-style Liquid Glass single-pass HLSL renderer for desktop tiles.
#include "host/render/tile_liquid_glass.h"

#include <d2d1effectauthor.h>
#include <d3dcommon.h>

// Generated at build time by fxc.exe from host/render/shaders/tile_liquid_glass.hlsl:
#include "tile_liquid_glass_ps.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <execution>
#include <thread>
#include <vector>
#include <cstring>
#include <mutex>
#include <new>

namespace pulse::desktop::render {

using Microsoft::WRL::ComPtr;

namespace {

// {6A9D2F14-7C81-4B5E-9213-4F8EA23B7109}
constexpr GUID CLSID_PulseTileLiquidGlass = {
    0x6a9d2f14, 0x7c81, 0x4b5e, {0x92, 0x13, 0x4f, 0x8e, 0xa2, 0x3b, 0x71, 0x09}};
// {8C4E1B72-3D29-4F0A-A567-1D9C4452E831}
constexpr GUID CLSID_PulseTileLiquidGlassShader = {
    0x8c4e1b72, 0x3d29, 0x4f0a, {0xa5, 0x67, 0x1d, 0x9c, 0x44, 0x52, 0xe8, 0x31}};

struct alignas(16) TileGlassShaderConstants {
    float rect_x, rect_y, rect_w, rect_h;
    float radius_px, bezel_px, ior, bezel_slope;
    float dmax_px, inv_snell_max, chromatic_spread, dpi_scale;
    float sigma_px, frost_mix, vibrancy, overall_opacity;
    float tint_r, tint_g, tint_b, tint_a;
    float veil_eff, dither_alpha, rim_gain, has_frost_tex;
    float bounds_min_x, bounds_min_y, bounds_max_x, bounds_max_y;
    float sharp_scale_x, sharp_scale_y, frost_scale_x, frost_scale_y;
    float sharp_max_x, sharp_max_y, frost_max_x, frost_max_y;
    float key_dir_x, key_dir_y, rim_band_px, rim_stroke_strength;
    float key_pt_x, key_pt_y, fill_pt_x, fill_pt_y;
    float inv_span_diag, dark_outer_a, corner_gain_mul, amb_a;
};
static_assert(sizeof(TileGlassShaderConstants) == 192);

inline float SafeFinite(float v, float fallback) noexcept {
    return std::isfinite(v) ? v : fallback;
}

struct TileGlassEffectPayload {
    TileGlassShaderConstants constants{};
    GlassIntRect output_rect_px{};
    GlassIntRect input_bounds_px{};
    int32_t sharp_w = 1;
    int32_t sharp_h = 1;
    int32_t frost_w = 1;
    int32_t frost_h = 1;
    int32_t sample_pad_px = 16;
    int32_t pin_full_input = 0;
};

class TileLiquidGlassDrawTransform final : public ID2D1DrawTransform {
public:
    TileLiquidGlassDrawTransform() = default;

    IFACEMETHODIMP_(ULONG) AddRef() override {
        return ref_count_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG count = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (count == 0) delete this;
        return count;
    }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) ||
            riid == __uuidof(ID2D1TransformNode) ||
            riid == __uuidof(ID2D1Transform) ||
            riid == __uuidof(ID2D1DrawTransform)) {
            *ppv = static_cast<ID2D1DrawTransform*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    IFACEMETHODIMP_(UINT32) GetInputCount() const override { return 2; }

    IFACEMETHODIMP SetDrawInfo(ID2D1DrawInfo* draw_info) override {
        if (!draw_info) return E_INVALIDARG;
        draw_info_ = draw_info;
        D2D1_INPUT_DESCRIPTION desc{};
        desc.filter = D2D1_FILTER_MIN_MAG_MIP_LINEAR;
        desc.levelOfDetailCount = 0;
        HRESULT hr = draw_info_->SetInputDescription(0, desc);
        if (FAILED(hr)) return hr;
        hr = draw_info_->SetInputDescription(1, desc);
        if (FAILED(hr)) return hr;
        draw_info_->SetInstructionCountHint(128);
        hr = draw_info_->SetPixelShader(CLSID_PulseTileLiquidGlassShader, D2D1_PIXEL_OPTIONS_NONE);
        if (FAILED(hr)) return hr;
        return PushConstants();
    }

    IFACEMETHODIMP MapOutputRectToInputRects(const D2D1_RECT_L* output_rect,
                                             D2D1_RECT_L* input_rects,
                                             UINT32 input_rects_count) const override {
        if (!output_rect || !input_rects || input_rects_count != 2) return E_INVALIDARG;
        const int32_t pad = std::clamp(payload_.sample_pad_px, 4, kGlassMaxInputHalo);
        const GlassIntRect query = payload_.pin_full_input
            ? payload_.output_rect_px
            : GlassIntRect{output_rect->left, output_rect->top, output_rect->right, output_rect->bottom};
        const auto bounded = BoundedGlassInputRect(query, payload_.input_bounds_px, pad);

        auto map_to_native = [](const GlassIntRect& scene_r,
                                float bx, float by,
                                float sx, float sy,
                                int32_t max_w, int32_t max_h) noexcept -> D2D1_RECT_L {
            const int32_t safe_w = std::max(1, max_w);
            const int32_t safe_h = std::max(1, max_h);
            int32_t l = static_cast<int32_t>(std::floor((static_cast<float>(scene_r.left) - bx) * sx)) - 1;
            int32_t t = static_cast<int32_t>(std::floor((static_cast<float>(scene_r.top) - by) * sy)) - 1;
            int32_t r = static_cast<int32_t>(std::ceil((static_cast<float>(scene_r.right) - bx) * sx)) + 1;
            int32_t b = static_cast<int32_t>(std::ceil((static_cast<float>(scene_r.bottom) - by) * sy)) + 1;
            l = std::clamp(l, 0, safe_w - 1);
            t = std::clamp(t, 0, safe_h - 1);
            r = std::clamp(r, l + 1, safe_w);
            b = std::clamp(b, t + 1, safe_h);
            return D2D1_RECT_L{l, t, r, b};
        };

        const auto& c = payload_.constants;
        input_rects[0] = map_to_native(bounded, c.bounds_min_x, c.bounds_min_y,
                                       c.sharp_scale_x, c.sharp_scale_y,
                                       payload_.sharp_w, payload_.sharp_h);
        input_rects[1] = map_to_native(bounded, c.bounds_min_x, c.bounds_min_y,
                                       c.frost_scale_x, c.frost_scale_y,
                                       payload_.frost_w, payload_.frost_h);
        return S_OK;
    }

    IFACEMETHODIMP MapInputRectsToOutputRect(const D2D1_RECT_L* input_rects,
                                             const D2D1_RECT_L* /*input_opaque_sub_rects*/,
                                             UINT32 input_rect_count,
                                             D2D1_RECT_L* output_rect,
                                             D2D1_RECT_L* output_opaque_sub_rect) override {
        if (!input_rects || !output_rect || !output_opaque_sub_rect || input_rect_count != 2) {
            return E_INVALIDARG;
        }
        const auto& r = payload_.output_rect_px;
        *output_rect = D2D1_RECT_L{r.left, r.top, r.right, r.bottom};
        *output_opaque_sub_rect = D2D1_RECT_L{0, 0, 0, 0};
        return S_OK;
    }

    IFACEMETHODIMP MapInvalidRect(UINT32 input_index,
                                  D2D1_RECT_L invalid_input_rect,
                                  D2D1_RECT_L* invalid_output_rect) const override {
        if (!invalid_output_rect || input_index >= 2) return E_INVALIDARG;
        const auto& c = payload_.constants;
        const float inv_sx = 1.0f / std::max(1e-5f, input_index == 0 ? c.sharp_scale_x : c.frost_scale_x);
        const float inv_sy = 1.0f / std::max(1e-5f, input_index == 0 ? c.sharp_scale_y : c.frost_scale_y);
        const LONG pad = static_cast<LONG>(std::clamp(payload_.sample_pad_px, 4, kGlassMaxInputHalo));
        *invalid_output_rect = D2D1_RECT_L{
            static_cast<LONG>(std::floor(c.bounds_min_x + static_cast<float>(invalid_input_rect.left) * inv_sx)) - pad,
            static_cast<LONG>(std::floor(c.bounds_min_y + static_cast<float>(invalid_input_rect.top) * inv_sy)) - pad,
            static_cast<LONG>(std::ceil(c.bounds_min_x + static_cast<float>(invalid_input_rect.right) * inv_sx)) + pad,
            static_cast<LONG>(std::ceil(c.bounds_min_y + static_cast<float>(invalid_input_rect.bottom) * inv_sy)) + pad,
        };
        return S_OK;
    }

    void SetPayload(const TileGlassEffectPayload& payload) noexcept {
        payload_ = payload;
        dirty_ = true;
    }

    const TileGlassEffectPayload& Payload() const noexcept { return payload_; }

    HRESULT PushConstants() noexcept {
        if (!draw_info_) return S_OK;
        dirty_ = false;
        return draw_info_->SetPixelShaderConstantBuffer(
            reinterpret_cast<const BYTE*>(&payload_.constants),
            static_cast<UINT32>(sizeof(payload_.constants)));
    }

    bool Dirty() const noexcept { return dirty_; }

private:
    ~TileLiquidGlassDrawTransform() = default;

    std::atomic<ULONG> ref_count_{1};
    ComPtr<ID2D1DrawInfo> draw_info_;
    TileGlassEffectPayload payload_{};
    bool dirty_ = true;
};

class TileLiquidGlassEffectImpl final : public ID2D1EffectImpl {
public:
    static HRESULT CALLBACK CreateEffect(IUnknown** effect_impl) noexcept {
        if (!effect_impl) return E_POINTER;
        auto* inst = new (std::nothrow) TileLiquidGlassEffectImpl();
        if (!inst) return E_OUTOFMEMORY;
        *effect_impl = static_cast<ID2D1EffectImpl*>(inst);
        return S_OK;
    }

    IFACEMETHODIMP_(ULONG) AddRef() override {
        return ref_count_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG count = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (count == 0) delete this;
        return count;
    }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID2D1EffectImpl)) {
            *ppv = static_cast<ID2D1EffectImpl*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    IFACEMETHODIMP Initialize(ID2D1EffectContext* ctx, ID2D1TransformGraph* graph) override {
        if (!ctx || !graph) return E_INVALIDARG;
        if (!ctx->IsShaderLoaded(CLSID_PulseTileLiquidGlassShader)) {
            const HRESULT hr = ctx->LoadPixelShader(
                CLSID_PulseTileLiquidGlassShader,
                g_tile_liquid_glass_ps,
                static_cast<UINT32>(sizeof(g_tile_liquid_glass_ps)));
            if (FAILED(hr)) return hr;
        }
        draw_transform_.Attach(new (std::nothrow) TileLiquidGlassDrawTransform());
        if (!draw_transform_) return E_OUTOFMEMORY;
        return graph->SetSingleTransformNode(draw_transform_.Get());
    }

    IFACEMETHODIMP PrepareForRender(D2D1_CHANGE_TYPE /*change_type*/) override {
        if (draw_transform_ && draw_transform_->Dirty()) {
            return draw_transform_->PushConstants();
        }
        return S_OK;
    }

    IFACEMETHODIMP SetGraph(ID2D1TransformGraph* /*graph*/) override { return E_NOTIMPL; }

    static HRESULT CALLBACK SetParamsThunk(IUnknown* effect, const BYTE* data, UINT32 size) noexcept {
        if (!effect) return E_INVALIDARG;
        return static_cast<TileLiquidGlassEffectImpl*>(static_cast<ID2D1EffectImpl*>(effect))->SetParams(data, size);
    }

    static HRESULT CALLBACK GetParamsThunk(const IUnknown* effect, BYTE* data, UINT32 size, UINT32* actual) noexcept {
        if (!effect) return E_INVALIDARG;
        return static_cast<const TileLiquidGlassEffectImpl*>(static_cast<const ID2D1EffectImpl*>(effect))
            ->GetParams(data, size, actual);
    }

    HRESULT SetParams(const BYTE* data, UINT32 size) noexcept {
        if (!data || size != sizeof(TileGlassEffectPayload) || !draw_transform_) return E_INVALIDARG;
        TileGlassEffectPayload payload{};
        std::memcpy(&payload, data, sizeof(payload));
        draw_transform_->SetPayload(payload);
        return S_OK;
    }

    HRESULT GetParams(BYTE* data, UINT32 size, UINT32* actual) const noexcept {
        if (actual) *actual = static_cast<UINT32>(sizeof(TileGlassEffectPayload));
        if (!data) return S_OK;
        if (size < sizeof(TileGlassEffectPayload) || !draw_transform_) return E_INVALIDARG;
        std::memcpy(data, &draw_transform_->Payload(), sizeof(TileGlassEffectPayload));
        return S_OK;
    }

private:
    TileLiquidGlassEffectImpl() = default;
    ~TileLiquidGlassEffectImpl() = default;

    std::atomic<ULONG> ref_count_{1};
    ComPtr<TileLiquidGlassDrawTransform> draw_transform_;
};

std::mutex g_tile_reg_mtx;
std::vector<ID2D1Factory1*> g_tile_registered_factories;

bool EnsureTileLiquidGlassEffectRegistered(ID2D1Factory1* factory, bool force_reregister = false) noexcept {
    if (!factory) return false;
    std::lock_guard<std::mutex> lock(g_tile_reg_mtx);
    bool seen = false;
    for (ID2D1Factory1* existing : g_tile_registered_factories) {
        if (existing == factory) {
            seen = true;
            break;
        }
    }
    if (seen && !force_reregister) return true;
    static constexpr PCWSTR kEffectXml =
        L"<?xml version='1.0'?>"
        L"<Effect>"
        L"  <Property name='DisplayName' type='string' value='PulseTileLiquidGlass'/>"
        L"  <Property name='Author' type='string' value='Pulse'/>"
        L"  <Property name='Category' type='string' value='Material'/>"
        L"  <Property name='Description' type='string' value='Tahoe Tile Liquid Glass'/>"
        L"  <Inputs>"
        L"    <Input name='Sharp'/>"
        L"    <Input name='Frost'/>"
        L"  </Inputs>"
        L"  <Property name='Params' type='blob'>"
        L"    <Property name='DisplayName' type='string' value='Params'/>"
        L"  </Property>"
        L"</Effect>";
    const D2D1_PROPERTY_BINDING bindings[] = {
        {L"Params", &TileLiquidGlassEffectImpl::SetParamsThunk, &TileLiquidGlassEffectImpl::GetParamsThunk},
    };
    const HRESULT hr = factory->RegisterEffectFromString(
        CLSID_PulseTileLiquidGlass, kEffectXml, bindings, ARRAYSIZE(bindings),
        &TileLiquidGlassEffectImpl::CreateEffect);
    if (FAILED(hr)) return false;
    if (!seen) {
        try {
            g_tile_registered_factories.push_back(factory);
        } catch (...) {}
    }
    return true;
}

inline float ComputeSnellPeakValue(float ior, float slope) noexcept {
    // Superellipse bezel derivative dh(x) is strictly decreasing in x -> peak occurs at x = 1e-4.
    const float safe_ior = std::max(1.01f, ior);
    const float safe_slope = std::max(0.1f, slope);
    constexpr float x = 1e-4f;
    const float u = 1.0f - x;
    const float u3 = u * u * u;
    const float u4 = u3 * u;
    const float dh = u3 / std::pow(std::max(1e-6f, 1.0f - u4), 0.75f) * safe_slope;
    const float theta_in = std::atan(dh);
    const float sin_out = std::clamp(std::sin(theta_in) / safe_ior, -0.9999f, 0.9999f);
    const float theta_out = std::asin(sin_out);
    return std::max(1e-5f, std::tan(theta_in - theta_out));
}

// Exterior pads of the erf ambient+contact shadow, in DIPs. The shadow is computed per card size: a 9-slice of
// one 140 DIP card stretched its edge strips (still ramping up from the corners at 3 sigma = 60 DIP) over longer
// cards and crushed them on short ones, so every corner showed a pale notch with a seam where the strip began.
constexpr int kShadowPadSideDip = 52;
constexpr int kShadowPadTopDip = 44;
constexpr int kShadowPadBottomDip = 66;
constexpr float kShadowTexelDip = 2.0f;  // the blur is 20 DIP, the contact shadow 6 DIP
constexpr size_t kShadowCacheMax = 32;

inline float RoundedRectSdf(float px, float py, float hx, float hy, float r) noexcept {
    const float qx = std::fabs(px) - (hx - r);
    const float qy = std::fabs(py) - (hy - r);
    const float ox = std::max(qx, 0.0f);
    const float oy = std::max(qy, 0.0f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
}

TileGlassConfig MakeBaseTahoeConfig(bool dark_mode) noexcept {
    TileGlassConfig cfg{};
    if (!dark_mode) {
        // Reference TahoeClearLight preset (gentle milky veil so dark ink reads cleanly over warm/vivid backdrops)
        cfg.refraction_strength = 0.74f;
        cfg.bezel_max_dip = 26.0f;
        cfg.max_displacement_dip = 64.0f;
        cfg.enable_chromatic_aberration = true;
        cfg.chromatic_spread = 0.13f;
        cfg.frost_amount = 0.08f;
        cfg.min_blur_dip = 0.0f;
        cfg.vibrancy = 1.80f;
        cfg.tint = D2D1::ColorF(0.98f, 0.985f, 1.00f, 0.16f);
        cfg.white_veil_alpha = 0.05f;
        cfg.dark_appearance = false;
        cfg.rim_intensity = 0.95f;
        cfg.enable_drop_shadow = true;
        cfg.shadow_blur_dip = 20.0f;
        cfg.shadow_offset_y_dip = 14.0f;
        cfg.shadow_opacity = 0.45f;
    } else {
        // Reference TahoeClearDark preset (WacOS smoked body tint so white ink stays crisp across bright scenes)
        cfg.refraction_strength = 0.72f;
        cfg.bezel_max_dip = 26.0f;
        cfg.max_displacement_dip = 64.0f;
        cfg.enable_chromatic_aberration = true;
        cfg.chromatic_spread = 0.13f;
        cfg.frost_amount = 0.16f;
        cfg.min_blur_dip = 0.0f;
        cfg.vibrancy = 1.76f;
        cfg.tint = D2D1::ColorF(0.06f, 0.07f, 0.10f, 0.28f);
        cfg.white_veil_alpha = 0.03f;
        cfg.dark_appearance = true;
        cfg.rim_intensity = 0.90f;
        cfg.enable_drop_shadow = true;
        cfg.shadow_blur_dip = 22.0f;
        cfg.shadow_offset_y_dip = 15.0f;
        cfg.shadow_opacity = 0.54f;
    }
    return cfg;
}

} // namespace

TileGlassConfig MakeTileGlassConfig(const model::BeautifySettings& settings,
                                    float corner_radius_dip,
                                    bool elevated_hover,
                                    bool energy_saver) noexcept {
    TileGlassConfig cfg = MakeBaseTahoeConfig(settings.dark_mode);
    cfg.corner_radius_dip = std::clamp(corner_radius_dip, 4.0f, 48.0f);

    const float base_refract = cfg.refraction_strength;
    const float base_frost = cfg.frost_amount;
    const float base_rim = cfg.rim_intensity;

    if (settings.glass_reference) {
        const auto& opt = settings.glass_options;
        const float thickness = static_cast<float>(std::clamp(opt.thickness, 1.0, 80.0));
        const float ior = static_cast<float>(std::clamp(opt.ior, 1.0, 4.0));
        const float disp = static_cast<float>(std::clamp(opt.dispersion, 0.0, 50.0));
        const float blur_r = static_cast<float>(std::clamp(opt.blur_radius, 1.0, 200.0));
        const float glare = static_cast<float>(std::clamp(opt.glare_factor, 0.0, 120.0));
        const float tint_a = static_cast<float>(std::clamp(opt.tint_a, 0.0, 100.0));

        // At Studio defaults (thickness=20, ior=1.4, dispersion=7, blur=1, glare=90, tint_a=0),
        // every parameter maps 1:1 to the reference Tahoe preset while sliders stay continuously responsive.
        cfg.bezel_max_dip = std::clamp(thickness * 1.3f, 6.0f, 48.0f);
        cfg.refraction_strength = std::clamp(base_refract * (thickness / 20.0f), 0.10f, 1.0f);
        cfg.index_of_refraction = std::clamp(1.50f + (ior - 1.4f) * 0.85f, 1.05f, 2.60f);
        cfg.chromatic_spread = (disp <= 0.05f) ? 0.0f : std::clamp(0.13f * (disp / 7.0f), 0.0f, 0.35f);
        cfg.enable_chromatic_aberration = (cfg.chromatic_spread > 0.001f);

        if (blur_r <= 1.05f) {
            cfg.frost_amount = base_frost;
            cfg.min_blur_dip = 0.0f;
        } else {
            cfg.frost_amount = std::clamp(base_frost + (blur_r - 1.0f) / 45.0f, 0.0f, 1.0f);
            cfg.min_blur_dip = (blur_r > 20.0f) ? std::min(22.0f, (blur_r - 20.0f) * 0.22f) : 0.0f;
        }
        cfg.rim_intensity = std::clamp(base_rim * (glare / 90.0f), 0.0f, 1.30f);

        if (tint_a > 0.5f) {
            const float tr = static_cast<float>(std::clamp(opt.tint_r, 0.0, 255.0)) / 255.0f;
            const float tg = static_cast<float>(std::clamp(opt.tint_g, 0.0, 255.0)) / 255.0f;
            const float tb = static_cast<float>(std::clamp(opt.tint_b, 0.0, 255.0)) / 255.0f;
            const float ta = std::clamp(tint_a / 100.0f, 0.0f, 0.78f);
            cfg.tint = D2D1::ColorF(tr, tg, tb, ta);
        }
    } else {
        // Curated Liquid Glass modes (5/0=清透水滴, 1=标准液态, 3=柔雾凝脂, 2=流光棱镜, 4=Custom legacy)
        switch (settings.glass_preset) {
        case 1: // 标准液态: the reference TintedAccent recipe with the theme's neutral tint (a touch more frost
                // and body than 清透水滴, so text over busy wallpapers stays readable).
            cfg.refraction_strength = 0.72f;
            cfg.bezel_max_dip = 26.0f;
            cfg.max_displacement_dip = 64.0f;
            cfg.chromatic_spread = 0.12f;
            cfg.frost_amount = 0.18f;
            cfg.min_blur_dip = 0.0f;
            cfg.vibrancy = 1.88f;
            cfg.tint = settings.dark_mode
                ? D2D1::ColorF(0.05f, 0.06f, 0.09f, 0.24f)
                : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f);
            cfg.white_veil_alpha = 0.04f;
            cfg.rim_intensity = 0.95f;
            cfg.shadow_blur_dip = 20.0f;
            cfg.shadow_offset_y_dip = 14.0f;
            cfg.shadow_opacity = 0.48f;
            break;
        case 2: // 流光棱镜 (Deep Prism — vivid thick crystal bevel + rainbow dispersion)
            cfg.refraction_strength = 0.94f;
            cfg.bezel_max_dip = 36.0f;
            cfg.max_displacement_dip = 72.0f;
            cfg.index_of_refraction = 1.78f;
            cfg.chromatic_spread = 0.24f;
            cfg.frost_amount = 0.04f;
            cfg.min_blur_dip = 0.0f;
            cfg.vibrancy = 2.04f;
            cfg.rim_intensity = 1.14f;
            break;
        case 3: // 柔雾凝脂: the reference GoldenGateFrost preset (its tint is the dark one; light mode keeps the
                // same body as a pale veil).
            cfg.refraction_strength = 0.62f;
            cfg.bezel_max_dip = 24.0f;
            cfg.max_displacement_dip = 60.0f;
            cfg.chromatic_spread = 0.10f;
            cfg.frost_amount = 0.56f;
            cfg.min_blur_dip = 4.5f;
            cfg.vibrancy = 1.80f;
            cfg.tint = settings.dark_mode
                ? D2D1::ColorF(0.10f, 0.11f, 0.15f, 0.28f)
                : D2D1::ColorF(0.96f, 0.97f, 1.00f, 0.28f);
            cfg.white_veil_alpha = 0.05f;
            cfg.rim_intensity = 0.90f;
            cfg.shadow_blur_dip = 20.0f;
            cfg.shadow_offset_y_dip = 14.0f;
            cfg.shadow_opacity = 0.50f;
            break;
        case 0: // 清透水滴 (Clear Droplet -> Exact reference Tahoe Clear)
            break;
        default: { // Custom legacy sliders
            const float th = static_cast<float>(std::clamp<uint8_t>(settings.glass_thickness, 1u, 80u));
            const float ior = static_cast<float>(std::clamp<uint16_t>(settings.glass_ior_x100, 100u, 400u)) * 0.01f;
            const float disp = static_cast<float>(std::min<uint8_t>(settings.glass_dispersion, 50u));
            const float glare = static_cast<float>(std::min<uint8_t>(settings.glass_glare, 120u));
            const float frost = static_cast<float>(std::min<uint8_t>(settings.glass_frost, 100u)) * 0.01f;
            cfg.bezel_max_dip = std::clamp(th * 1.15f, 6.0f, 48.0f);
            cfg.refraction_strength = std::clamp(base_refract * (th / 24.0f), 0.10f, 1.0f);
            cfg.index_of_refraction = std::clamp(ior, 1.05f, 2.60f);
            cfg.chromatic_spread = (disp <= 0.1f) ? 0.0f : std::clamp(0.13f * (disp / 9.0f), 0.0f, 0.35f);
            cfg.enable_chromatic_aberration = (cfg.chromatic_spread > 0.001f);
            cfg.frost_amount = std::clamp(0.06f + frost * 0.85f, 0.0f, 1.0f);
            cfg.rim_intensity = std::clamp(base_rim * (glare / 90.0f), 0.0f, 1.30f);
            break;
        }
        }
    }

    // Scale body tint subtly with user's card opacity (60% is the reference 1.0x sweet spot).
    const float op_norm = std::clamp(static_cast<float>(settings.card_opacity_percent) / 60.0f, 0.45f, 1.50f);
    cfg.tint.a = std::clamp(cfg.tint.a * op_norm, 0.0f, 0.82f);

    if (elevated_hover) {
        cfg.rim_intensity = std::min(1.25f, cfg.rim_intensity + 0.08f);
        cfg.shadow_opacity = std::min(0.70f, cfg.shadow_opacity + 0.07f);
    }
    if (energy_saver) {
        cfg.enable_chromatic_aberration = false;
    }
    return cfg;
}

void TileLiquidGlassRenderer::BeginFrame() noexcept {
    next_slot_ = 0;
    frame_start_shadow_clock_ = shadow_clock_;
}

void TileLiquidGlassRenderer::EndFrame() noexcept {
    next_slot_ = 0;
}

void TileLiquidGlassRenderer::Reset() noexcept {
    slots_.clear();
    next_slot_ = 0;
    shadow_cache_.clear();
    shadow_brush_.Reset();
    std::vector<uint8_t>().swap(shadow_alpha_);
    shadow_clock_ = 0;
    frame_start_shadow_clock_ = 0;
    bound_dc_ = nullptr;
    unavailable_ = false;
}

void TileLiquidGlassRenderer::TrimCaches() noexcept {
    slots_.clear();
    next_slot_ = 0;
    shadow_cache_.clear();
    shadow_brush_.Reset();
    std::vector<uint8_t>().swap(shadow_alpha_);
    frame_start_shadow_clock_ = shadow_clock_;
}

void TileLiquidGlassRenderer::TrimUnusedShadows() noexcept {
    if (shadow_cache_.empty()) return;
    const uint64_t keep_after = frame_start_shadow_clock_;
    shadow_cache_.erase(
        std::remove_if(shadow_cache_.begin(), shadow_cache_.end(),
                       [keep_after](const ShadowEntry& e) { return e.last_use <= keep_after; }),
        shadow_cache_.end());
    if (shadow_cache_.empty()) {
        shadow_cache_.shrink_to_fit();
    }
}

void TileLiquidGlassRenderer::BindContext(ID2D1DeviceContext* dc) noexcept {
    if (bound_dc_ == dc) return;
    Reset();
    bound_dc_ = dc;
}

TileLiquidGlassRenderer::EffectSlot* TileLiquidGlassRenderer::AcquireSlot(
    ID2D1Factory1* factory, ID2D1DeviceContext* dc) noexcept {
    if (!factory || !dc) return nullptr;
    BindContext(dc);
    if (unavailable_) return nullptr;
    if (!EnsureTileLiquidGlassEffectRegistered(factory)) {
        unavailable_ = true;
        return nullptr;
    }

    if (next_slot_ < slots_.size()) {
        return &slots_[next_slot_++];
    }

    EffectSlot s{};
    HRESULT hr = dc->CreateEffect(CLSID_PulseTileLiquidGlass, &s.tile_glass);
    if (FAILED(hr) && EnsureTileLiquidGlassEffectRegistered(factory, true)) {
        hr = dc->CreateEffect(CLSID_PulseTileLiquidGlass, &s.tile_glass);
    }
    if (FAILED(hr) || !s.tile_glass) {
        unavailable_ = true;
        return nullptr;
    }

    try {
        slots_.push_back(std::move(s));
        return &slots_[next_slot_++];
    } catch (...) {
        return nullptr;
    }
}

bool BuildAmbientShadowAlpha(int w_dip, int h_dip, int radius_q, int blur_q, int offset_q,
                            int& out_tw, int& out_th, std::vector<uint8_t>& px) {
    if (w_dip <= 0 || h_dip <= 0 || radius_q < 0 || blur_q <= 0) return false;
    const float kSigma = static_cast<float>(blur_q) * 0.25f;
    const float kOffsetY = static_cast<float>(offset_q) * 0.25f;
    const float kRad = static_cast<float>(radius_q) * 0.5f;
    const float w = static_cast<float>(w_dip), h = static_cast<float>(h_dip);
    const float hw = w * 0.5f, hh = h * 0.5f;
    const float ext_w = w + 2.0f * kShadowPadSideDip;
    const float ext_h = h + static_cast<float>(kShadowPadTopDip + kShadowPadBottomDip);
    const int tw = static_cast<int>(std::ceil(ext_w / kShadowTexelDip));
    const int th = static_cast<int>(std::ceil(ext_h / kShadowTexelDip));
    if (tw <= 0 || th <= 0 || tw > 8192 || th > 8192) return false;
    const float step_x = ext_w / static_cast<float>(tw), step_y = ext_h / static_cast<float>(th);
    const float aa_span = std::max(step_x, step_y);

    const float inv_sig1 = 1.0f / (kSigma * 1.41421356f);
    const float inv_sig2 = 1.0f / ((kSigma * 0.30f) * 1.41421356f);
    struct Column { float local_x, ambient, contact, fade; };
    std::vector<Column> columns(static_cast<size_t>(tw));
    int flat_left = tw, flat_right = -1;
    for (int x = 0; x < tw; ++x) {
        const float ex = (static_cast<float>(x) + 0.5f) * step_x;
        const float fx = ex - kShadowPadSideDip;
        auto& c = columns[static_cast<size_t>(x)];
        c.local_x = fx - hw;
        c.ambient = 0.5f * (std::erf(fx * inv_sig1) - std::erf((fx - w) * inv_sig1));
        c.contact = 0.5f * (std::erf(fx * inv_sig2) - std::erf((fx - w) * inv_sig2));
        c.fade = std::clamp(std::min(ex, ext_w - ex) / 4.0f, 0.0f, 1.0f);
        if (c.ambient == 1.0f && c.contact == 1.0f && c.fade == 1.0f && std::fabs(c.local_x) <= hw - kRad) {
            flat_left = std::min(flat_left, x);
            flat_right = x;
        }
    }
    px.assign(static_cast<size_t>(tw) * static_cast<size_t>(th), 0u);
    auto row = [&](int y) {
        auto* dst = px.data() + static_cast<size_t>(y) * tw;
        const float ey = (static_cast<float>(y) + 0.5f) * step_y;
        const float fy = ey - kShadowPadTopDip;
        const float local_y = fy - hh;
        const float ay1 = 0.5f * (std::erf((fy - kOffsetY) * inv_sig1) - std::erf((fy - h - kOffsetY) * inv_sig1));
        const float ay2 = 0.5f * (std::erf((fy - kOffsetY * 0.25f) * inv_sig2) -
                                   std::erf((fy - h - kOffsetY * 0.25f) * inv_sig2));
        const float fade_y = std::clamp(std::min(ey, ext_h - ey) / 4.0f, 0.0f, 1.0f);
        const auto texel = [&](int x) {
            const auto& c = columns[static_cast<size_t>(x)];
            const float sdf = RoundedRectSdf(c.local_x, local_y, hw, hh, kRad);
            if (sdf <= -0.5f * aa_span) return false;
            const float outside = std::clamp((sdf + 0.5f * aa_span) / aa_span, 0.0f, 1.0f);
            const float a = std::clamp((c.ambient * ay1 + 0.45f * c.contact * ay2) *
                                       c.fade * fade_y * outside, 0.0f, 1.0f);
            const float scaled = a * 255.0f;
            const int whole = static_cast<int>(scaled);
            dst[x] = static_cast<uint8_t>(whole + (scaled - static_cast<float>(whole) >= 0.5f));
            return true;
        };
        // Above and below the straight edge, distance is independent of x
        // wherever both Gaussian integrals and the fade are exactly one.
        if (flat_left < flat_right && std::fabs(local_y) >= hh - kRad) {
            for (int x = 0; x <= flat_left; ++x) texel(x);
            std::fill(dst + flat_left + 1, dst + flat_right + 1, dst[flat_left]);
            for (int x = flat_right + 1; x < tw; ++x) texel(x);
            return;
        }
        // The hollow interior is a single span as distance is monotone in |x|.
        int left = 0;
        while (left < tw && texel(left)) ++left;
        if (left >= tw) return;
        for (int right = tw - 1; right > left && texel(right); --right) {}
    };
    // Rows are independent: spread bands of rows over the system thread pool for large textures.
    const unsigned cores = std::max(1u, std::min(8u, std::thread::hardware_concurrency()));
    const int bands = (th >= 64 && cores > 1) ? static_cast<int>(cores) : 1;
    if (bands == 1) {
        for (int y = 0; y < th; ++y) row(y);
    } else {
        constexpr std::array<int, 8> ids{0, 1, 2, 3, 4, 5, 6, 7};
        std::for_each(std::execution::par, ids.begin(), ids.begin() + bands, [&](int b) {
            const int y0 = th * b / bands, y1 = th * (b + 1) / bands;
            for (int y = y0; y < y1; ++y) row(y);
        });
    }
    out_tw = tw;
    out_th = th;
    return true;
}

bool BuildAmbientShadowTexels(int w_dip, int h_dip, int radius_q, int blur_q, int offset_q,
                              int& out_tw, int& out_th, std::vector<uint32_t>& px) {
    std::vector<uint8_t> alpha;
    if (!BuildAmbientShadowAlpha(w_dip, h_dip, radius_q, blur_q, offset_q, out_tw, out_th, alpha)) return false;
    px.resize(alpha.size());
    std::transform(alpha.begin(), alpha.end(), px.begin(), [](uint32_t a) { return a << 24; });
    return true;
}

ID2D1Bitmap1* TileLiquidGlassRenderer::EnsureAmbientShadow(ID2D1DeviceContext* dc, int w_dip, int h_dip,
                                                          float radius_dip, float blur_dip, float offset_y_dip) {
    if (!dc || w_dip <= 0 || h_dip <= 0) return nullptr;
    const float clamped_r = std::min({std::max(0.0f, radius_dip),
                                      static_cast<float>(w_dip) * 0.5f,
                                      static_cast<float>(h_dip) * 0.5f});
    const int radius_q = static_cast<int>(std::lround(clamped_r * 2.0f));
    const int blur_q = static_cast<int>(std::lround(std::clamp(blur_dip, 4.0f, 30.0f) * 4.0f));
    const int offset_q = static_cast<int>(std::lround(std::clamp(offset_y_dip, 0.0f, 24.0f) * 4.0f));
    ++shadow_clock_;
    for (auto& e : shadow_cache_) {
        if (e.w == w_dip && e.h == h_dip && e.radius_q == radius_q &&
            e.blur_q == blur_q && e.offset_q == offset_q) {
            e.last_use = shadow_clock_;
            return e.bitmap.Get();
        }
    }

    // Separable erf Gaussian ambient + tight contact shadow with the rounded-rect interior baked
    // directly to alpha = 0 (eliminates per-frame D2D PushLayer + 3 COM geometries per card!).
    int tw = 0, th = 0;
    if (!BuildAmbientShadowAlpha(w_dip, h_dip, radius_q, blur_q, offset_q, tw, th, shadow_alpha_)) return nullptr;
    // Premultiplied black needs only alpha. Keep the BGRA path for devices
    // that cannot create a single-channel bitmap.
    auto bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;
    const auto size = D2D1::SizeU(static_cast<UINT32>(tw), static_cast<UINT32>(th));
    if (!shadow_brush_) dc->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::Black), &shadow_brush_);
    if (!shadow_brush_ || FAILED(dc->CreateBitmap(size, shadow_alpha_.data(), size.width, &bp, &bitmap)) || !bitmap) {
        bp.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
        std::vector<uint32_t> bgra(shadow_alpha_.size());
        std::transform(shadow_alpha_.begin(), shadow_alpha_.end(), bgra.begin(), [](uint32_t a) { return a << 24; });
        if (FAILED(dc->CreateBitmap(size, bgra.data(), size.width * 4u, &bp, &bitmap)) || !bitmap) return nullptr;
    }
    if (shadow_cache_.size() >= kShadowCacheMax) {
        auto oldest = std::min_element(shadow_cache_.begin(), shadow_cache_.end(),
                                       [](const ShadowEntry& l, const ShadowEntry& r) { return l.last_use < r.last_use; });
        shadow_cache_.erase(oldest);
    }
    shadow_cache_.push_back(ShadowEntry{w_dip, h_dip, radius_q, blur_q, offset_q, shadow_clock_, bitmap});
    return bitmap.Get();
}

void TileLiquidGlassRenderer::DrawHollowedAmbientShadow(ID2D1DeviceContext* dc,
                                                        const D2D1_RECT_F& rect_dip,
                                                        float radius_dip,
                                                        float opacity,
                                                        float blur_dip,
                                                        float offset_y_dip) {
    if (!dc || opacity <= 0.004f) return;
    const float w = rect_dip.right - rect_dip.left;
    const float h = rect_dip.bottom - rect_dip.top;
    if (w <= 4.0f || h <= 4.0f) return;
    ID2D1Bitmap1* shadow = EnsureAmbientShadow(dc, static_cast<int>(std::lround(w)), static_cast<int>(std::lround(h)),
                                                radius_dip, blur_dip, offset_y_dip);
    if (!shadow) return;

    const D2D1_RECT_F outer = D2D1::RectF(rect_dip.left - kShadowPadSideDip, rect_dip.top - kShadowPadTopDip,
                                          rect_dip.right + kShadowPadSideDip, rect_dip.bottom + kShadowPadBottomDip);
    const float alpha = std::clamp(opacity, 0.0f, 0.85f);
    if (shadow->GetPixelFormat().format == DXGI_FORMAT_A8_UNORM) {
        const auto aa = dc->GetAntialiasMode();
        dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        shadow_brush_->SetOpacity(alpha);
        dc->FillOpacityMask(shadow, shadow_brush_.Get(), &outer, nullptr);
        dc->SetAntialiasMode(aa);
    } else {
        dc->DrawBitmap(shadow, outer, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
}

bool TileLiquidGlassRenderer::DrawTile(ID2D1Factory1* factory,
                                       ID2D1DeviceContext* dc,
                                       ID2D1Bitmap1* source_bmp,
                                       uint32_t src_w, uint32_t src_h,
                                       uint32_t logical_w, uint32_t logical_h,
                                       float origin_px_x, float origin_px_y,
                                       float dip_scale,
                                       const D2D1_RECT_F& rect_dip,
                                       const TileGlassConfig& cfg,
                                       float overall_opacity,
                                       bool draw_rim,
                                       float light_norm_x,
                                       float light_norm_y,
                                       ID2D1Bitmap1* frost_bmp,
                                       uint32_t frost_w,
                                       uint32_t frost_h,
                                       std::span<const D2D1_RECT_F> clip_strips_px,
                                       bool opaque_copy) {
    if (!factory || !dc || !source_bmp || src_w == 0 || src_h == 0 || logical_w == 0 || logical_h == 0) {
        return false;
    }
    if (!std::isfinite(rect_dip.left) || !std::isfinite(rect_dip.top) ||
        !std::isfinite(rect_dip.right) || !std::isfinite(rect_dip.bottom) ||
        !std::isfinite(origin_px_x) || !std::isfinite(origin_px_y)) {
        return false;
    }
    const float w_dip = rect_dip.right - rect_dip.left;
    const float h_dip = rect_dip.bottom - rect_dip.top;
    if (w_dip < 4.0f || h_dip < 4.0f) return true;
    const float op = std::clamp(SafeFinite(overall_opacity, 0.0f), 0.0f, 1.0f);
    if (op <= 1e-4f) return true;

    EffectSlot* slot = AcquireSlot(factory, dc);
    if (!slot) return false;

    const float safe_scale = std::clamp(SafeFinite(dip_scale, 1.0f), 0.5f, 4.0f);
    const float rad_dip = std::clamp(SafeFinite(cfg.corner_radius_dip, 0.0f), 0.0f, std::min(w_dip, h_dip) * 0.5f);

    // 1. Hollowed ambient + contact drop shadow strictly outside rounded rect interior (in scene DIPs).
    const float sh_op = std::clamp(SafeFinite(cfg.shadow_opacity, 0.0f), 0.0f, 1.0f);
    if (cfg.enable_drop_shadow && sh_op > 0.004f) {
        DrawHollowedAmbientShadow(dc, rect_dip, rad_dip, sh_op * op,
                                  SafeFinite(cfg.shadow_blur_dip, 20.0f),
                                  SafeFinite(cfg.shadow_offset_y_dip, 14.0f));
    }

    // 2. Map card bounds through dc's active transform.
    D2D1_MATRIX_3X2_F prev_xf{};
    dc->GetTransform(&prev_xf);
    const D2D1_UNIT_MODE prev_unit = dc->GetUnitMode();
    float prev_dpi_x = 96.0f, prev_dpi_y = 96.0f;
    dc->GetDpi(&prev_dpi_x, &prev_dpi_y);

    const float raw_sx = std::hypot(prev_xf.m11, prev_xf.m12);
    const float raw_sy = std::hypot(prev_xf.m21, prev_xf.m22);
    const float sx = (raw_sx > 1e-4f) ? raw_sx : 1.0f;
    const float sy = (raw_sy > 1e-4f) ? raw_sy : 1.0f;

    const float cx_dip = (rect_dip.left + rect_dip.right) * 0.5f;
    const float cy_dip = (rect_dip.top + rect_dip.bottom) * 0.5f;
    const float dst_cx_dip = cx_dip * prev_xf.m11 + cy_dip * prev_xf.m21 + prev_xf.dx;
    const float dst_cy_dip = cx_dip * prev_xf.m12 + cy_dip * prev_xf.m22 + prev_xf.dy;

    const float atlas_shift_x = (dst_cx_dip - cx_dip) * safe_scale;
    const float atlas_shift_y = (dst_cy_dip - cy_dip) * safe_scale;

    const float cx_px = dst_cx_dip * safe_scale;
    const float cy_px = dst_cy_dip * safe_scale;
    const float half_w_px = std::max(1.0f, (w_dip * sx * safe_scale) * 0.5f);
    const float half_h_px = std::max(1.0f, (h_dip * sy * safe_scale) * 0.5f);
    const float left_px = cx_px - half_w_px;
    const float top_px = cy_px - half_h_px;
    const float right_px = cx_px + half_w_px;
    const float bottom_px = cy_px + half_h_px;
    const float w_f = std::max(2.0f, right_px - left_px);
    const float h_f = std::max(2.0f, bottom_px - top_px);
    const float rad_px = std::clamp(rad_dip * std::min(sx, sy) * safe_scale, 0.0f, std::min(half_w_px, half_h_px));

    // 3. Optical parameters aligned 1:1 to reference Tahoe Liquid Glass (with full finite/bound guards).
    const float H = std::min(w_f, h_f);
    const float k = std::clamp(SafeFinite(cfg.refraction_strength, 0.0f), 0.0f, 1.0f);
    const float bezel_min_px = std::clamp(SafeFinite(cfg.bezel_min_dip, 0.0f) * safe_scale, 0.0f, H * 0.5f);
    const float bezel_max_px = std::clamp(SafeFinite(cfg.bezel_max_dip, 0.0f) * safe_scale, bezel_min_px, H * 0.5f);
    const float bezel = std::clamp(H * std::clamp(SafeFinite(cfg.bezel_ratio, 0.25f), 0.0f, 0.5f),
                                   bezel_min_px, bezel_max_px);
    const float spread = (cfg.enable_chromatic_aberration && SafeFinite(cfg.chromatic_spread, 0.0f) > 0.001f)
        ? std::clamp(SafeFinite(cfg.chromatic_spread, 0.0f), 0.0f, 0.5f) : 0.0f;
    const float raw_dmax = (k <= 1e-5f) ? 0.0f
        : std::min(H * 0.8f, std::max(0.0f, SafeFinite(cfg.max_displacement_dip, 0.0f)) * safe_scale) * (0.4f + k);
    const float dmax = std::min(raw_dmax, static_cast<float>(kGlassMaxInputHalo - 8) / (1.0f + spread));
    const float frost_amt = std::clamp(SafeFinite(cfg.frost_amount, 0.0f), 0.0f, 1.0f);
    const float min_blur = std::max(0.0f, SafeFinite(cfg.min_blur_dip, 0.0f));
    const float sigma = cfg.sharp_sampling ? 0.0f : std::max(0.6f + 11.0f * frost_amt, min_blur) * safe_scale;
    const float frost_mix = std::clamp((sigma - 2.6f * safe_scale) / (7.5f * safe_scale), 0.0f, 1.0f);

    const bool has_frost = (frost_bmp != nullptr && frost_w > 0 && frost_h > 0 && frost_mix > 0.002f);
    ID2D1Bitmap1* eff_frost = has_frost ? frost_bmp : source_bmp;
    const uint32_t eff_fw = has_frost ? frost_w : src_w;
    const uint32_t eff_fh = has_frost ? frost_h : src_h;

    const auto m_sharp = ComputeGlassSourceMatrix(
        src_w, src_h, logical_w, logical_h, origin_px_x, origin_px_y, atlas_shift_x, atlas_shift_y);

    slot->tile_glass->SetInput(0, source_bmp);
    slot->tile_glass->SetInput(1, eff_frost);

    const float rim_int = std::max(0.0f, SafeFinite(cfg.rim_intensity, 0.0f));
    const float white_veil = std::clamp(SafeFinite(cfg.white_veil_alpha, 0.0f), 0.0f, 0.5f);
    const float veil_eff = white_veil * std::min(1.0f, 2.0f * std::max(0.15f, frost_amt));
    const float lx = SafeFinite(light_norm_x, -1.0f);
    const float ly = SafeFinite(light_norm_y, -1.0f);
    float key_dx = -0.70710678f, key_dy = -0.70710678f, spec_mul = 0.70f;
    if (lx >= 0.0f && ly >= 0.0f) {
        const float vx = (lx - 0.5f) * w_f;
        const float vy = (ly - 0.5f) * h_f;
        const float vlen = std::hypot(vx, vy);
        if (vlen > 0.5f) {
            key_dx = vx / vlen;
            key_dy = vy / vlen;
        }
        spec_mul = 1.0f;
    }
    const float rim_stroke = (draw_rim && rim_int > 0.001f) ? (rim_int * op) : 0.0f;
    const bool clear_style = (frost_amt < 0.30f);
    const float span = std::min(w_f, h_f) * 0.50f + std::max(w_f, h_f) * 0.18f;
    const float t_edge = std::min(half_w_px / std::max(std::fabs(key_dx), 1e-4f),
                                  half_h_px / std::max(std::fabs(key_dy), 1e-4f));
    const float rim_band = std::clamp(H * 0.08f, 2.5f * safe_scale, 7.0f * safe_scale);

    TileGlassEffectPayload payload{};
    auto& c = payload.constants;
    c.rect_x = left_px;
    c.rect_y = top_px;
    c.rect_w = w_f;
    c.rect_h = h_f;
    c.radius_px = rad_px;
    c.bezel_px = bezel;
    c.ior = std::max(1.01f, SafeFinite(cfg.index_of_refraction, 1.50f));
    c.bezel_slope = std::max(0.1f, SafeFinite(cfg.bezel_slope, 2.50f));
    c.dmax_px = dmax;
    c.inv_snell_max = 1.0f / ComputeSnellPeakValue(c.ior, c.bezel_slope);
    c.chromatic_spread = spread;
    c.dpi_scale = safe_scale;
    c.sigma_px = sigma;
    c.frost_mix = frost_mix;
    c.vibrancy = std::clamp(SafeFinite(cfg.vibrancy, 1.0f), 0.0f, 3.0f);
    c.overall_opacity = op;
    c.tint_r = std::clamp(SafeFinite(cfg.tint.r, 0.0f), 0.0f, 1.0f);
    c.tint_g = std::clamp(SafeFinite(cfg.tint.g, 0.0f), 0.0f, 1.0f);
    c.tint_b = std::clamp(SafeFinite(cfg.tint.b, 0.0f), 0.0f, 1.0f);
    c.tint_a = std::clamp(SafeFinite(cfg.tint.a, 0.0f), 0.0f, 1.0f);
    c.veil_eff = veil_eff;
    c.dither_alpha = std::clamp(SafeFinite(cfg.dither_noise_alpha, 0.0f), 0.0f, 0.25f);
    const bool has_rot = (std::fabs(prev_xf.m12) > 1e-5f || std::fabs(prev_xf.m21) > 1e-5f);
    c.rim_gain = (cfg.enable_surface_rim && draw_rim && rim_int > 0.001f)
        ? ((cfg.dark_appearance ? 0.88f : 0.95f) * rim_int) : 0.0f;
    c.has_frost_tex = (has_frost ? 1.0f : 0.0f) + (has_rot ? 0.0f : 2.0f);

    c.bounds_min_x = m_sharp.dx;
    c.bounds_min_y = m_sharp.dy;
    c.bounds_max_x = m_sharp.dx + static_cast<float>(logical_w);
    c.bounds_max_y = m_sharp.dy + static_cast<float>(logical_h);

    c.sharp_scale_x = static_cast<float>(src_w) / static_cast<float>(logical_w);
    c.sharp_scale_y = static_cast<float>(src_h) / static_cast<float>(logical_h);
    c.frost_scale_x = static_cast<float>(eff_fw) / static_cast<float>(logical_w);
    c.frost_scale_y = static_cast<float>(eff_fh) / static_cast<float>(logical_h);
    c.sharp_max_x = std::max(0.5f, static_cast<float>(src_w) - 0.5f);
    c.sharp_max_y = std::max(0.5f, static_cast<float>(src_h) - 0.5f);
    c.frost_max_x = std::max(0.5f, static_cast<float>(eff_fw) - 0.5f);
    c.frost_max_y = std::max(0.5f, static_cast<float>(eff_fh) - 0.5f);

    c.key_dir_x = key_dx;
    c.key_dir_y = key_dy;
    c.rim_band_px = rim_band;
    c.rim_stroke_strength = rim_stroke;
    c.key_pt_x = cx_px + key_dx * t_edge;
    c.key_pt_y = cy_px + key_dy * t_edge;
    c.fill_pt_x = cx_px - key_dx * t_edge;
    c.fill_pt_y = cy_px - key_dy * t_edge;
    c.inv_span_diag = 1.0f / std::max(1.0f, span * 0.70710678f);
    c.dark_outer_a = clear_style ? 0.0f : ((cfg.dark_appearance ? 0.30f : 0.10f) * rim_stroke);
    c.corner_gain_mul = (cfg.dark_appearance ? 0.75f : 0.95f) * rim_stroke * spec_mul;
    c.amb_a = (clear_style ? (cfg.dark_appearance ? 0.24f : 0.42f)
                           : (cfg.dark_appearance ? 0.16f : 0.22f)) * rim_stroke;

    payload.output_rect_px = {
        static_cast<int32_t>(std::floor(left_px)) - 1,
        static_cast<int32_t>(std::floor(top_px)) - 1,
        static_cast<int32_t>(std::ceil(right_px)) + 1,
        static_cast<int32_t>(std::ceil(bottom_px)) + 1,
    };
    payload.input_bounds_px = {
        static_cast<int32_t>(std::floor(c.bounds_min_x)),
        static_cast<int32_t>(std::floor(c.bounds_min_y)),
        static_cast<int32_t>(std::ceil(c.bounds_max_x)),
        static_cast<int32_t>(std::ceil(c.bounds_max_y)),
    };
    payload.sharp_w = static_cast<int32_t>(src_w);
    payload.sharp_h = static_cast<int32_t>(src_h);
    payload.frost_w = static_cast<int32_t>(eff_fw);
    payload.frost_h = static_cast<int32_t>(eff_fh);
    payload.sample_pad_px = std::clamp(
        static_cast<int32_t>(std::ceil(dmax * (1.0f + spread) + std::min(sigma, 4.0f) * 2.0f + 4.0f)),
        4, kGlassMaxInputHalo);
    payload.pin_full_input = clip_strips_px.empty() ? 0 : 1;

    const auto requested = BoundedGlassInputRect(payload.output_rect_px, payload.input_bounds_px,
                                                 payload.sample_pad_px + 2);
    if (!GlassInputWithinBudget(requested)) {
        return false;
    }

    if (FAILED(slot->tile_glass->SetValue(0u, reinterpret_cast<const BYTE*>(&payload), sizeof(payload)))) {
        return false;
    }

    // 4. Single-pass GPU pixel shader draw in target physical pixel space.
    D2D1_MATRIX_3X2_F draw_xf = D2D1::Matrix3x2F::Identity();
    if (has_rot) {
        const float cos_a = prev_xf.m11 / sx;
        const float sin_a = prev_xf.m12 / sx;
        draw_xf._11 = cos_a;
        draw_xf._12 = sin_a;
        draw_xf._21 = -sin_a;
        draw_xf._22 = cos_a;
        draw_xf._31 = cx_px - (cx_px * cos_a - cy_px * sin_a);
        draw_xf._32 = cy_px - (cx_px * sin_a + cy_px * cos_a);
    }
    dc->SetDpi(96.0f, 96.0f);
    dc->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    dc->SetTransform(draw_xf);
    const D2D1_COMPOSITE_MODE comp = (opaque_copy && !has_rot && op >= 0.999f && !(cfg.enable_drop_shadow && sh_op > 0.004f))
        ? D2D1_COMPOSITE_MODE_SOURCE_COPY : D2D1_COMPOSITE_MODE_SOURCE_OVER;
    if (clip_strips_px.empty()) {
        dc->DrawImage(slot->tile_glass.Get(), D2D1_INTERPOLATION_MODE_LINEAR, comp);
    } else {
        for (const auto& strip : clip_strips_px) {
            if (strip.right <= strip.left || strip.bottom <= strip.top) continue;
            dc->PushAxisAlignedClip(strip, D2D1_ANTIALIAS_MODE_ALIASED);
            dc->DrawImage(slot->tile_glass.Get(), D2D1_INTERPOLATION_MODE_LINEAR, comp);
            dc->PopAxisAlignedClip();
        }
    }
    dc->SetTransform(prev_xf);
    dc->SetUnitMode(prev_unit);
    dc->SetDpi(prev_dpi_x, prev_dpi_y);

    return true;
}

} // namespace pulse::desktop::render
