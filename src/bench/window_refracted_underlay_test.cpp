#include "../ui/window_glass_surface.h"
#include "../ui/window_underlay_source.h"
#define PULSE_WINDOW_GLASS 1
#include "../ui/window_glass_preview_thumbs.h"
#include "../ui/layer_alphas.h"
#include "../ui/main_live_glass.h"
#include <d3d11.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <tuple>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

int g_failures = 0;

void Check(bool ok, const char* name) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++g_failures;
}

uint32_t PackBgra(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
    return uint32_t(b) | (uint32_t(g) << 8) | (uint32_t(r) << 16) | (uint32_t(a) << 24);
}

} // namespace

int main() {
    ComPtr<ID3D11Device> gpu;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                 nullptr, 0, D3D11_SDK_VERSION, &gpu, nullptr, nullptr))) {
        std::printf("[FAIL] D3D11CreateDevice(WARP)\n");
        return 2;
    }
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<ID2D1Factory1> factory;
    ComPtr<ID2D1Device> device;
    ComPtr<ID2D1DeviceContext> dc;
    if (FAILED(gpu.As(&dxgi)) ||
        FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf())) ||
        FAILED(factory->CreateDevice(dxgi.Get(), &device)) ||
        FAILED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc))) {
        std::printf("[FAIL] D2D device setup\n");
        return 3;
    }

    // 1. Layer alphas: ClearGlassFrameLayers suppresses full-window title/sheet washes
    //    and keeps nested sub-card glaze genuinely airy & translucent.
    for (bool dark : {false, true}) {
        for (int frame : {0, 10, 100}) {
            const auto old = pulse::ui::ComputeLayerAlphas(false, true, true, dark, 60, 14, frame);
            const auto clear = pulse::ui::ClearGlassFrameLayers(old);
            if (clear.title != 0.0f || clear.sheet != 0.0f || clear.pane != -1.0f ||
                clear.card < 0.06f || clear.card > 0.20f) {
                std::printf("[FAIL] ClearGlassFrameLayers dark=%d frame=%d -> title=%.3f sheet=%.3f card=%.3f pane=%.3f\n",
                            dark, frame, clear.title, clear.sheet, clear.card, clear.pane);
                ++g_failures;
            }
        }
    }
    Check(g_failures == 0, "ClearGlassFrameLayers keeps glass ultra-clear and clears flat washes");

    // 1b. Verify default preset (preset == 5) optical tier parameters vs Frosted (preset == 3)
    //     and WUC HostBackdrop fallback options.
    {
        pulse::ui::WindowGlassSettings s_clear{};
        s_clear.Normalize();
        pulse::ui::WindowGlassSettings s_bal{};
        s_bal.ApplyPreset(1);
        pulse::ui::WindowGlassSettings s_frost{};
        s_frost.ApplyPreset(3);

        const auto cfg_clear = pulse::ui::WindowTileGlassConfig(s_clear, 1.0f, false);
        const auto cfg_bal = pulse::ui::WindowTileGlassConfig(s_bal, 1.0f, false);
        const auto cfg_frost = pulse::ui::WindowTileGlassConfig(s_frost, 1.0f, false);
        const auto shell_clear = pulse::ui::WindowGlassShellVeilRange(s_clear);
        const auto shell_frost = pulse::ui::WindowGlassShellVeilRange(s_frost);
        const auto l2_clear = pulse::ui::WindowGlassL2PaneVeilRange(s_clear);
        const auto l2_frost = pulse::ui::WindowGlassL2PaneVeilRange(s_frost);
        const auto wuc_clear = pulse::ui::LiveGlassOptions(s_clear, 1.0f);
        const auto wuc_frost = pulse::ui::LiveGlassOptions(s_frost, 1.0f);

        std::printf("clear preset5 optics: min_blur=%.2f frost_amt=%.2f rim=%.2f bezel=%.1f dmax=%.1f spread=%.3f vib=%.2f\n",
                    cfg_clear.min_blur_dip, cfg_clear.frost_amount, cfg_clear.rim_intensity,
                    cfg_clear.bezel_max_dip, cfg_clear.max_displacement_dip, cfg_clear.chromatic_spread,
                    cfg_clear.vibrancy);
        std::printf("veil ladder: shell(clear=%.2f..%.2f frost=%.2f..%.2f) l2(clear=%.2f..%.2f+%.1f frost=%.2f..%.2f+%.1f)\n",
                    shell_clear.min_veil, shell_clear.max_veil, shell_frost.min_veil, shell_frost.max_veil,
                    l2_clear.min_veil, l2_clear.max_veil, l2_clear.extra_blur_dip,
                    l2_frost.min_veil, l2_frost.max_veil, l2_frost.extra_blur_dip);
        std::printf("WUC fallback: clear(frost=%.1f sat=%.2f tint=%.2f) frost3(frost=%.1f tint=%.2f)\n",
                    wuc_clear.frost_px, wuc_clear.saturation, wuc_clear.tint_opacity,
                    wuc_frost.frost_px, wuc_frost.tint_opacity);

        // A preset is the desktop organizer's glass: the same optics its widgets and Dock draw.
        const auto desktop_optics = [](const pulse::ui::WindowGlassSettings& ws, bool dark) {
            auto n = ws; n.Normalize();
            pulse::desktop::model::BeautifySettings b{};
            pulse::desktop::model::ApplyGlassPreset(static_cast<uint8_t>(n.preset), b);
            b.dark_mode = dark;
            b.card_opacity_percent = static_cast<uint8_t>(std::clamp(n.opacity, 0, 100));
            return pulse::desktop::render::MakeTileGlassConfig(b, 10.0f);
        };
        const auto same_optics = [](const auto& a, const auto& b) {
            return a.frost_amount == b.frost_amount && a.min_blur_dip == b.min_blur_dip &&
                   a.vibrancy == b.vibrancy && a.refraction_strength == b.refraction_strength &&
                   a.chromatic_spread == b.chromatic_spread && a.bezel_max_dip == b.bezel_max_dip &&
                   a.max_displacement_dip == b.max_displacement_dip && a.rim_intensity == b.rim_intensity &&
                   a.white_veil_alpha == b.white_veil_alpha && a.index_of_refraction == b.index_of_refraction;
        };
        const auto desk_clear = desktop_optics(s_clear, false);
        Check(same_optics(cfg_clear, desk_clear) && same_optics(cfg_bal, desktop_optics(s_bal, false)) &&
              same_optics(cfg_frost, desktop_optics(s_frost, false)) &&
              same_optics(pulse::ui::WindowTileGlassConfig(s_clear, 1.0f, true), desktop_optics(s_clear, true)),
              "Window presets use the desktop organizer's optics unchanged (clear, balanced, frosted; light and dark)");
        Check(cfg_clear.min_blur_dip <= 0.01f && cfg_clear.frost_amount <= 0.10f,
              "Default preset 5 is clear: no minimum blur, the desktop's light Tahoe frost");
        Check(shell_clear.min_veil >= 0.06f && shell_clear.min_veil <= 0.10f &&
              shell_clear.max_veil >= 0.22f && shell_clear.max_veil <= 0.28f &&
              l2_clear.min_veil >= 0.14f && l2_clear.min_veil <= 0.20f &&
              l2_clear.max_veil <= 0.44f &&
              l2_clear.extra_blur_dip <= 0.01f,
              "Default preset 5 shell & L2 pane use low-veil bounds and no extra pane frost");
        Check(cfg_clear.frost_amount < cfg_bal.frost_amount && cfg_bal.frost_amount < cfg_frost.frost_amount &&
              cfg_clear.min_blur_dip <= cfg_bal.min_blur_dip && cfg_bal.min_blur_dip < cfg_frost.min_blur_dip &&
              l2_clear.min_veil < l2_frost.min_veil && shell_clear.min_veil < shell_frost.min_veil,
              "Preset ladder (Clear < Balanced < Frosted) preserves meaningful frost & veil progression");
        Check(wuc_clear.frost_px <= 0.01f &&
              wuc_clear.saturation >= 1.75f &&
              wuc_clear.tint_opacity >= 0.08f && wuc_clear.tint_opacity <= 0.14f &&
              wuc_clear.edge_px >= 10.0f && wuc_clear.displacement_px >= 3.0f &&
              wuc_frost.frost_px >= 8.0f,
              "WUC HostBackdrop Clear preset uses true clear_center (frost_px=0, avoiding DWM pre-blur) and deepens on Frosted");

        // Regression: Clear (5) & Prism (2) L2 panels keep desktop organizer frost_amount (no +0.05 bump),
        // zero extra blur, and at opacity=100 in Light mode match desktop organizer (~0.24) instead of 0.52..0.80 milk.
        pulse::ui::WindowGlassSettings s_prism{};
        s_prism.ApplyPreset(2);
        const auto l2_prism = pulse::ui::WindowGlassL2PaneVeilRange(s_prism);
        pulse::ui::WindowGlassLumaGrid g_op100;
        auto s_clear_op100 = s_clear;
        s_clear_op100.opacity = 100;
        g_op100.BeginFrame(1000, s_clear_op100, false);
        g_op100.UpdateGridUniform(D2D1::ColorF(0.92f, 0.94f, 0.97f, 1.0f));
        const auto shell_op100 = g_op100.SampleZone({0, 0, 256, 160}, {256, 160}, false, pulse::ui::GlassZoneId::Shell);
        const auto l2_op100 = g_op100.SampleZone({92, 28, 248, 148}, {256, 160}, false, pulse::ui::GlassZoneId::FilePane);
        const auto l2_spec = pulse::ui::MakeL2FrostedPanePanelPx({92, 28, 248, 148}, 1.0f, pulse::ui::GlassZoneId::FilePane, 12.0f);
        const auto l2_clear_cfg = pulse::ui::WindowTileGlassPanelConfig(s_clear, l2_op100, l2_spec);
        const auto l2_prism_cfg = pulse::ui::WindowTileGlassPanelConfig(s_prism, l2_op100, l2_spec);
        std::printf("Clear op=100 light veil: shell=%.2f l2=%.2f | L2 frost_amt: clear=%.2f prism=%.2f\n",
                    shell_op100.recommended_veil_alpha, l2_op100.recommended_veil_alpha,
                    l2_clear_cfg.frost_amount, l2_prism_cfg.frost_amount);
        Check(l2_prism.extra_blur_dip <= 0.01f &&
              l2_clear_cfg.frost_amount == desk_clear.frost_amount &&
              l2_prism_cfg.frost_amount == desktop_optics(s_prism, false).frost_amount &&
              l2_clear_cfg.bezel_max_dip >= 8.0f && l2_clear_cfg.refraction_strength >= 0.35f &&
              shell_op100.recommended_veil_alpha <= 0.15f &&
              l2_op100.recommended_veil_alpha <= 0.26f,
              "Clear/Prism L2 panels preserve desktop frost_amount, add perimeter refraction, and stay clear at opacity=100");
    }

    // 2. Subtle optical crystal softening across L0 shell + L1 floating card + L2 crystal pane
    //    (real blur > 0 without heavy opaque fog, and dramatically clearer than Frosted preset 3).
    constexpr UINT w = 256, h = 160;
    std::vector<uint32_t> pattern(w * h);
    for (UINT y = 0; y < h; ++y) {
        for (UINT x = 0; x < w; ++x) {
            // 1px alternating high-frequency stripes across most of the image (delta = 176)
            pattern[y * w + x] = (x % 2) ? PackBgra(216, 216, 216) : PackBgra(40, 40, 40);
        }
    }
    // Sharp vertical black -> white step edge across middle band (y = 52..108)
    for (UINT y = 52; y < 108; ++y) {
        for (UINT x = 0; x < w; ++x) {
            pattern[y * w + x] = (x < 128) ? PackBgra(12, 14, 18) : PackBgra(245, 245, 248);
        }
    }

    auto props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1Bitmap1> source, target, staging;
    if (FAILED(dc->CreateBitmap({w, h}, pattern.data(), 4 * w, props, &source))) return 4;
    props.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET;
    if (FAILED(dc->CreateBitmap({w, h}, nullptr, 0, props, &target))) return 5;
    props.bitmapOptions = D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
    if (FAILED(dc->CreateBitmap({w, h}, nullptr, 0, props, &staging))) return 6;

    pulse::ui::WindowRefractedUnderlay underlay;
    pulse::ui::WindowGlassLumaGrid luma_grid;
    pulse::ui::WindowGlassSettings settings;
    settings.pointer = false; // default preset=5, opacity=60, frost=4

    const D2D1_RECT_F win_px = D2D1::RectF(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h));
    // Auto-resolved L1 + L2 panels (omitting min/max veil & extra blur so they follow active preset!)
    const std::array<pulse::ui::GlassPanelSpec, 2> panels_with_l1 = {
        pulse::ui::MakeL1FloatingGlassPanelPx(
            D2D1::RectF(8.0f, 28.0f, 84.0f, 148.0f), 1.0f,
            pulse::ui::GlassZoneId::DetailsPanel, 12.0f),
        pulse::ui::MakeL2FrostedPanePanelPx(
            D2D1::RectF(92.0f, 28.0f, 248.0f, 148.0f), 1.0f,
            pulse::ui::GlassZoneId::FilePane, 10.0f),
    };
    // Main card-less sidebar layout: ONLY L2 FilePane in panels; sidebar sits directly on L0 shell!
    const std::array<pulse::ui::GlassPanelSpec, 1> panels_cardless_sidebar = {
        pulse::ui::MakeL2FrostedPanePanelPx(
            D2D1::RectF(92.0f, 28.0f, 248.0f, 148.0f), 1.0f,
            pulse::ui::GlassZoneId::FilePane, 10.0f),
    };

    const RECT src_screen{100, 50, 100 + static_cast<LONG>(w), 50 + static_cast<LONG>(h)};
    const POINT origin{100, 50};

    auto render_and_read = [&](ID2D1Bitmap1* src_bmp, const pulse::ui::WindowGlassSettings& s,
                               std::span<const pulse::ui::GlassPanelSpec> panels,
                               float scale, bool dark, std::vector<uint8_t>& out_bgra,
                               UINT& out_pitch) -> bool {
        luma_grid.BeginFrame(1000, s, false);
        dc->SetTarget(target.Get());
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0, 0.0f));
        const bool ok = underlay.DrawLayers(
            dc.Get(), src_bmp, src_screen, origin, win_px, panels, scale, dark, s, &luma_grid);
        const HRESULT hr = dc->EndDraw();
        dc->SetTarget(nullptr);
        if (!ok || FAILED(hr) || FAILED(staging->CopyFromBitmap(nullptr, target.Get(), nullptr))) {
            return false;
        }
        D2D1_MAPPED_RECT map{};
        if (FAILED(staging->Map(D2D1_MAP_OPTIONS_READ, &map))) return false;
        out_pitch = map.pitch;
        out_bgra.assign(map.bits, map.bits + static_cast<size_t>(map.pitch) * h);
        staging->Unmap();
        return true;
    };

    std::vector<uint8_t> frame_default, frame_frosted;
    UINT pitch = 0;
    Check(render_and_read(source.Get(), settings, panels_with_l1, 1.0f, false, frame_default, pitch),
          "DrawLayers renders default Ultra-Clear preset 5 with frost_bmp");

    auto luma_at = [&](const std::vector<uint8_t>& buf, UINT x, UINT y) -> float {
        const uint8_t* p = buf.data() + static_cast<size_t>(y) * pitch + x * 4u;
        return 0.2126f * p[2] + 0.7152f * p[1] + 0.0722f * p[0];
    };

    // Check L0 shell top bar (y = 14) softens 1px 176-delta stripes optically (>70% attenuation)
    // without crushing into heavy fog.
    float max_l0_stripe_delta = 0.0f;
    for (UINT x = 32; x < 224; ++x) {
        max_l0_stripe_delta = std::max(max_l0_stripe_delta,
                                       std::fabs(luma_at(frame_default, x + 1, 14) - luma_at(frame_default, x, 14)));
    }
    // Check L2 crystal file pane further softens 1px stripes at y = 38.
    float max_l2_stripe_delta = 0.0f;
    for (UINT x = 110; x < 230; ++x) {
        max_l2_stripe_delta = std::max(max_l2_stripe_delta,
                                       std::fabs(luma_at(frame_default, x + 1, 38) - luma_at(frame_default, x, 38)));
    }
    // Measure optical step ramp width & transparency contrast span across x = 102..154 at y = 80 (inside L2 pane).
    const float left_val = luma_at(frame_default, 102, 80);
    const float right_val = luma_at(frame_default, 154, 80);
    const float clear_step_span = right_val - left_val;
    int ramp_width = 0;
    for (UINT x = 102; x <= 154; ++x) {
        const float v = luma_at(frame_default, x, 80);
        if (v > left_val + clear_step_span * 0.12f && v < right_val - clear_step_span * 0.12f) ++ramp_width;
    }

    // Compare against Frosted Velvet preset 3 on identical backdrop: Clear must be noticeably
    // clearer/more transparent (larger transmitted step_span) while Frosted applies deeper blur/veil.
    pulse::ui::WindowGlassSettings s_frosted = settings;
    s_frosted.ApplyPreset(3);
    s_frosted.pointer = false;
    luma_grid.Reset();
    Check(render_and_read(source.Get(), s_frosted, panels_with_l1, 1.0f, false, frame_frosted, pitch),
          "DrawLayers renders Frosted Velvet preset 3");
    const float frost_step_span = luma_at(frame_frosted, 154, 80) - luma_at(frame_frosted, 102, 80);
    float frost_l0_stripe_delta = 0.0f;
    for (UINT x = 32; x < 224; ++x) {
        frost_l0_stripe_delta = std::max(frost_l0_stripe_delta,
                                         std::fabs(luma_at(frame_frosted, x + 1, 14) - luma_at(frame_frosted, x, 14)));
    }

    std::printf("clear optics: L0_stripe=%.1f L2_stripe=%.1f clear_span=%.1f ramp=%dpx | frosted: L0_stripe=%.1f frost_span=%.1f\n",
                max_l0_stripe_delta, max_l2_stripe_delta, clear_step_span, ramp_width,
                frost_l0_stripe_delta, frost_step_span);
    // Clear is the desktop organizer's clear glass: what is behind the window stays visible.
    Check(max_l0_stripe_delta > 60.0f, "L0 clear shell lets background detail through, as the desktop's clear glass does");
    Check(max_l2_stripe_delta > 60.0f, "L2 clear file pane adds no frost of its own over the background");
    Check(clear_step_span > 80.0f && ramp_width >= 4, "L2 clear file pane preserves high clarity with smooth optical edge");
    Check(clear_step_span > frost_step_span + 20.0f && frost_l0_stripe_delta < max_l0_stripe_delta,
          "Default Clear preset 5 is visibly clearer than Frosted Velvet preset 3");

    // 3. Gleaming Fresnel specular rim along L1 floating card AND L2 file pane top-left key edge.
    const float l1_rim = std::max(luma_at(frame_default, 20, 28), luma_at(frame_default, 20, 29));
    const float l1_interior = luma_at(frame_default, 20, 40);
    const float l2_rim = std::max(luma_at(frame_default, 112, 28), luma_at(frame_default, 112, 29));
    const float l2_interior = luma_at(frame_default, 112, 40);
    std::printf("Fresnel rim: L1(border=%.1f interior=%.1f delta=%.1f) L2(border=%.1f interior=%.1f delta=%.1f)\n",
                l1_rim, l1_interior, l1_rim - l1_interior,
                l2_rim, l2_interior, l2_rim - l2_interior);
    Check(l1_rim > l1_interior + 20.0f, "L1 floating glass card renders gleaming crystal Fresnel specular rim");
    Check(l2_rim > l2_interior + 12.0f, "L2 crystal file pane renders crisp luminous Fresnel edge highlight");

    // 4. Convex Snell bezel refraction check on default preset 5 outer L0 shell AND Prism L1 card.
    std::vector<uint32_t> refract_src(w * h);
    for (UINT y = 0; y < h; ++y) {
        for (UINT x = 0; x < w; ++x) {
            refract_src[y * w + x] = (x >= 22 && x < 44) ? PackBgra(250, 40, 30) : PackBgra(16, 36, 92);
        }
    }
    props.bitmapOptions = D2D1_BITMAP_OPTIONS_NONE;
    ComPtr<ID2D1Bitmap1> refract_bmp;
    if (FAILED(dc->CreateBitmap({w, h}, refract_src.data(), 4 * w, props, &refract_bmp))) return 7;
    luma_grid.Reset();
    std::vector<uint8_t> frame_clear_refract;
    Check(render_and_read(refract_bmp.Get(), settings, panels_cardless_sidebar, 1.0f, true, frame_clear_refract, pitch),
          "DrawLayers renders default preset 5 outer bezel Snell refraction");
    // Left outer L0 bezel (x = 1..18, strictly inside the pure-blue source region x < 22)
    // bends rays inward (+x) into the red band at x = 22..44 along the curved superellipse profile.
    UINT l0_peak_x = 1;
    uint8_t l0_peak_r = 0;
    for (UINT x = 1; x <= 18; ++x) {
        const uint8_t r = frame_clear_refract[static_cast<size_t>(80) * pitch + x * 4u + 2u];
        if (r > l0_peak_r) {
            l0_peak_r = r;
            l0_peak_x = x;
        }
    }
    const uint8_t* l0_bezel_px = frame_clear_refract.data() + static_cast<size_t>(80) * pitch + l0_peak_x * 4u;
    const uint8_t* l0_flat_px = frame_clear_refract.data() + static_cast<size_t>(80) * pitch + 68u * 4u;
    std::printf("L0 Clear bezel refraction (peak x=%u): bezel_rgb=(%u,%u,%u) flat_blue_rgb=(%u,%u,%u)\n",
                l0_peak_x, l0_bezel_px[2], l0_bezel_px[1], l0_bezel_px[0],
                l0_flat_px[2], l0_flat_px[1], l0_flat_px[0]);
    Check(l0_bezel_px[2] > l0_flat_px[2] + 40, "Default preset 5 L0 outer convex bezel strongly refracts interior red band");

    pulse::ui::WindowGlassSettings prism = settings;
    prism.ApplyPreset(2); // Prism preset: strong bezel Snell refraction
    prism.pointer = false;
    luma_grid.Reset();
    std::vector<uint8_t> frame_prism;
    Check(render_and_read(refract_bmp.Get(), prism, panels_with_l1, 1.0f, true, frame_prism, pitch),
          "DrawLayers renders Prism preset");
    UINT l1_peak_x = 9;
    uint8_t l1_peak_r = 0;
    for (UINT x = 9; x <= 20; ++x) {
        const uint8_t r = frame_prism[static_cast<size_t>(80) * pitch + x * 4u + 2u];
        if (r > l1_peak_r) {
            l1_peak_r = r;
            l1_peak_x = x;
        }
    }
    const uint8_t* bezel_px = frame_prism.data() + static_cast<size_t>(80) * pitch + l1_peak_x * 4u;
    const uint8_t* flat_blue_px = frame_prism.data() + static_cast<size_t>(80) * pitch + 68u * 4u;
    std::printf("L1 Prism bezel refraction (peak x=%u): bezel_rgb=(%u,%u,%u) flat_blue_rgb=(%u,%u,%u)\n",
                l1_peak_x, bezel_px[2], bezel_px[1], bezel_px[0],
                flat_blue_px[2], flat_blue_px[1], flat_blue_px[0]);
    Check(bezel_px[2] > flat_blue_px[2] + 40, "L1 convex bezel refracts interior red band into curved left rim");

    // 5. User opacity slider (0 vs 60 vs 100) & high-DPI scale (1.5x) produce distinct, valid output.
    std::vector<uint32_t> mid_src(w * h, PackBgra(80, 120, 175));
    ComPtr<ID2D1Bitmap1> mid_bmp;
    if (FAILED(dc->CreateBitmap({w, h}, mid_src.data(), 4 * w, props, &mid_bmp))) return 7;
    std::vector<uint8_t> frame_op0, frame_op60, frame_op100, frame_dpi150;
    auto s_op0 = settings; s_op0.opacity = 0;
    auto s_op60 = settings; s_op60.opacity = 60;
    auto s_op100 = settings; s_op100.opacity = 100;
    luma_grid.Reset();
    Check(render_and_read(mid_bmp.Get(), s_op0, panels_cardless_sidebar, 1.0f, true, frame_op0, pitch), "opacity=0 renders");
    luma_grid.Reset();
    Check(render_and_read(mid_bmp.Get(), s_op60, panels_cardless_sidebar, 1.0f, true, frame_op60, pitch), "opacity=60 renders");
    luma_grid.Reset();
    Check(render_and_read(mid_bmp.Get(), s_op100, panels_cardless_sidebar, 1.0f, true, frame_op100, pitch), "opacity=100 renders");
    Check(render_and_read(source.Get(), settings, panels_cardless_sidebar, 1.5f, false, frame_dpi150, pitch), "DPI scale=1.5 renders");
    const float op0_luma = luma_at(frame_op0, 170, 80);
    const float op60_luma = luma_at(frame_op60, 170, 80);
    const float op100_luma = luma_at(frame_op100, 170, 80);
    std::printf("opacity slider on mid-tone backdrop (dark glass): op0=%.1f op60=%.1f op100=%.1f\n",
                op0_luma, op60_luma, op100_luma);
    Check(op0_luma > op60_luma && op60_luma > op100_luma && (op0_luma - op100_luma) > 20.0f,
          "opacity slider produces clear monotonic glass veil progression (0 -> 60 -> 100)");

    // 6. Partial coverage clip preservation (pixels outside capture rect stay exact magenta).
    constexpr UINT cw = 79, ch = 52;
    constexpr int left = 45, top = 33;
    std::vector<uint32_t> crop(cw * ch);
    for (UINT y = 0; y < ch; ++y) {
        for (UINT x = 0; x < cw; ++x) {
            crop[y * cw + x] = ((x + y) % 2) ? PackBgra(208, 208, 208) : PackBgra(48, 48, 48);
        }
    }
    ComPtr<ID2D1Bitmap1> part;
    if (FAILED(dc->CreateBitmap({cw, ch}, crop.data(), 4 * cw, props, &part))) return 8;
    dc->SetTarget(target.Get());
    dc->BeginDraw();
    dc->Clear(D2D1::ColorF(1.0f, 0.0f, 1.0f, 1.0f));
    const RECT sample{-700 + left, -150 + top, -700 + left + static_cast<int>(cw), -150 + top + static_cast<int>(ch)};
    const bool partial = underlay.Draw(dc.Get(), part.Get(), sample, {-700, -150}, {8, 8, 240, 152}, 1.0f, false, settings);
    const HRESULT partial_hr = dc->EndDraw();
    dc->SetTarget(nullptr);
    Check(partial && SUCCEEDED(partial_hr) && SUCCEEDED(staging->CopyFromBitmap(nullptr, target.Get(), nullptr)),
          "partial coverage Draw executes");
    D2D1_MAPPED_RECT pmap{};
    if (SUCCEEDED(staging->Map(D2D1_MAP_OPTIONS_READ, &pmap))) {
        unsigned untouched = 0, changed_outside = 0, painted_inside = 0;
        for (int y = 0; y < static_cast<int>(h); ++y) {
            for (int x = 0; x < static_cast<int>(w); ++x) {
                const BYTE* p = pmap.bits + pmap.pitch * y + 4 * x;
                if (x < left || x >= left + static_cast<int>(cw) || y < top || y >= top + static_cast<int>(ch)) {
                    if (p[0] != 255 || p[1] != 0 || p[2] != 255 || p[3] != 255) ++changed_outside;
                    else ++untouched;
                } else {
                    if (p[0] != 255 || p[1] != 0 || p[2] != 255) ++painted_inside;
                }
            }
        }
        staging->Unmap();
        std::printf("partial coverage: untouched=%u changed_outside=%u painted_inside=%u\n",
                    untouched, changed_outside, painted_inside);
        Check(changed_outside == 0 && untouched > 0 && painted_inside > 0,
              "partial coverage never modifies pixels outside capture clip");
    } else {
        ++g_failures;
    }

    // 7. 16x16 Luma Grid, per-band/per-row card-less sidebar sampling, & WCAG contrast on split dark+gold.
    std::vector<uint32_t> split_studio(w * h);
    for (UINT y = 0; y < h; ++y) {
        for (UINT x = 0; x < w; ++x) {
            if (y < 48) split_studio[y * w + x] = PackBgra(10, 14, 24);         // dark night sky
            else if (y < 104) split_studio[y * w + x] = PackBgra(245, 194, 52); // bright gold emblem
            else split_studio[y * w + x] = PackBgra(8, 10, 14);                 // deep black base
        }
    }
    ComPtr<ID2D1Bitmap1> studio_bmp;
    if (FAILED(dc->CreateBitmap({w, h}, split_studio.data(), 4 * w, props, &studio_bmp))) return 9;
    luma_grid.Reset();
    std::vector<uint8_t> frame_studio;
    // Card-less sidebar layout: SidebarCard is NOT in panels; only FilePane is!
    Check(render_and_read(studio_bmp.Get(), settings, panels_cardless_sidebar, 1.0f, false, frame_studio, pitch),
          "DrawLayers renders split dark+gold scene with card-less sidebar");
    Check(luma_grid.Valid(), "16x16 luma grid is immediately valid on frame 1");

    const D2D1_SIZE_F win_dip{static_cast<float>(w), static_cast<float>(h)};
    const auto title_m = luma_grid.SampleZone(
        {0, 0, 256, 28}, win_dip, /*theme_dark=*/false, pulse::ui::GlassZoneId::TitleTabBar);
    const auto status_m = luma_grid.SampleZone(
        {0, 134, 256, 160}, win_dip, /*theme_dark=*/false, pulse::ui::GlassZoneId::StatusBar);
    // Card-less sidebar vertical bands (CustomBase + band) over top dark sky, middle gold, bottom black!
    const int sb_base = static_cast<int>(pulse::ui::GlassZoneId::CustomBase);
    const auto sb_top_m = luma_grid.SampleZone(
        {8, 16, 84, 38}, win_dip, /*theme_dark=*/false, sb_base + 0);
    const auto sb_mid_m = luma_grid.SampleZone(
        {8, 62, 84, 88}, win_dip, /*theme_dark=*/false, sb_base + 3);
    const auto sb_bot_m = luma_grid.SampleZone(
        {8, 118, 84, 142}, win_dip, /*theme_dark=*/false, sb_base + 6);

    std::printf("split studio card-less bands: title(l=%.2f li=%d) sb_top(l=%.2f li=%d) sb_mid(l=%.2f li=%d) sb_bot(l=%.2f li=%d) status(l=%.2f li=%d)\n",
                title_m.mean_luma, title_m.light_ink,
                sb_top_m.mean_luma, sb_top_m.light_ink,
                sb_mid_m.mean_luma, sb_mid_m.light_ink,
                sb_bot_m.mean_luma, sb_bot_m.light_ink,
                status_m.mean_luma, status_m.light_ink);
    Check(title_m.valid && title_m.light_ink && title_m.dark_t > 0.9f,
          "light theme over dark top sky switches titlebar to light ink");
    Check(status_m.valid && status_m.light_ink && status_m.dark_t > 0.9f,
          "light theme over black bottom switches statusbar to light ink");
    Check(sb_top_m.valid && sb_top_m.light_ink &&
          sb_mid_m.valid && !sb_mid_m.light_ink &&
          sb_bot_m.valid && sb_bot_m.light_ink,
          "card-less sidebar per-band sampling tracks dark top -> dark-ink gold mid -> light-ink dark bottom");

    // Verify smooth, jitter-free sampling on 30px tall sidebar rows inside a 760px window
    // (1px vertical shift must never cause a sudden grid-boundary jump).
    {
        const D2D1_RECT_F full_px = D2D1::RectF(0.0f, 0.0f, 1200.0f, 760.0f);
        float max_1px_jump = 0.0f;
        float prev_l = -1.0f;
        for (int row_y = 200; row_y <= 260; ++row_y) {
            const auto rm = luma_grid.SampleZonePx(
                D2D1::RectF(12.0f, static_cast<float>(row_y), 210.0f, static_cast<float>(row_y + 30)),
                full_px, false, -1);
            if (prev_l >= 0.0f) {
                max_1px_jump = std::max(max_1px_jump, std::fabs(rm.mean_luma - prev_l));
            }
            prev_l = rm.mean_luma;
        }
        std::printf("per-row 30px bilinear smoothness: max_1px_luma_jump=%.4f\n", max_1px_jump);
        Check(max_1px_jump < 0.04f, "30px sidebar row sampling transitions smoothly with zero 1/16 grid jump");
    }

    // Verify Clear L2 FilePane climbs up to its 0.42 contrast-protection ceiling on extreme
    // split dark+gold (achieving >= 4.5:1 on realistic warm gold + deep black), AND verify
    // higher-frost/explicit veil range guarantees WCAG >= 4.5:1 even on neon gold RGB(245,194,52).
    namespace tc = pulse::desktop::render::text_contrast;
    const auto clear_pane_m = luma_grid.SampleZone(
        {92, 28, 248, 148}, win_dip, /*theme_dark=*/false, pulse::ui::GlassZoneId::FilePane);
    const auto clear_vc = clear_pane_m.VeilTintColor();
    const tc::Srgb clear_vrgb{clear_vc.r, clear_vc.g, clear_vc.b};
    const uint32_t clear_ink = clear_pane_m.light_ink ? 0xF5F6F8FCu : 0xF011151Cu;
    const tc::Srgb warm_gold_over = tc::SourceOver({190.f / 255.f, 150.f / 255.f, 48.f / 255.f}, clear_vrgb, clear_vc.a);
    const tc::Srgb dark_over_clear = tc::SourceOver({8.f / 255.f, 10.f / 255.f, 14.f / 255.f}, clear_vrgb, clear_vc.a);
    const float c_warm_gold = tc::ContrastRatio(tc::RelativeLuminance(warm_gold_over),
                                                tc::RelativeLuminance(tc::SourceOver(warm_gold_over, clear_ink)));
    const float c_dark_clear = tc::ContrastRatio(tc::RelativeLuminance(dark_over_clear),
                                                 tc::RelativeLuminance(tc::SourceOver(dark_over_clear, clear_ink)));
    std::printf("Clear L2 split pane: veil=%.2f over_warm_gold=%.2f over_dark=%.2f\n",
                clear_vc.a, c_warm_gold, c_dark_clear);
    Check(clear_pane_m.mixed && clear_vc.a >= 0.36f && clear_vc.a <= 0.44f &&
          c_warm_gold >= 4.5f && c_dark_clear >= 4.5f,
          "Clear L2 FilePane raises protective veil to ~0.42 on split backdrop with WCAG >= 4.5:1");

    const auto split_panel_m = luma_grid.SampleZone(
        {92, 28, 248, 148}, win_dip, /*theme_dark=*/false, /*zone_id=*/-1, 0.34f, 0.72f);
    const auto veil_c = split_panel_m.VeilTintColor();
    const tc::Srgb veil_rgb{veil_c.r, veil_c.g, veil_c.b};
    const uint32_t ink_argb = split_panel_m.light_ink ? 0xF5F6F8FCu : 0xF011151Cu;
    const tc::Srgb gold_over = tc::SourceOver({245.f / 255.f, 194.f / 255.f, 52.f / 255.f}, veil_rgb, veil_c.a);
    const tc::Srgb dark_over = tc::SourceOver({8.f / 255.f, 10.f / 255.f, 14.f / 255.f}, veil_rgb, veil_c.a);
    const float c_gold = tc::ContrastRatio(tc::RelativeLuminance(gold_over),
                                           tc::RelativeLuminance(tc::SourceOver(gold_over, ink_argb)));
    const float c_dark = tc::ContrastRatio(tc::RelativeLuminance(dark_over),
                                           tc::RelativeLuminance(tc::SourceOver(dark_over, ink_argb)));
    std::printf("Frosted/explicit split WCAG contrast: over_neon_gold=%.2f over_dark=%.2f veil=%.2f\n",
                c_gold, c_dark, veil_c.a);
    Check(c_gold >= 4.5f && c_dark >= 4.5f, "solved split panel veil guarantees WCAG >= 4.5:1 on both neon gold and black");

    // Dark theme over pure white backdrop must switch to dark ink + light glass (never invisible white-on-white).
    luma_grid.Reset();
    luma_grid.BeginFrame(2000, settings, false);
    luma_grid.UpdateGridUniform(D2D1::ColorF(0.96f, 0.96f, 0.98f, 1.0f));
    const auto white_dark_m = luma_grid.SampleZone(
        {0, 0, 256, 160}, win_dip, /*theme_dark=*/true, pulse::ui::GlassZoneId::TitleTabBar);
    Check(white_dark_m.valid && !white_dark_m.light_ink && white_dark_m.dark_t < 0.1f &&
          white_dark_m.recommended_veil_alpha <= 0.12f,
          "dark theme over pure white switches to dark ink + ultra-clear light crystal glass");

    // Defect #2 + Pass 4 #40 Item 1 regression: saturated dark/medium-amber bottom StatusBar
    // (including 80% dark amber RGB(154,91,27) Y=0.144 + 20% bright gold flare RGB(225,180,65)
    // reproducing pass4_static_split_light.png & pass4_settings_raw left StatusBar!) MUST stay
    // light ink rather than prematurely flipping to low-contrast black ink.
    std::vector<uint32_t> amber_bottom(w * h);
    for (UINT y = 0; y < h; ++y) {
        for (UINT x = 0; x < w; ++x) {
            if (y < 120) {
                amber_bottom[y * w + x] = PackBgra(12, 20, 44);
            } else if (x < 96) {
                amber_bottom[y * w + x] = PackBgra(154, 91, 27); // Y=0.144 dark amber
            } else if (x < 124) {
                amber_bottom[y * w + x] = PackBgra(225, 180, 65); // bright gold flare inside left half
            } else {
                amber_bottom[y * w + x] = PackBgra(188, 144, 34); // saturated warm amber right half
            }
        }
    }
    ComPtr<ID2D1Bitmap1> amber_bmp;
    if (FAILED(dc->CreateBitmap({w, h}, amber_bottom.data(), 4 * w, props, &amber_bmp))) return 10;
    luma_grid.Reset();
    std::vector<uint8_t> frame_amber;
    Check(render_and_read(amber_bmp.Get(), settings, panels_cardless_sidebar, 1.0f, false, frame_amber, pitch),
          "DrawLayers renders dark-navy + dark-amber/gold-flare bottom scene");
    const auto amber_left_m = luma_grid.SampleZone(
        {0, 134, 128, 160}, win_dip, /*theme_dark=*/false, sb_base + 13);
    const auto amber_status_m = luma_grid.SampleZone(
        {0, 134, 256, 160}, win_dip, /*theme_dark=*/false, pulse::ui::GlassZoneId::StatusBar);
    std::printf("amber statusbar under Clear L0 shell: left(luma=%.2f li=%d veil=%.2f) full(luma=%.2f li=%d veil=%.2f)\n",
                amber_left_m.mean_luma, amber_left_m.light_ink, amber_left_m.recommended_veil_alpha,
                amber_status_m.mean_luma, amber_status_m.light_ink, amber_status_m.recommended_veil_alpha);
    Check(amber_left_m.valid && amber_left_m.light_ink && amber_status_m.valid && amber_status_m.light_ink,
          "dark amber StatusBar with gold flare under Clear L0 selects light ink (never black-on-amber)");

    // Pass 4 #40 Item 5 regression: Edge (white left) + QQ (dark right covering ~65% of FilePane).
    // FilePane (x=92..248) has white on x=92..146 (~35%) and dark QQ on x=146..248 (~65%).
    // Median-weighted linear luminance keeps FilePane dark-crystal, while SampleZoneOverPanelPx
    // gives dark ink on the left white column and crisp light ink on the right dark QQ columns!
    std::vector<uint32_t> edge_qq(w * h);
    for (UINT y = 0; y < h; ++y) {
        for (UINT x = 0; x < w; ++x) {
            edge_qq[y * w + x] = (x < 146) ? PackBgra(245, 246, 248) : PackBgra(24, 26, 32);
        }
    }
    ComPtr<ID2D1Bitmap1> edge_qq_bmp;
    if (FAILED(dc->CreateBitmap({w, h}, edge_qq.data(), 4 * w, props, &edge_qq_bmp))) return 11;
    luma_grid.Reset();
    std::vector<uint8_t> frame_edge_qq;
    Check(render_and_read(edge_qq_bmp.Get(), settings, panels_cardless_sidebar, 1.0f, false, frame_edge_qq, pitch),
          "DrawLayers renders Edge(white) + QQ(dark) split scene");
    const auto eq_pane_m = luma_grid.SampleZone(
        {92, 28, 248, 148}, win_dip, /*theme_dark=*/false, pulse::ui::GlassZoneId::FilePane);
    const auto eq_left_col = luma_grid.SampleZoneOverPanelPx(
        {92, 28, 140, 148}, win_px, /*theme_dark=*/false, sb_base + 30, pulse::ui::GlassZoneId::FilePane);
    const auto eq_right_col = luma_grid.SampleZoneOverPanelPx(
        {160, 28, 248, 148}, win_px, /*theme_dark=*/false, sb_base + 31, pulse::ui::GlassZoneId::FilePane);
    std::printf("Edge+QQ split FilePane: pane(li=%d veil=%.2f) left_col(l=%.2f li=%d) right_col(l=%.2f li=%d)\n",
                eq_pane_m.light_ink, eq_pane_m.recommended_veil_alpha,
                eq_left_col.mean_luma, eq_left_col.light_ink,
                eq_right_col.mean_luma, eq_right_col.light_ink);
    Check(eq_pane_m.valid && eq_pane_m.light_ink &&
          eq_left_col.valid && !eq_left_col.light_ink &&
          eq_right_col.valid && eq_right_col.light_ink,
          "Edge+QQ split FilePane uses dark crystal over QQ majority and flips left/right column ink cleanly");

    // Pass 4 #47 Item 1 regression (real 4K 150% DPI desktop: 70% white Edge left + 30% dark
    // Antigravity chat window right with dense bright white text lines!).
    // FilePane takes a light crystal veil (~0.40..0.42) because white covers 70%, which lifts
    // dark chat-with-text pixels into mid-dark gray (RGB ~128..133, l ~ 0.50..0.52, Y ~ 0.22..0.24).
    // ALL THREE right columns (Mod, Type, Size) MUST stay light ink (`light_ink == true`) while
    // Name stays dark ink (`light_ink == false`)!
    {
        constexpr UINT rw = 640, rh = 360;
        std::vector<uint32_t> real_70_30(rw * rh);
        for (UINT y = 0; y < rh; ++y) {
            for (UINT x = 0; x < rw; ++x) {
                if (x < 448) {
                    real_70_30[y * rw + x] = PackBgra(246, 246, 248); // 70% white Edge
                } else if (x < 516) {
                    real_70_30[y * rw + x] = PackBgra(24, 26, 31);    // Mod col over dark Antigravity margin
                } else {
                    // Type & Size cols over dark Antigravity chat paragraphs (~8% bright white text coverage
                    // -> post-0.42-white-veil RGB ~129, l ~0.51, Y ~0.225 matching live_real_pass4_window.png!)
                    const bool text_line = ((y % 6) == 1) && ((x % 2) == 0);
                    real_70_30[y * rw + x] = text_line ? PackBgra(196, 198, 206) : PackBgra(24, 26, 31);
                }
            }
        }
        auto p70 = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        ComPtr<ID2D1Bitmap1> real_70_30_bmp, target_70;
        if (FAILED(dc->CreateBitmap({rw, rh}, real_70_30.data(), 4 * rw, p70, &real_70_30_bmp))) return 12;
        p70.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET;
        if (FAILED(dc->CreateBitmap({rw, rh}, nullptr, 0, p70, &target_70))) return 13;

        const D2D1_RECT_F win70_px = D2D1::RectF(0.0f, 0.0f, static_cast<float>(rw), static_cast<float>(rh));
        const RECT scr70{0, 0, static_cast<LONG>(rw), static_cast<LONG>(rh)};
        const std::array<pulse::ui::GlassPanelSpec, 1> panels_150 = {
            pulse::ui::MakeL2FrostedPanePanelPx(
                D2D1::RectF(92.0f, 64.0f, 636.0f, 340.0f), 1.5f,
                pulse::ui::GlassZoneId::FilePane, 10.0f),
        };
        luma_grid.Reset();
        luma_grid.BeginFrame(3000, settings, false);
        dc->SetTarget(target_70.Get());
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0, 0.0f));
        const bool ok70 = underlay.DrawLayers(
            dc.Get(), real_70_30_bmp.Get(), scr70, {0, 0}, win70_px, panels_150, 1.5f, false, settings, &luma_grid);
        const HRESULT hr70 = dc->EndDraw();
        dc->SetTarget(nullptr);
        Check(ok70 && SUCCEEDED(hr70), "DrawLayers renders 70% white Edge + 30% dark text-filled Antigravity at 150% DPI");

        const auto r70_pane = luma_grid.SampleZonePx(
            {92, 64, 636, 340}, win70_px, false, pulse::ui::GlassZoneId::FilePane);
        const auto r70_name = luma_grid.SampleZoneOverPanelPx(
            {92, 64, 380, 340}, win70_px, false, sb_base + 30, pulse::ui::GlassZoneId::FilePane);
        const auto r70_mod = luma_grid.SampleZoneOverPanelPx(
            {466, 64, 515, 340}, win70_px, false, sb_base + 31, pulse::ui::GlassZoneId::FilePane);
        const auto r70_type = luma_grid.SampleZoneOverPanelPx(
            {516, 64, 580, 340}, win70_px, false, sb_base + 32, pulse::ui::GlassZoneId::FilePane);
        const auto r70_size = luma_grid.SampleZoneOverPanelPx(
            {581, 64, 636, 340}, win70_px, false, sb_base + 33, pulse::ui::GlassZoneId::FilePane);
        std::printf("70/30 150%% DPI FilePane: pane(li=%d veil=%.2f) Name(l=%.2f li=%d) Mod(l=%.2f li=%d) Type(l=%.2f li=%d) Size(l=%.2f li=%d)\n",
                    r70_pane.light_ink, r70_pane.recommended_veil_alpha,
                    r70_name.mean_luma, r70_name.light_ink,
                    r70_mod.mean_luma, r70_mod.light_ink,
                    r70_type.mean_luma, r70_type.light_ink,
                    r70_size.mean_luma, r70_size.light_ink);
        Check(r70_pane.valid && !r70_pane.light_ink &&
              r70_pane.recommended_veil_alpha <= 0.21f &&
              r70_name.valid && !r70_name.light_ink &&
              r70_mod.valid && r70_mod.light_ink && r70_mod.mean_luma < 0.38f &&
              r70_type.valid && r70_type.light_ink && r70_type.mean_luma < 0.38f &&
              r70_size.valid && r70_size.light_ink && r70_size.mean_luma < 0.38f,
              "70% white + 30% dark text-filled window keeps light-mixed L2 veil <=0.21 and dark columns sleek light ink");
    }

    // Invalidate() fallback metrics remain coherent with theme_dark and airy in default Clear preset.
    luma_grid.Invalidate();
    const auto fb_dark = luma_grid.SampleZone({0, 0, 256, 160}, win_dip, true, pulse::ui::GlassZoneId::FilePane);
    const auto fb_light = luma_grid.SampleZone({0, 0, 256, 160}, win_dip, false, pulse::ui::GlassZoneId::FilePane);
    std::printf("WUC fallback metrics (preset 5 L2): dark_veil=%.2f light_veil=%.2f\n",
                fb_dark.recommended_veil_alpha, fb_light.recommended_veil_alpha);
    Check(!fb_dark.valid && fb_dark.light_ink &&
          fb_dark.recommended_veil_alpha >= 0.16f && fb_dark.recommended_veil_alpha <= 0.42f &&
          !fb_light.valid && !fb_light.light_ink &&
          fb_light.recommended_veil_alpha >= 0.16f && fb_light.recommended_veil_alpha <= 0.42f,
          "WUC HostBackdrop fallback metrics stay coherent and airy in default Clear preset");

    // Settings > Appearance preview thumbnails (5 Window Effects + 4 Liquid Glass Styles):
    // verify silk-ribbon polarity, real GPU TileLiquidGlassRenderer distinctness, frost progression,
    // and steady-state cache hit behavior (0 rebakes on redraw).
    {
        pulse::ui::WindowGlassPreviewThumbs thumbs;
        constexpr UINT tw = 180, th = 80;
        auto tprops = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        ComPtr<ID2D1Bitmap1> thumb_rt, thumb_cpu;
        if (FAILED(dc->CreateBitmap({tw, th}, nullptr, 0, tprops, &thumb_rt))) return 14;
        tprops.bitmapOptions = D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
        if (FAILED(dc->CreateBitmap({tw, th}, nullptr, 0, tprops, &thumb_cpu))) return 15;

        const D2D1_RECT_F dst_rc = D2D1::RectF(0.0f, 0.0f, static_cast<float>(tw), static_cast<float>(th));
        const D2D1_COLOR_F accent = D2D1::ColorF(0.0f, 0.47f, 0.83f, 1.0f);

        auto render_thumb = [&](auto&& fn, std::vector<uint8_t>& out, UINT& pitch) -> bool {
            dc->SetTarget(thumb_rt.Get());
            dc->SetDpi(96.0f, 96.0f);
            dc->SetTransform(D2D1::Matrix3x2F::Identity());
            dc->BeginDraw();
            dc->Clear(D2D1::ColorF(0, 0.0f));
            const bool ok = fn();
            const HRESULT hr = dc->EndDraw();
            dc->SetTarget(nullptr);
            if (!ok || FAILED(hr)) return false;
            if (FAILED(thumb_cpu->CopyFromBitmap(nullptr, thumb_rt.Get(), nullptr))) return false;
            D2D1_MAPPED_RECT map{};
            if (FAILED(thumb_cpu->Map(D2D1_MAP_OPTIONS_READ, &map))) return false;
            pitch = map.pitch;
            out.assign(map.bits, map.bits + static_cast<size_t>(map.pitch) * th);
            thumb_cpu->Unmap();
            return true;
        };

        auto mean_diff = [&](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, UINT pitch,
                             UINT x0, UINT y0, UINT x1, UINT y1) -> double {
            double sum = 0.0;
            int cnt = 0;
            for (UINT y = y0; y < y1; ++y) {
                for (UINT x = x0; x < x1; ++x) {
                    const size_t i = static_cast<size_t>(y) * pitch + x * 4;
                    sum += std::abs(int(a[i]) - int(b[i])) +
                           std::abs(int(a[i + 1]) - int(b[i + 1])) +
                           std::abs(int(a[i + 2]) - int(b[i + 2]));
                    ++cnt;
                }
            }
            return cnt ? sum / (3.0 * cnt) : 0.0;
        };

        auto mean_grad = [&](const std::vector<uint8_t>& img, UINT pitch,
                             UINT x0, UINT y0, UINT x1, UINT y1) -> double {
            double sum = 0.0;
            int cnt = 0;
            for (UINT y = y0; y + 1 < y1; ++y) {
                for (UINT x = x0; x + 1 < x1; ++x) {
                    const size_t i = static_cast<size_t>(y) * pitch + x * 4;
                    const size_t ix = i + 4;
                    const size_t iy = i + pitch;
                    for (int c = 0; c < 3; ++c) {
                        sum += std::abs(int(img[ix + c]) - int(img[i + c])) +
                               std::abs(int(img[iy + c]) - int(img[i + c]));
                    }
                    ++cnt;
                }
            }
            return cnt ? sum / (6.0 * cnt) : 0.0;
        };

        auto mean_luma = [&](const std::vector<uint8_t>& img, UINT pitch,
                             UINT x0, UINT y0, UINT x1, UINT y1) -> double {
            double sum = 0.0;
            int cnt = 0;
            for (UINT y = y0; y < y1; ++y) {
                for (UINT x = x0; x < x1; ++x) {
                    const size_t i = static_cast<size_t>(y) * pitch + x * 4;
                    sum += 0.2126 * img[i + 2] + 0.7152 * img[i + 1] + 0.0722 * img[i];
                    ++cnt;
                }
            }
            return cnt ? sum / cnt : 0.0;
        };

        for (bool dark_wall : {false, true}) {
            std::array<std::vector<uint8_t>, 5> fx_imgs;
            std::array<std::vector<uint8_t>, 4> st_imgs;
            UINT thumb_pitch = 0;
            bool all_ok = true;
            for (int i = 0; i < 5; ++i) {
                all_ok &= render_thumb([&] {
                    return thumbs.DrawWindowEffectThumb(
                        dc.Get(), dst_rc, i, dark_wall, true, 1.0f, 8.0f, accent, settings);
                }, fx_imgs[static_cast<size_t>(i)], thumb_pitch);
            }
            for (int i = 0; i < 4; ++i) {
                all_ok &= render_thumb([&] {
                    return thumbs.DrawLiquidGlassStyleThumb(
                        dc.Get(), dst_rc, i, dark_wall, 1.0f, 7.0f);
                }, st_imgs[static_cast<size_t>(i)], thumb_pitch);
            }
            Check(all_ok, dark_wall ? "All 5 effect + 4 style thumbnails render in Dark mode"
                                    : "All 5 effect + 4 style thumbnails render in Light mode");
            Check(thumbs.UsedEmbeddedWallpaperForTest(dark_wall),
                  dark_wall ? "Dark thumbnails decode embedded 3D studio wallpaper via WIC"
                            : "Light thumbnails decode embedded 3D studio wallpaper via WIC");

            // Check silk-ribbon backdrop polarity (outer top-left border strip outside plate).
            const double bg_luma = mean_luma(fx_imgs[0], thumb_pitch, 6, 4, tw - 6, 10);
            Check(dark_wall ? (bg_luma < 85.0) : (bg_luma > 165.0),
                  dark_wall ? "Dark silk-ribbon backdrop renders midnight palette"
                            : "Light silk-ribbon backdrop renders luminous light palette");

            // Verify all 5 effect plates are pairwise distinct inside the plate region.
            double min_fx_diff = 1e9;
            for (int a = 0; a < 5; ++a) {
                for (int b = a + 1; b < 5; ++b) {
                    const double d = mean_diff(fx_imgs[static_cast<size_t>(a)], fx_imgs[static_cast<size_t>(b)],
                                               thumb_pitch, 24, 16, tw - 24, th - 16);
                    min_fx_diff = std::min(min_fx_diff, d);
                }
            }
            const double d_none_acrylic = mean_diff(fx_imgs[0], fx_imgs[1], thumb_pitch, 24, 16, tw - 24, th - 16);
            const double d_mica_alt = mean_diff(fx_imgs[2], fx_imgs[3], thumb_pitch, 24, 16, tw - 24, th - 16);
            const double d_mica_liquid = mean_diff(fx_imgs[2], fx_imgs[4], thumb_pitch, 24, 16, tw - 24, th - 16);
            std::printf("effect thumbs (dark=%d): bg_luma=%.1f min_diff=%.2f none-acr=%.2f mica-alt=%.2f mica-liq=%.2f\n",
                        dark_wall, bg_luma, min_fx_diff, d_none_acrylic, d_mica_alt, d_mica_liquid);
            Check(min_fx_diff >= 3.0 && d_none_acrylic >= 6.0 && d_mica_alt >= 4.0 && d_mica_liquid >= 8.0,
                  dark_wall ? "Dark 5 effect thumbnails are pairwise visually distinct"
                            : "Light 5 effect thumbnails are pairwise visually distinct");

            // Verify all 4 style capsules are pairwise distinct and preserve Clear > Balanced > Velvet sharpness.
            double min_st_diff = 1e9;
            for (int a = 0; a < 4; ++a) {
                for (int b = a + 1; b < 4; ++b) {
                    const double d = mean_diff(st_imgs[static_cast<size_t>(a)], st_imgs[static_cast<size_t>(b)],
                                               thumb_pitch, 34, 18, tw - 34, th - 18);
                    min_st_diff = std::min(min_st_diff, d);
                }
            }
            const double g_clear = mean_grad(st_imgs[0], thumb_pitch, 44, 24, tw - 44, th - 24);
            const double g_classic = mean_grad(st_imgs[1], thumb_pitch, 44, 24, tw - 44, th - 24);
            const double g_velvet = mean_grad(st_imgs[2], thumb_pitch, 44, 24, tw - 44, th - 24);
            const double g_prism = mean_grad(st_imgs[3], thumb_pitch, 34, 18, tw - 34, th - 18);
            const double d_clear_prism = mean_diff(st_imgs[0], st_imgs[3], thumb_pitch, 34, 18, tw - 34, th - 18);
            std::printf("style capsules (dark=%d): min_diff=%.2f clear-prism=%.2f grad(clear=%.2f classic=%.2f velvet=%.2f prism=%.2f)\n",
                        dark_wall, min_st_diff, d_clear_prism, g_clear, g_classic, g_velvet, g_prism);
            Check(min_st_diff >= 4.5 && d_clear_prism >= 6.0 &&
                  g_clear > g_classic && g_classic > g_velvet && g_prism > g_velvet,
                  dark_wall ? "Dark 4 style capsules are distinct with Clear > Balanced > Velvet sharpness & vivid Prism"
                            : "Light 4 style capsules are distinct with Clear > Balanced > Velvet sharpness & vivid Prism");
        }

        // Steady-state cache hit test: redrawing all 9 thumbnails at same size/polarity performs 0 rebakes.
        const uint64_t bg_before = thumbs.BackdropBakeCountForTest();
        const uint64_t th_before = thumbs.ThumbBakeCountForTest();
        std::vector<uint8_t> tmp;
        UINT tmp_pitch = 0;
        for (int i = 0; i < 5; ++i) {
            render_thumb([&] {
                return thumbs.DrawWindowEffectThumb(
                    dc.Get(), dst_rc, i, true, true, 1.0f, 8.0f, accent, settings);
            }, tmp, tmp_pitch);
        }
        for (int i = 0; i < 4; ++i) {
            render_thumb([&] {
                return thumbs.DrawLiquidGlassStyleThumb(
                    dc.Get(), dst_rc, i, true, 1.0f, 7.0f);
            }, tmp, tmp_pitch);
        }
        Check(thumbs.BackdropBakeCountForTest() == bg_before && thumbs.ThumbBakeCountForTest() == th_before,
              "WindowGlassPreviewThumbs caches both backdrops and all 9 thumbnails with 0 steady-state rebakes");
    }

    // 8. Performance & zero-regression suite:
    //    8a. Default WindowGlassSettings::rate == 60 & static MainLiveGlass::IsBatteryStatic.
    {
        pulse::ui::WindowGlassSettings def{};
        Check(def.rate == pulse::ui::WindowGlassSettings::kFollowDisplay,
              "WindowGlassSettings defaults to kFollowDisplay (-1) live sampling");
        Check(!pulse::ui::MainLiveGlass::IsBatteryStatic(false),
              "MainLiveGlass::IsBatteryStatic(false) returns false without allocating MainLiveGlass");
    }

    //    8b. L0 4-strip cutout around L2 opaque interior is 100% BIT-IDENTICAL to unclipped L0
    //        at both 1.0x and 1.5x DPI (both card-less sidebar and L1+L2 layouts).
    {
        auto verify_cutout_equiv = [&](std::span<const pulse::ui::GlassPanelSpec> panels,
                                       float scale, bool dark, const char* label) {
            std::vector<uint8_t> img_cutout, img_full;
            UINT p_cut = 0, p_full = 0;

            pulse::ui::WindowRefractedUnderlay u_cut, u_full;
            u_cut.SetL0CutoutEnabledForTest(true);
            u_full.SetL0CutoutEnabledForTest(false);
            pulse::ui::WindowGlassLumaGrid g_cut, g_full;

            auto run_one = [&](pulse::ui::WindowRefractedUnderlay& u,
                               pulse::ui::WindowGlassLumaGrid& g,
                               std::vector<uint8_t>& out, UINT& out_pitch) -> bool {
                g.BeginFrame(5000, settings, false);
                dc->SetTarget(target.Get());
                dc->BeginDraw();
                dc->Clear(D2D1::ColorF(0, 0.0f));
                const bool ok = u.DrawLayers(
                    dc.Get(), source.Get(), src_screen, origin, win_px, panels, scale, dark, settings, &g,
                    gpu.Get(), nullptr, 0, /*source_gen=*/1);
                const HRESULT hr = dc->EndDraw();
                dc->SetTarget(nullptr);
                if (!ok || FAILED(hr) || FAILED(staging->CopyFromBitmap(nullptr, target.Get(), nullptr))) {
                    return false;
                }
                D2D1_MAPPED_RECT map{};
                if (FAILED(staging->Map(D2D1_MAP_OPTIONS_READ, &map))) return false;
                out_pitch = map.pitch;
                out.assign(map.bits, map.bits + static_cast<size_t>(map.pitch) * h);
                staging->Unmap();
                return true;
            };

            const bool ok1 = run_one(u_cut, g_cut, img_cutout, p_cut);
            const bool ok2 = run_one(u_full, g_full, img_full, p_full);
            int max_diff = 999;
            size_t diff_pixels = 0;
            size_t l2_zone_diff_pixels = 0;
            UINT first_dx = 0, first_dy = 0;
            if (ok1 && ok2 && p_cut == p_full && img_cutout.size() == img_full.size()) {
                max_diff = 0;
                for (UINT y = 0; y < h; ++y) {
                    for (UINT x = 0; x < w; ++x) {
                        const size_t i = static_cast<size_t>(y) * p_cut + x * 4u;
                        const int d = std::max({
                            std::abs(int(img_cutout[i + 0]) - int(img_full[i + 0])),
                            std::abs(int(img_cutout[i + 1]) - int(img_full[i + 1])),
                            std::abs(int(img_cutout[i + 2]) - int(img_full[i + 2])),
                            std::abs(int(img_cutout[i + 3]) - int(img_full[i + 3])),
                        });
                        if (d > 0) {
                            if (diff_pixels == 0) { first_dx = x; first_dy = y; }
                            ++diff_pixels;
                            for (const auto& sp : panels) {
                                if (!sp.elevated && sp.bezel_scale <= 0.01f) {
                                    const float l = sp.rect_dip.left * scale - 4.0f;
                                    const float t = sp.rect_dip.top * scale - 4.0f;
                                    const float r = sp.rect_dip.right * scale + 4.0f;
                                    const float b = sp.rect_dip.bottom * scale + 4.0f;
                                    if (x >= l && x <= r && y >= t && y <= b) {
                                        ++l2_zone_diff_pixels;
                                        break;
                                    }
                                }
                            }
                        }
                        if (d > max_diff) max_diff = d;
                    }
                }
            }
            std::printf("L0 4-strip cutout (%s): max_diff=%d diff_pixels=%zu l2_zone_diffs=%zu first=(%u,%u)\n",
                        label, max_diff, diff_pixels, l2_zone_diff_pixels, first_dx, first_dy);
            const bool pass = (ok1 && ok2 && max_diff == 0 && diff_pixels == 0 && l2_zone_diff_pixels == 0);
            Check(pass, label);
        };

        verify_cutout_equiv(panels_cardless_sidebar, 1.0f, false,
                            "L0 4-strip cutout is bit-identical to unclipped L0 (1.0x light, card-less L2)");
        verify_cutout_equiv(panels_with_l1, 1.0f, true,
                            "L0 4-strip cutout is bit-identical to unclipped L0 (1.0x dark, L1+L2)");
        const std::array<pulse::ui::GlassPanelSpec, 1> panels_150_cut = {
            pulse::ui::MakeL2FrostedPanePanelPx(
                D2D1::RectF(72.0f, 24.0f, 248.0f, 150.0f), 1.5f,
                pulse::ui::GlassZoneId::FilePane, 10.0f),
        };
        verify_cutout_equiv(panels_150_cut, 1.5f, false,
                            "L0 4-strip cutout is bit-identical to unclipped L0 (1.5x DPI)");
        const std::array<pulse::ui::GlassPanelSpec, 3> panels_150_multi = {
            pulse::ui::MakeL1FloatingGlassPanelPx(
                D2D1::RectF(8.0f, 24.0f, 64.0f, 150.0f), 1.5f,
                pulse::ui::GlassZoneId::DetailsPanel, 10.0f),
            pulse::ui::MakeL2FrostedPanePanelPx(
                D2D1::RectF(70.0f, 24.0f, 158.0f, 150.0f), 1.5f,
                pulse::ui::GlassZoneId::FilePane, 10.0f),
            pulse::ui::MakeL2FrostedPanePanelPx(
                D2D1::RectF(164.0f, 24.0f, 248.0f, 150.0f), 1.5f,
                pulse::ui::GlassZoneId::FilePane2, 10.0f),
        };
        verify_cutout_equiv(panels_150_multi, 1.5f, true,
                            "L0 multi-panel cutout is bit-identical to unclipped L0 (1.5x dark, L1+2xL2)");
    }

    //    8c. HLSL frost_mix >= 0.998 short-circuit (Balanced L2 + Frosted L0/L2) renders valid
    //        smooth frost with Fresnel rim and zero artifacts.
    {
        pulse::ui::WindowGlassSettings s_bal = settings;
        s_bal.ApplyPreset(1);
        s_bal.pointer = false;
        luma_grid.Reset();
        std::vector<uint8_t> frame_bal;
        UINT bal_pitch = 0;
        Check(render_and_read(source.Get(), s_bal, panels_cardless_sidebar, 1.0f, false, frame_bal, bal_pitch),
              "Balanced preset 1 (L2 frost_mix==1.0 short-circuit) renders cleanly");
        float max_bal_l2_stripe = 0.0f;
        for (UINT x = 110; x < 230; ++x) {
            const uint8_t* p0 = frame_bal.data() + static_cast<size_t>(38) * bal_pitch + x * 4u;
            const uint8_t* p1 = frame_bal.data() + static_cast<size_t>(38) * bal_pitch + (x + 1) * 4u;
            const float l0 = 0.2126f * p0[2] + 0.7152f * p0[1] + 0.0722f * p0[0];
            const float l1 = 0.2126f * p1[2] + 0.7152f * p1[1] + 0.0722f * p1[0];
            max_bal_l2_stripe = std::max(max_bal_l2_stripe, std::fabs(l1 - l0));
        }
        Check(max_bal_l2_stripe < 12.0f,
              "Balanced L2 frost_mix==1.0 short-circuit produces pure smooth 1/4-res Gaussian frost");
    }

    //    8d. Clear/Prism zero frost bake fast path + Frosted FrostCache source_gen dedupe & TrimCaches shrink.
    {
        // Clear (5) and Prism (2) match desktop organizer (frost_mix == 0) and skip 1/4-res frost bakes entirely.
        for (int clear_preset : {5, 2}) {
            pulse::ui::WindowGlassSettings sc = settings;
            sc.ApplyPreset(clear_preset);
            sc.pointer = false;
            pulse::ui::WindowRefractedUnderlay u_clr;
            pulse::ui::WindowGlassLumaGrid g_clr;
            g_clr.BeginFrame(5500, sc, false);
            dc->SetTarget(target.Get());
            dc->BeginDraw();
            const bool ok_clr = u_clr.DrawLayers(
                dc.Get(), source.Get(), src_screen, {src_screen.left, src_screen.top}, win_px,
                panels_cardless_sidebar, 1.5f, false, sc, &g_clr, gpu.Get(), nullptr, 0, 1);
            const HRESULT hr_clr = dc->EndDraw();
            dc->SetTarget(nullptr);
            Check(ok_clr && SUCCEEDED(hr_clr) && u_clr.FrostBakeCountForTest() == 0 && g_clr.Valid(),
                  clear_preset == 5
                      ? "Clear(5) skips 1/4-res frost bake (bakes==0) while populating 16x16 luma"
                      : "Prism(2) skips 1/4-res frost bake (bakes==0) while populating 16x16 luma");
        }

        pulse::ui::WindowGlassSettings s_frost = settings;
        s_frost.ApplyPreset(3);
        s_frost.pointer = false;
        pulse::ui::WindowRefractedUnderlay u_gen;
        pulse::ui::WindowGlassLumaGrid g_gen;
        auto draw_gen = [&](ID2D1Bitmap1* bmp, RECT scr, D2D1_RECT_F win_r, uint64_t sgen) {
            g_gen.BeginFrame(6000, s_frost, false);
            dc->SetTarget(target.Get());
            dc->BeginDraw();
            const bool ok = u_gen.DrawLayers(
                dc.Get(), bmp, scr, {scr.left, scr.top}, win_r, panels_cardless_sidebar,
                1.0f, false, s_frost, &g_gen, gpu.Get(), nullptr, 0, sgen);
            const HRESULT hr = dc->EndDraw();
            dc->SetTarget(nullptr);
            return ok && SUCCEEDED(hr);
        };

        const bool d1 = draw_gen(source.Get(), src_screen, win_px, 10);
        const uint64_t b1 = u_gen.FrostBakeCountForTest();
        const bool d2 = draw_gen(source.Get(), src_screen, win_px, 10); // same source_gen -> skip bake!
        const uint64_t b2 = u_gen.FrostBakeCountForTest();
        const bool d3 = draw_gen(source.Get(), src_screen, win_px, 11); // new source_gen -> rebake!
        const uint64_t b3 = u_gen.FrostBakeCountForTest();
        std::printf("FrostCache source_gen dedupe: bakes=%llu -> %llu -> %llu\n",
                    static_cast<unsigned long long>(b1),
                    static_cast<unsigned long long>(b2),
                    static_cast<unsigned long long>(b3));
        Check(d1 && d2 && d3 && b1 == 1 && b2 == 1 && b3 == 2,
              "FrostCache skips Scale+GaussianBlur when source_gen is unchanged and rebakes on increment");

        // Shrink test: bake on 800x480 (quarter 200x120), then TrimCaches(256, 160) shrinks allocation.
        constexpr UINT lw = 800, lh = 480;
        std::vector<uint32_t> big_px(lw * lh, PackBgra(60, 90, 140));
        auto big_props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        ComPtr<ID2D1Bitmap1> big_bmp;
        const bool big_created = SUCCEEDED(dc->CreateBitmap({lw, lh}, big_px.data(), 4 * lw, big_props, &big_bmp));
        const RECT big_scr{0, 0, static_cast<LONG>(lw), static_cast<LONG>(lh)};
        const bool d_big = big_created && draw_gen(big_bmp.Get(), big_scr, win_px, 12);
        const auto alloc_big = u_gen.FrostAllocSizeForTest();
        u_gen.TrimCaches(w, h); // 200*120 > 1.5 * 64*40 -> releases oversized frost_bmp_
        const auto alloc_trimmed = u_gen.FrostAllocSizeForTest();
        const bool d_small = draw_gen(source.Get(), src_screen, win_px, 13);
        const auto alloc_small = u_gen.FrostAllocSizeForTest();
        std::printf("FrostCache TrimCaches: big=%ux%u -> trimmed=%ux%u -> reallocated=%ux%u\n",
                    alloc_big.width, alloc_big.height,
                    alloc_trimmed.width, alloc_trimmed.height,
                    alloc_small.width, alloc_small.height);
        Check(d_big && alloc_big.width == 200 && alloc_big.height == 120 &&
              alloc_trimmed.width == 0 && alloc_trimmed.height == 0 &&
              d_small && alloc_small.width == 64 && alloc_small.height == 40,
              "FrostCache::TrimCaches shrinks oversized grow-only frost_bmp_ (>1.5x area) cleanly");
    }

    //    8e. WindowGlassLumaGrid::ComputeInkSignature() stability & instant dark<->bright flip detection
    //        + per-generation SampleZonePx cache equivalence.
    {
        pulse::ui::WindowGlassLumaGrid g_sig;
        g_sig.BeginFrame(1000, settings, false);
        g_sig.UpdateGridUniform(D2D1::ColorF(0.06f, 0.08f, 0.12f, 1.0f));
        g_sig.SetShellVeil(D2D1::ColorF(0.078f, 0.090f, 0.122f, 0.14f), 1.82f);
        const auto z_title1 = g_sig.SampleZonePx({0, 0, 256, 28}, win_px, false, pulse::ui::GlassZoneId::TitleTabBar);
        const auto z_title2 = g_sig.SampleZonePx({0, 0, 256, 28}, win_px, false, pulse::ui::GlassZoneId::TitleTabBar);
        const auto z_stateless1 = g_sig.SampleZonePx({10, 40, 90, 70}, win_px, false, -1);
        const auto z_stateless2 = g_sig.SampleZonePx({10, 40, 90, 70}, win_px, false, -1);
        Check(z_title1.light_ink == z_title2.light_ink &&
              z_title1.mean_luma == z_title2.mean_luma &&
              z_title1.recommended_veil_alpha == z_title2.recommended_veil_alpha &&
              z_stateless1.light_ink == z_stateless2.light_ink &&
              z_stateless1.recommended_veil_alpha == z_stateless2.recommended_veil_alpha,
              "SampleZonePx per-generation cache returns bit-identical metrics for tracked & stateless zones");

        const uint64_t sig_dark_0 = g_sig.ComputeInkSignature();

        // Steady dark video frame at t+100ms (new grid generation with identical dark pixels):
        // signature MUST remain identical so retained FG cache hits 100%!
        g_sig.BeginFrame(1100, settings, false);
        g_sig.UpdateGridUniform(D2D1::ColorF(0.06f, 0.08f, 0.12f, 1.0f));
        g_sig.SetShellVeil(D2D1::ColorF(0.078f, 0.090f, 0.122f, 0.14f), 1.82f);
        const uint64_t sig_dark_1 = g_sig.ComputeInkSignature();

        // Sudden bright white flash in video at t+600ms WITHOUT re-sampling TitleTabBar
        // (simulating retained-FG fast path after DrawLayers): signature MUST change immediately!
        g_sig.BeginFrame(1700, settings, false);
        g_sig.UpdateGridUniform(D2D1::ColorF(0.96f, 0.96f, 0.98f, 1.0f));
        g_sig.SetShellVeil(D2D1::ColorF(0.078f, 0.090f, 0.122f, 0.14f), 1.82f);
        const uint64_t sig_bright = g_sig.ComputeInkSignature();

        std::printf("ComputeInkSignature: dark0=0x%016llx dark1=0x%016llx bright=0x%016llx\n",
                    static_cast<unsigned long long>(sig_dark_0),
                    static_cast<unsigned long long>(sig_dark_1),
                    static_cast<unsigned long long>(sig_bright));
        Check(sig_dark_0 == sig_dark_1 && sig_bright != sig_dark_0,
              "ComputeInkSignature stays stable on steady frames and immediately invalidates on dark<->bright shift");
    }

    //    8f. WGC QPC UnderlayPacingGate: smooth 60fps & 30fps delivery, ZERO posted deadlocks,
    //        and deterministic deferred tail-frame wakeup.
    {
        auto simulate = [](unsigned rate) {
            pulse::ui::detail::UnderlayPacingGate gate{};
            gate.fps.store(rate, std::memory_order_relaxed);
            bool has_frame = false;
            bool has_pending = false;
            int64_t last_copy_us = 0;
            int64_t timer_due_us = -1;
            int64_t msg_due_us = -1;
            int delivered = 0;
            int deadlocks = 0;
            int64_t max_gap_us = 0;
            int64_t prev_deliver_us = -1;

            auto handle_action = [&](const pulse::ui::detail::UnderlayPacingGate::ArriveResult& r, int64_t t_us) {
                if (r.action == pulse::ui::detail::UnderlayPacingGate::ArriveAction::PostNow) {
                    if (msg_due_us < 0) msg_due_us = t_us + 1800; // realistic 1.8ms UI wake latency
                } else if (r.action == pulse::ui::detail::UnderlayPacingGate::ArriveAction::DeferTimer) {
                    const int64_t due = t_us + std::max<int64_t>(1000, r.defer_delay_us);
                    if (timer_due_us < 0 || due < timer_due_us) timer_due_us = due;
                }
            };

            auto run_ui_consume = [&](int64_t t_us) {
                msg_due_us = -1;
                int64_t defer_us = 0;
                const bool ok = gate.BeginConsume(t_us, has_frame, last_copy_us, has_pending, defer_us);
                if (gate.posted.load(std::memory_order_acquire)) ++deadlocks;
                if (!ok) {
                    if (defer_us > 0) {
                        const int64_t due = t_us + std::max<int64_t>(1000, defer_us);
                        if (timer_due_us < 0 || due < timer_due_us) timer_due_us = due;
                    }
                    return;
                }
                if (has_pending) {
                    has_pending = false;
                    has_frame = true;
                    last_copy_us = t_us;
                    gate.deferred_frame.store(false, std::memory_order_release);
                    ++delivered;
                    if (prev_deliver_us >= 0) {
                        max_gap_us = std::max(max_gap_us, t_us - prev_deliver_us);
                    }
                    prev_deliver_us = t_us;
                }
            };

            // 5.0 seconds of 60Hz VSync frames with +/-1.2ms jitter
            for (int f = 0; f < 300; ++f) {
                const int64_t jitter = ((f % 5) - 2) * 600; // -1.2ms..+1.2ms
                const int64_t frame_us = 100000LL + static_cast<int64_t>(f) * 16667LL + jitter;

                // Flush any timer or UI messages scheduled before this frame
                while ((timer_due_us >= 0 && timer_due_us <= frame_us) ||
                       (msg_due_us >= 0 && msg_due_us <= frame_us)) {
                    if (timer_due_us >= 0 && (msg_due_us < 0 || timer_due_us <= msg_due_us)) {
                        const int64_t t = timer_due_us;
                        timer_due_us = -1;
                        handle_action(gate.OnDeferredTimer(t), t);
                    } else {
                        run_ui_consume(msg_due_us);
                    }
                }

                has_pending = true;
                handle_action(gate.OnFrameArrived(frame_us, false), frame_us);
            }
            // Drain tail events after last frame
            while (timer_due_us >= 0 || msg_due_us >= 0) {
                if (timer_due_us >= 0 && (msg_due_us < 0 || timer_due_us <= msg_due_us)) {
                    const int64_t t = timer_due_us;
                    timer_due_us = -1;
                    handle_action(gate.OnDeferredTimer(t), t);
                } else {
                    run_ui_consume(msg_due_us);
                }
            }
            return std::tuple<int, int, int64_t, bool>{delivered, deadlocks, max_gap_us, has_pending};
        };

        const auto [del60, dl60, gap60, rem60] = simulate(60);
        const auto [del30, dl30, gap30, rem30] = simulate(30);
        std::printf("WGC QPC pacing (5s @ 60Hz src): rate60(del=%d/300 deadlocks=%d max_gap=%.2fms tail_rem=%d) "
                    "rate30(del=%d deadlocks=%d max_gap=%.2fms tail_rem=%d)\n",
                    del60, dl60, gap60 / 1000.0, rem60 ? 1 : 0,
                    del30, dl30, gap30 / 1000.0, rem30 ? 1 : 0);
        Check(del60 >= 295 && dl60 == 0 && gap60 < 22000 && !rem60,
              "WGC QPC pacing @ 60Hz delivers smooth ~60 FPS with 0 posted deadlocks and 0 dropped tail frames");
        Check(del30 >= 145 && del30 <= 170 && dl30 == 0 && gap30 < 40000 && !rem30,
              "WGC QPC pacing @ 30Hz delivers steady ~30 FPS with 0 posted deadlocks and 0 dropped tail frames");

        // Explicit adversarial early-return check: BeginConsume MUST ALWAYS clear `posted` first.
        pulse::ui::detail::UnderlayPacingGate adv{};
        adv.fps.store(60, std::memory_order_relaxed);
        adv.posted.store(true, std::memory_order_release);
        int64_t defer_us = 0;
        const bool consumed = adv.BeginConsume(105000, /*has_frame=*/true, /*last_copy_us=*/100000,
                                               /*has_pending_frame=*/true, defer_us);
        Check(!consumed && !adv.posted.load(std::memory_order_acquire) &&
              adv.deferred_frame.load(std::memory_order_acquire) && defer_us > 0,
              "Early-throttled BeginConsume always clears posted (zero deadlock) and arms deferred_frame");
    }

    std::printf("Total failures: %d\n", g_failures);
    return g_failures ? 1 : 0;
}
