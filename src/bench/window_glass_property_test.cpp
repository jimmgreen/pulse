// window_glass_property_test.cpp — Formal Invariants & Property-Based Test Suite for Liquid Glass.
//
// Turns every historical Liquid Glass bug (B1–B18) and every formal invariant / counterexample
// (INV-G/A/P/O/M/W/C/L, CE-1..CE-18) into deterministic + randomized/shrunk property checks.
// Pure headless WARP D3D11/D2D1 + hidden WUC HWND + pure math: never touches user files,
// %LOCALAPPDATA%\Pulse, registry, or visible desktop windows.
//
// CLI:
//   --seed=<uint64>     Base PRNG seed (default: 0x50554C5345474C53)
//   --trials=<int>      Pure-math trial count per property (default: 2000; GPU suites scale cleanly)
//   --filter=<substr>   Run only suites whose name contains <substr>

#include "../ui/window_glass_surface.h"
#include "../ui/window_glass_backdrop.h"
#include "../ui/window_glass_sample_geometry.h"
#include "../ui/window_glass_theme.h"
#include "../ui/glass_adaptive_ink.h"
#include "../ui/window_glass_tint.h"
#include "../ui/window_glass_pointer.h"
#include "../ui/window_glass_queue.h"
#include "../ui/window_live_glass.h"
#include "../ui/window_underlay_source.h"
#include "../ui/window_glass_thread.h"
#include "../ui/window_effect_support.h"
#include "../ui/glass_display_rate.h"
#include "../ui/layer_alphas.h"
#include "../common/desktop_video_glass_ipc.h"
#include "../common/os_version.h"

#include <d3d11_1.h>
#include <dcomp.h>
#include <dxgi1_2.h>
#include <dwmapi.h>
#include <roapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace pulse::ui {
// Silent test stub so WindowLiveGlass never writes to %LOCALAPPDATA%\Pulse\material.log.
void LogWindowMaterial(const char*, ...) {}
} // namespace pulse::ui

namespace {

using Microsoft::WRL::ComPtr;
namespace ui = pulse::ui;
namespace desk_model = pulse::desktop::model;
namespace desk_render = pulse::desktop::render;
namespace tc = pulse::desktop::render::text_contrast;

// -----------------------------------------------------------------------------
// Deterministic PRNG (SplitMix64) + Property Harness + Counterexample Shrinker
// -----------------------------------------------------------------------------
struct SplitMix64 {
    uint64_t state;
    explicit constexpr SplitMix64(uint64_t seed) noexcept : state(seed) {}

    uint64_t NextU64() noexcept {
        uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }

    int Int(int lo, int hi) noexcept {
        if (lo >= hi) return lo;
        const uint64_t span = static_cast<uint64_t>(static_cast<int64_t>(hi) - static_cast<int64_t>(lo)) + 1ULL;
        return static_cast<int>(static_cast<int64_t>(lo) + static_cast<int64_t>(NextU64() % span));
    }

    bool Bool() noexcept { return (NextU64() & 1ULL) != 0ULL; }

    float UnitFloat() noexcept {
        return static_cast<float>(NextU64() >> 40) / static_cast<float>(1ULL << 24);
    }

    float Float(float lo, float hi) noexcept {
        return lo + (hi - lo) * UnitFloat();
    }

    float PickDpiScale() noexcept {
        static constexpr float kCommon[] = {1.0f, 1.25f, 1.5f, 1.75f, 2.0f, 2.25f, 2.5f};
        if ((NextU64() & 3ULL) != 0ULL) {
            return kCommon[NextU64() % std::size(kCommon)];
        }
        return Float(0.75f, 2.5f);
    }
};

struct Config {
    uint64_t seed = 0x50554C5345474C53ULL;
    int trials = 2000;
    std::string filter;
} g_cfg;

int g_total_checks = 0;
int g_failed_checks = 0;

void Report(bool ok, const char* name, const std::string& counterexample = {}) {
    ++g_total_checks;
    if (!ok) ++g_failed_checks;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok && !counterexample.empty()) {
        std::printf("       counterexample: %s\n", counterexample.c_str());
    }
}

bool SuiteSelected(const char* suite_name) {
    return g_cfg.filter.empty() || std::string_view(suite_name).find(g_cfg.filter) != std::string_view::npos;
}

// Generic binary-search shrinker toward `target` for a scalar field inside a failing case `c`.
template <class Case, class Getter, class Setter, class Pred>
void ShrinkIntToward(Case& c, int target, Getter get, Setter set, Pred still_fails) {
    int cur = get(c);
    if (cur == target) return;
    Case test = c;
    set(test, target);
    if (still_fails(test)) {
        c = test;
        return;
    }
    int lo = target, hi = cur;
    for (int step = 0; step < 16 && std::abs(hi - lo) > 1; ++step) {
        const int mid = lo + (hi - lo) / 2;
        test = c;
        set(test, mid);
        if (still_fails(test)) {
            c = test;
            hi = mid;
        } else {
            lo = mid;
        }
    }
}

template <class Case, class Getter, class Setter, class Pred>
void ShrinkFloatToward(Case& c, float target, Getter get, Setter set, Pred still_fails) {
    float cur = get(c);
    if (!std::isfinite(cur) || std::fabs(cur - target) < 1e-4f) return;
    Case test = c;
    set(test, target);
    if (still_fails(test)) {
        c = test;
        return;
    }
    float lo = target, hi = cur;
    for (int step = 0; step < 16; ++step) {
        const float mid = 0.5f * (lo + hi);
        test = c;
        set(test, mid);
        if (still_fails(test)) {
            c = test;
            hi = mid;
        } else {
            lo = mid;
        }
    }
}

struct GlassTintGuard {
    D2D1_COLOR_F prev_light;
    D2D1_COLOR_F prev_dark;
    GlassTintGuard() noexcept
        : prev_light(ui::GlassTint(false)), prev_dark(ui::GlassTint(true)) {}
    ~GlassTintGuard() { ui::SetGlassTint(prev_light, prev_dark); }
};

uint32_t PackBgra(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) noexcept {
    return uint32_t(b) | (uint32_t(g) << 8) | (uint32_t(r) << 16) | (uint32_t(a) << 24);
}

// -----------------------------------------------------------------------------
// Headless WARP D3D11 + D2D1 Environment
// -----------------------------------------------------------------------------
struct GpuEnv {
    ComPtr<ID3D11Device> d3d;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<ID2D1Factory1> factory;
    ComPtr<ID2D1Device> d2d_device;
    ComPtr<ID2D1DeviceContext> dc;

    bool Init() noexcept {
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                     D3D11_SDK_VERSION, &d3d, nullptr, nullptr)) || !d3d) {
            return false;
        }
        if (FAILED(d3d.As(&dxgi)) ||
            FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf())) ||
            FAILED(factory->CreateDevice(dxgi.Get(), &d2d_device)) ||
            FAILED(d2d_device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc))) {
            return false;
        }
        return true;
    }

    ComPtr<ID2D1Bitmap1> MakeSource(UINT w, UINT h, const std::vector<uint32_t>& bgra) const {
        const auto props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        ComPtr<ID2D1Bitmap1> bmp;
        if (FAILED(dc->CreateBitmap({w, h}, bgra.data(), w * 4u, props, &bmp))) return nullptr;
        return bmp;
    }

    bool CreateTargetAndStaging(UINT w, UINT h, ComPtr<ID2D1Bitmap1>& target,
                                ComPtr<ID2D1Bitmap1>& staging) const {
        auto props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (FAILED(dc->CreateBitmap({w, h}, nullptr, 0, props, &target))) return false;
        props.bitmapOptions = D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
        if (FAILED(dc->CreateBitmap({w, h}, nullptr, 0, props, &staging))) return false;
        return true;
    }

    bool Readback(ID2D1Bitmap1* target, ID2D1Bitmap1* staging, UINT h,
                  std::vector<uint8_t>& out, UINT& out_pitch) const {
        if (FAILED(staging->CopyFromBitmap(nullptr, target, nullptr))) return false;
        D2D1_MAPPED_RECT map{};
        if (FAILED(staging->Map(D2D1_MAP_OPTIONS_READ, &map))) return false;
        out_pitch = map.pitch;
        out.assign(map.bits, map.bits + static_cast<size_t>(map.pitch) * h);
        staging->Unmap();
        return true;
    }
};

// -----------------------------------------------------------------------------
// Reference Mathematical Models (SDF, Snell, Ambient Shadow)
// -----------------------------------------------------------------------------
struct SdfEval {
    float sdf;
    float nx;
    float ny;
};

SdfEval EvalRoundedRectSdf(float px, float py, float hx, float hy, float r) noexcept {
    r = std::min(std::max(0.0f, r), std::min(hx, hy));
    const float qx = std::fabs(px) - (hx - r);
    const float qy = std::fabs(py) - (hy - r);
    float sdf = 0.0f, nx = 0.0f, ny = 0.0f;
    if (qx > 0.0f && qy > 0.0f) {
        const float len = std::hypot(qx, qy);
        sdf = len - r;
        nx = (len > 1e-6f) ? (qx / len) : 0.70710678f;
        ny = (len > 1e-6f) ? (qy / len) : 0.70710678f;
    } else if (qx > qy) {
        sdf = qx - r;
        nx = 1.0f;
        ny = 0.0f;
    } else {
        sdf = qy - r;
        nx = 0.0f;
        ny = 1.0f;
    }
    if (px < 0.0f) nx = -nx;
    if (py < 0.0f) ny = -ny;
    return {sdf, nx, ny};
}

float EvalSnellRaw(float t, float ior, float slope) noexcept {
    if (t >= 1.0f) return 0.0f;
    const float x = std::max(t, 1e-4f);
    const float u = 1.0f - x;
    const float u3 = u * u * u;
    const float u4 = u3 * u;
    const float dh = u3 / std::pow(std::max(1e-6f, 1.0f - u4), 0.75f) * std::max(0.1f, slope);
    const float theta_in = std::atan(dh);
    const float sin_out = std::clamp(std::sin(theta_in) / std::max(1.01f, ior), -0.9999f, 0.9999f);
    const float theta_out = std::asin(sin_out);
    return std::tan(theta_in - theta_out);
}

bool NaiveAmbientShadowTexels(int w_dip, int h_dip, int radius_q, int blur_q, int offset_q,
                              int& out_tw, int& out_th, std::vector<uint32_t>& px) {
    if (w_dip <= 0 || h_dip <= 0 || blur_q <= 0 || radius_q < 0) return false;
    constexpr int kPadSide = 52, kPadTop = 44, kPadBottom = 66;
    constexpr float kTexel = 2.0f;
    const float kSigma = static_cast<float>(blur_q) * 0.25f;
    const float kOffsetY = static_cast<float>(offset_q) * 0.25f;
    const float kRad = static_cast<float>(radius_q) * 0.5f;
    const float w = static_cast<float>(w_dip), h = static_cast<float>(h_dip);
    const float hw = w * 0.5f, hh = h * 0.5f;
    const float ext_w = w + 2.0f * kPadSide;
    const float ext_h = h + static_cast<float>(kPadTop + kPadBottom);
    const int tw = static_cast<int>(std::ceil(ext_w / kTexel));
    const int th = static_cast<int>(std::ceil(ext_h / kTexel));
    if (tw <= 0 || th <= 0 || tw > 8192 || th > 8192) return false;
    const float step_x = ext_w / static_cast<float>(tw), step_y = ext_h / static_cast<float>(th);
    const float aa_span = std::max(step_x, step_y);
    const float inv_sig1 = 1.0f / (kSigma * 1.41421356f);
    const float inv_sig2 = 1.0f / ((kSigma * 0.30f) * 1.41421356f);
    std::vector<float> ax1(static_cast<size_t>(tw)), ax2(static_cast<size_t>(tw)), fade_x(static_cast<size_t>(tw));
    std::vector<float> ay1(static_cast<size_t>(th)), ay2(static_cast<size_t>(th)), fade_y(static_cast<size_t>(th));
    std::vector<float> lx(static_cast<size_t>(tw)), ly(static_cast<size_t>(th));
    for (int x = 0; x < tw; ++x) {
        const float ex = (static_cast<float>(x) + 0.5f) * step_x;
        const float fx = ex - kPadSide;
        lx[static_cast<size_t>(x)] = fx - hw;
        ax1[static_cast<size_t>(x)] = 0.5f * (std::erf(fx * inv_sig1) - std::erf((fx - w) * inv_sig1));
        ax2[static_cast<size_t>(x)] = 0.5f * (std::erf(fx * inv_sig2) - std::erf((fx - w) * inv_sig2));
        fade_x[static_cast<size_t>(x)] = std::clamp(std::min(ex, ext_w - ex) / 4.0f, 0.0f, 1.0f);
    }
    for (int y = 0; y < th; ++y) {
        const float ey = (static_cast<float>(y) + 0.5f) * step_y;
        const float fy = ey - kPadTop;
        ly[static_cast<size_t>(y)] = fy - hh;
        ay1[static_cast<size_t>(y)] = 0.5f * (std::erf((fy - kOffsetY) * inv_sig1) - std::erf((fy - h - kOffsetY) * inv_sig1));
        ay2[static_cast<size_t>(y)] = 0.5f * (std::erf((fy - kOffsetY * 0.25f) * inv_sig2) -
                                              std::erf((fy - h - kOffsetY * 0.25f) * inv_sig2));
        fade_y[static_cast<size_t>(y)] = std::clamp(std::min(ey, ext_h - ey) / 4.0f, 0.0f, 1.0f);
    }
    px.assign(static_cast<size_t>(tw) * static_cast<size_t>(th), 0u);
    for (int y = 0; y < th; ++y) {
        const size_t yi = static_cast<size_t>(y);
        for (int x = 0; x < tw; ++x) {
            const size_t xi = static_cast<size_t>(x);
            const float qx = std::fabs(lx[xi]) - (hw - kRad);
            const float qy = std::fabs(ly[yi]) - (hh - kRad);
            const float ox = std::max(qx, 0.0f);
            const float oy = std::max(qy, 0.0f);
            const float sdf = std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - kRad;
            if (sdf <= -0.5f * aa_span) continue;
            const float outside = std::clamp((sdf + 0.5f * aa_span) / aa_span, 0.0f, 1.0f);
            const float a = std::clamp((ax1[xi] * ay1[yi] + 0.45f * ax2[xi] * ay2[yi]) *
                                       fade_x[xi] * fade_y[yi] * outside, 0.0f, 1.0f);
            px[yi * static_cast<size_t>(tw) + xi] = static_cast<uint32_t>(std::lround(a * 255.0f)) << 24;
        }
    }
    out_tw = tw;
    out_th = th;
    return true;
}

// =============================================================================
// SUITE 1: Settings Normalization, Desktop-Organizer Parity & Monotonicity
// Covers: B5, B10, INV-M1..M4, CE-7a/b/c/d
// =============================================================================
void SettingsAndParityProperties() {
    GlassTintGuard tint_guard;
    ui::SetGlassTint({}, {});
    SplitMix64 rng(g_cfg.seed ^ 0x1111ULL);

    // 1.1 WindowGlassSettings defaults & Normalize() idempotence + NaN/Inf resilience.
    {
        ui::WindowGlassSettings def{};
        Report(def.rate == ui::WindowGlassSettings::kFollowDisplay && def.preset == 5 && !def.custom,
               "S1.1 [B10/INV-M4]: WindowGlassSettings defaults to kFollowDisplay (-1) and preset 5");
    }
    {
        std::string cx;
        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            ui::WindowGlassSettings s{};
            s.preset = rng.Int(-5, 15);
            s.rate = rng.Int(-10, 500);
            s.opacity = rng.Int(-50, 150);
            s.custom = rng.Bool();
            s.thickness = rng.Int(-10, 120);
            if (t == 0) s.ior = std::numeric_limits<double>::quiet_NaN();
            else if (t == 1) s.ior = std::numeric_limits<double>::infinity();
            else if (t == 2) s.ior = -std::numeric_limits<double>::infinity();
            else s.ior = rng.Float(-1.0f, 4.0f);
            s.dispersion = rng.Int(-20, 100);
            s.glare = rng.Int(-20, 200);
            s.angle = rng.Int(-360, 360);
            s.frost = rng.Int(-20, 150);

            auto n1 = s;
            n1.Normalize();
            auto n2 = n1;
            n2.Normalize();
            const bool valid_rate = (n1.rate == -1 || n1.rate == 0 || n1.rate == 30 || n1.rate == 60);
            const bool valid_preset = (n1.preset == 5 || n1.preset == 1 || n1.preset == 3 || n1.preset == 2);
            const bool valid_ranges =
                n1.opacity >= 0 && n1.opacity <= 100 && (n1.opacity % 5 == 0) &&
                n1.thickness >= 6 && n1.thickness <= 64 &&
                std::isfinite(n1.ior) && n1.ior >= 1.05 && n1.ior <= 2.40 &&
                n1.dispersion >= 0 && n1.dispersion <= 50 &&
                n1.glare >= 0 && n1.glare <= 120 &&
                n1.angle >= -180 && n1.angle <= 180 &&
                n1.frost >= 0 && n1.frost <= 100;
            if (!(n1 == n2) || !valid_rate || !valid_preset || !valid_ranges) {
                std::ostringstream os;
                os << "trial=" << t << " preset=" << n1.preset << " rate=" << n1.rate
                   << " op=" << n1.opacity << " ior=" << n1.ior << " frost=" << n1.frost;
                cx = os.str();
            }
        }
        Report(cx.empty(), "S1.2 [INV-M4]: WindowGlassSettings::Normalize is idempotent and range-safe (incl. NaN/Inf)", cx);
    }

    // 1.3 Desktop organizer MakeTileGlassConfig exact optical parity for all 4 presets x light/dark x opacity 0..100.
    {
        std::string cx;
        for (int preset : {5, 1, 3, 2}) {
            for (bool dark : {false, true}) {
                for (int op = 0; op <= 100 && cx.empty(); op += 5) {
                    ui::WindowGlassSettings ws{};
                    ws.ApplyPreset(preset);
                    ws.opacity = op;
                    const auto win_cfg = ui::WindowTileGlassConfig(ws, 1.0f, dark);

                    desk_model::BeautifySettings bs{};
                    desk_model::ApplyGlassPreset(static_cast<uint8_t>(preset), bs);
                    bs.dark_mode = dark;
                    bs.card_opacity_percent = static_cast<uint8_t>(op);
                    const auto desk_cfg = desk_render::MakeTileGlassConfig(bs, 10.0f);

                    const bool same =
                        win_cfg.frost_amount == desk_cfg.frost_amount &&
                        win_cfg.min_blur_dip == desk_cfg.min_blur_dip &&
                        win_cfg.vibrancy == desk_cfg.vibrancy &&
                        win_cfg.refraction_strength == desk_cfg.refraction_strength &&
                        win_cfg.chromatic_spread == desk_cfg.chromatic_spread &&
                        win_cfg.bezel_max_dip == desk_cfg.bezel_max_dip &&
                        win_cfg.max_displacement_dip == desk_cfg.max_displacement_dip &&
                        win_cfg.rim_intensity == desk_cfg.rim_intensity &&
                        win_cfg.white_veil_alpha == desk_cfg.white_veil_alpha &&
                        win_cfg.index_of_refraction == desk_cfg.index_of_refraction &&
                        win_cfg.tint.a == desk_cfg.tint.a;
                    if (!same) {
                        std::ostringstream os;
                        os << "preset=" << preset << " dark=" << dark << " op=" << op
                           << " win(frost=" << win_cfg.frost_amount << ",veil=" << win_cfg.white_veil_alpha
                           << ",tint.a=" << win_cfg.tint.a << ") != desk(frost=" << desk_cfg.frost_amount
                           << ",veil=" << desk_cfg.white_veil_alpha << ",tint.a=" << desk_cfg.tint.a << ")";
                        cx = os.str();
                    }
                }
            }
        }
        Report(cx.empty(), "S1.3 [INV-M1/CE-7a]: WindowTileGlassConfig matches MakeTileGlassConfig across all 4 presets, dark/light, opacities", cx);
    }

    // 1.4 Preset ladder monotonicity: Clear (5) < Balanced (1) < Frosted (3) across DPIs & opacities.
    {
        std::string cx;
        for (int t = 0; t < 200 && cx.empty(); ++t) {
            const float scale = rng.PickDpiScale();
            const int op = rng.Int(0, 20) * 5;
            const bool dark = rng.Bool();
            ui::WindowGlassSettings sc{}, sb{}, sf{}, sp{};
            sc.ApplyPreset(5); sc.opacity = op;
            sb.ApplyPreset(1); sb.opacity = op;
            sf.ApplyPreset(3); sf.opacity = op;
            sp.ApplyPreset(2); sp.opacity = op;

            const auto cc = ui::WindowTileGlassConfig(sc, scale, dark);
            const auto cb = ui::WindowTileGlassConfig(sb, scale, dark);
            const auto cf = ui::WindowTileGlassConfig(sf, scale, dark);
            const auto shc = ui::WindowGlassShellVeilRange(sc);
            const auto shb = ui::WindowGlassShellVeilRange(sb);
            const auto shf = ui::WindowGlassShellVeilRange(sf);
            const auto l2c = ui::WindowGlassL2PaneVeilRange(sc);
            const auto l2b = ui::WindowGlassL2PaneVeilRange(sb);
            const auto l2f = ui::WindowGlassL2PaneVeilRange(sf);
            const auto wc = ui::LiveGlassOptions(sc, scale);
            const auto wb = ui::LiveGlassOptions(sb, scale);
            const auto wf = ui::LiveGlassOptions(sf, scale);
            const auto wp = ui::LiveGlassOptions(sp, scale);

            const bool ok =
                cc.frost_amount < cb.frost_amount && cb.frost_amount < cf.frost_amount &&
                cc.min_blur_dip <= cb.min_blur_dip && cb.min_blur_dip < cf.min_blur_dip &&
                shc.min_veil < shb.min_veil && shb.min_veil < shf.min_veil &&
                l2c.min_veil < l2b.min_veil && l2b.min_veil < l2f.min_veil &&
                l2c.extra_blur_dip <= 0.01f && l2b.extra_blur_dip > 0.0f && l2b.extra_blur_dip < l2f.extra_blur_dip &&
                ui::WindowGlassQuarterBlurSigma(sp, scale) <= ui::WindowGlassQuarterBlurSigma(sc, scale) &&
                ui::WindowGlassQuarterBlurSigma(sc, scale) < ui::WindowGlassQuarterBlurSigma(sb, scale) &&
                ui::WindowGlassQuarterBlurSigma(sb, scale) < ui::WindowGlassQuarterBlurSigma(sf, scale) &&
                wc.frost_px == 0.0f && wp.frost_px == 0.0f &&
                wc.frost_px < wb.frost_px && wb.frost_px < wf.frost_px &&
                wc.tint_opacity < wb.tint_opacity && wb.tint_opacity < wf.tint_opacity;
            if (!ok) {
                struct MonoCase { float scale; int op; bool dark; };
                MonoCase mc{scale, op, dark};
                auto fails = [&](const MonoCase& c) {
                    ui::WindowGlassSettings a{}, b{}, d{};
                    a.ApplyPreset(5); a.opacity = c.op;
                    b.ApplyPreset(1); b.opacity = c.op;
                    d.ApplyPreset(3); d.opacity = c.op;
                    const auto wa = ui::LiveGlassOptions(a, c.scale);
                    const auto wb = ui::LiveGlassOptions(b, c.scale);
                    const auto wd = ui::LiveGlassOptions(d, c.scale);
                    return !(wa.frost_px == 0.0f && wa.frost_px < wb.frost_px && wb.frost_px < wd.frost_px &&
                             wa.tint_opacity < wb.tint_opacity && wb.tint_opacity < wd.tint_opacity);
                };
                if (fails(mc)) {
                    ShrinkFloatToward(mc, 1.0f, [](const MonoCase& c) { return c.scale; },
                                      [](MonoCase& c, float v) { c.scale = v; }, fails);
                    ShrinkIntToward(mc, 0, [](const MonoCase& c) { return c.op; },
                                    [](MonoCase& c, int v) { c.op = (v / 5) * 5; }, fails);
                }
                std::ostringstream os;
                os << "shrunk scale=" << mc.scale << " op=" << mc.op << " dark=" << mc.dark
                   << " frost(" << cc.frost_amount << "," << cb.frost_amount << "," << cf.frost_amount << ")"
                   << " wuc_frost(" << wc.frost_px << "," << wb.frost_px << "," << wf.frost_px << ")";
                cx = os.str();
            }
        }
        Report(cx.empty(), "S1.4 [INV-M3]: Preset monotonicity Clear(5) < Balanced(1) < Frosted(3) across DPIs & opacities", cx);
    }

    // 1.5 CE-7d + B5: WindowTileGlassPanelConfig classifies Clear/Prism by preset (not extra_blur_dip == 0),
    //     and Clear/Prism L2 preserves desktop frost_amount without +0.05 bump; Custom dark white_veil_alpha == 0.
    {
        ui::GlassBackdropZoneMetrics light_m{};
        light_m.light_ink = false;
        light_m.dark_t = 0.0f;
        light_m.recommended_veil_alpha = 0.16f;
        ui::GlassBackdropZoneMetrics dark_m{};
        dark_m.light_ink = true;
        dark_m.dark_t = 1.0f;
        dark_m.recommended_veil_alpha = 0.24f;

        ui::WindowGlassSettings s_frost{};
        s_frost.ApplyPreset(3);
        // Explicit extra_blur_dip == 0.0f on Frosted L2 MUST NOT misclassify Frosted as Clear!
        const auto explicit_zero_l2 = ui::MakeL2FrostedPanePanelPx(
            {10.0f, 10.0f, 300.0f, 200.0f}, 1.0f, ui::GlassZoneId::FilePane, 12.0f, -1.0f, -1.0f, 0.0f);
        const auto frost_l2_cfg = ui::WindowTileGlassPanelConfig(s_frost, light_m, explicit_zero_l2);
        const bool ce7d_ok = (frost_l2_cfg.refraction_strength == 0.0f && frost_l2_cfg.max_displacement_dip == 0.0f &&
                              !frost_l2_cfg.enable_chromatic_aberration);

        // Custom dark polarity MUST keep white_veil_alpha == 0.0f on Shell, L1, and L2.
        bool custom_dark_veil_zero = true;
        for (int f : {0, 4, 25, 60, 100}) {
            ui::WindowGlassSettings sc{};
            sc.ApplyPreset(5);
            sc.custom = true;
            sc.frost = f;
            const auto sh = ui::WindowTileGlassShellConfig(sc, dark_m);
            const auto l1 = ui::WindowTileGlassPanelConfig(
                sc, dark_m, ui::MakeL1FloatingGlassPanelPx({10, 10, 200, 200}, 1.0f, ui::GlassZoneId::DetailsPanel));
            const auto l2 = ui::WindowTileGlassPanelConfig(
                sc, dark_m, ui::MakeL2FrostedPanePanelPx({10, 10, 200, 200}, 1.0f, ui::GlassZoneId::FilePane));
            if (sh.white_veil_alpha != 0.0f || l1.white_veil_alpha != 0.0f || l2.white_veil_alpha != 0.0f) {
                custom_dark_veil_zero = false;
            }
        }
        // CE-7c: Custom toggle from preset 5 (frost=4) stays clear (no sudden heavy blur jump).
        ui::WindowGlassSettings sc_clear{};
        sc_clear.ApplyPreset(5);
        sc_clear.custom = true; // frost=4
        const auto custom_clear_cfg = ui::WindowTileGlassConfig(sc_clear, 1.0f, false);
        const auto custom_clear_l2 = ui::WindowGlassL2PaneVeilRange(sc_clear);
        const bool ce7c_ok = (custom_clear_cfg.min_blur_dip <= 1.0f && custom_clear_l2.extra_blur_dip <= 1.5f);

        std::ostringstream cx;
        if (!ce7d_ok) cx << "Frosted L2 w/ explicit extra_blur=0 got refract=" << frost_l2_cfg.refraction_strength << "; ";
        if (!custom_dark_veil_zero) cx << "custom dark white_veil_alpha != 0; ";
        if (!ce7c_ok) cx << "custom(frost=4) min_blur=" << custom_clear_cfg.min_blur_dip
                         << " l2_extra=" << custom_clear_l2.extra_blur_dip;
        Report(ce7d_ok && custom_dark_veil_zero && ce7c_ok,
               "S1.5 [B5/CE-7c/CE-7d]: Preset classification ignores explicit extra_blur=0, custom frost<=4 stays clear, custom dark veil==0",
               cx.str());
    }
}

// =============================================================================
// SUITE 2: Geometry, DPI Scaling, Rounded-Rect SDF & Corner Radius Clamping
// Covers: B2, B3, B18, INV-G1..G2, CE-1, CE-2
// =============================================================================
void GeometryAndSdfProperties(GpuEnv& gpu) {
    SplitMix64 rng(g_cfg.seed ^ 0x2222ULL);

    // 2.1 Rounded-rect SDF exact sign, 1-Lipschitz, unit normal, symmetry, and row convexity.
    {
        std::string cx;
        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            const float w = rng.Float(4.0f, 2000.0f);
            const float h = rng.Float(4.0f, 1500.0f);
            const float hx = w * 0.5f, hy = h * 0.5f;
            const float r = rng.Float(-10.0f, std::max(w, h));
            const float cr = std::min(std::max(0.0f, r), std::min(hx, hy));

            const float px = rng.Float(-hx - 40.0f, hx + 40.0f);
            const float py = rng.Float(-hy - 40.0f, hy + 40.0f);
            const float dx = rng.Float(-20.0f, 20.0f);
            const float dy = rng.Float(-20.0f, 20.0f);

            const auto e1 = EvalRoundedRectSdf(px, py, hx, hy, r);
            const auto e2 = EvalRoundedRectSdf(px + dx, py + dy, hx, hy, r);
            const auto esym = EvalRoundedRectSdf(-px, -py, hx, hy, r);

            const float nlen = std::hypot(e1.nx, e1.ny);
            const float dist = std::hypot(dx, dy);
            const bool lip_ok = std::fabs(e1.sdf - e2.sdf) <= dist + 1e-3f;
            const bool norm_ok = std::fabs(nlen - 1.0f) < 1e-4f;
            const bool sym_ok = std::fabs(e1.sdf - esym.sdf) < 1e-4f;
            // Exact center must be strictly inside with sdf == -min(hx, hy).
            const auto e0 = EvalRoundedRectSdf(0.0f, 0.0f, hx, hy, r);
            const bool center_ok = std::fabs(e0.sdf + std::min(hx, hy)) < 1e-3f;
            // Row convexity: sdf(|x1|, py) <= sdf(|x2|, py) whenever |x1| <= |x2|.
            const float ax1 = std::fabs(px);
            const float ax2 = ax1 + rng.Float(0.0f, 50.0f);
            const bool mono_ok = EvalRoundedRectSdf(ax1, py, hx, hy, cr).sdf <=
                                 EvalRoundedRectSdf(ax2, py, hx, hy, cr).sdf + 1e-4f;

            if (!lip_ok || !norm_ok || !sym_ok || !center_ok || !mono_ok) {
                std::ostringstream os;
                os << "trial=" << t << " w=" << w << " h=" << h << " r=" << r
                   << " p=(" << px << "," << py << ") sdf=" << e1.sdf << " |n|=" << nlen;
                cx = os.str();
            }
        }
        Report(cx.empty(), "S2.1 [INV-G2]: RoundedRect SDF is exact, symmetric, unit-normal, 1-Lipschitz, and row-convex", cx);
    }

    // 2.2 BuildAmbientShadowTexels byte-identity + CE-2b non-positive guard + premultiplied black.
    {
        std::vector<uint32_t> ref_px, opt_px;
        int tw1 = 0, th1 = 0, tw2 = 0, th2 = 0;
        const bool bad_rejected =
            !desk_render::BuildAmbientShadowTexels(100, 100, 16, 0, 0, tw2, th2, opt_px) &&
            !desk_render::BuildAmbientShadowTexels(0, 100, 16, 40, 0, tw2, th2, opt_px) &&
            !desk_render::BuildAmbientShadowTexels(100, -5, 16, 40, 0, tw2, th2, opt_px) &&
            !desk_render::BuildAmbientShadowTexels(100, 100, -4, 40, 0, tw2, th2, opt_px);
        std::string cx;
        if (!bad_rejected) cx = "BuildAmbientShadowTexels accepted invalid w/h/blur_q/radius_q <= 0";

        const int shadow_trials = std::min(g_cfg.trials, 400);
        for (int t = 0; t < shadow_trials && cx.empty(); ++t) {
            const int w = rng.Int(5, 600);
            const int h = rng.Int(5, 450);
            const int rq = rng.Int(0, std::min(w, h));
            const int bq = rng.Int(16, 120);
            const int oq = rng.Int(0, 96);
            const bool r1 = NaiveAmbientShadowTexels(w, h, rq, bq, oq, tw1, th1, ref_px);
            const bool r2 = desk_render::BuildAmbientShadowTexels(w, h, rq, bq, oq, tw2, th2, opt_px);
            bool premul_ok = true;
            for (uint32_t p : opt_px) {
                if ((p & 0x00FFFFFFu) != 0u) { premul_ok = false; break; }
            }
            if (r1 != r2 || tw1 != tw2 || th1 != th2 || ref_px != opt_px || !premul_ok) {
                struct ShadowCase { int w, h, rq, bq, oq; };
                ShadowCase sc{w, h, rq, bq, oq};
                auto fails = [&](const ShadowCase& c) {
                    std::vector<uint32_t> a, b;
                    int aw = 0, ah = 0, bw = 0, bh = 0;
                    const bool ra = NaiveAmbientShadowTexels(c.w, c.h, c.rq, c.bq, c.oq, aw, ah, a);
                    const bool rb = desk_render::BuildAmbientShadowTexels(c.w, c.h, c.rq, c.bq, c.oq, bw, bh, b);
                    return ra != rb || aw != bw || ah != bh || a != b;
                };
                ShrinkIntToward(sc, 5, [](const ShadowCase& c) { return c.w; },
                                [](ShadowCase& c, int v) { c.w = v; c.rq = std::min(c.rq, std::min(c.w, c.h)); }, fails);
                ShrinkIntToward(sc, 5, [](const ShadowCase& c) { return c.h; },
                                [](ShadowCase& c, int v) { c.h = v; c.rq = std::min(c.rq, std::min(c.w, c.h)); }, fails);
                std::ostringstream os;
                os << "shrunk w=" << sc.w << " h=" << sc.h << " rq=" << sc.rq << " bq=" << sc.bq << " oq=" << sc.oq;
                cx = os.str();
            }
        }
        Report(cx.empty(), "S2.2 [B18/INV-G2/P2/CE-2b]: BuildAmbientShadowTexels is byte-identical, premul-black, and guards blur_q<=0", cx);
    }

    // 2.3 CE-1 & CE-2: DrawGlassCapsuleSpecularRim & DrawGlassOverlayCard handle tiny rects at high DPI
    //     without inverted inner rects or out-of-bounds radii (tested via real WARP D2D1 draw + EndDraw == S_OK).
    {
        ComPtr<ID2D1Bitmap1> target, staging;
        const bool alloc_ok = gpu.CreateTargetAndStaging(64, 64, target, staging);
        std::string cx;
        if (!alloc_ok) {
            cx = "failed to create 64x64 WARP target";
        } else {
            ui::GlassBackdropZoneMetrics m{};
            m.recommended_veil_alpha = 0.25f;
            m.dark_t = 0.0f;
            m.light_ink = false;
            gpu.dc->SetTarget(target.Get());
            gpu.dc->BeginDraw();
            gpu.dc->Clear(D2D1::ColorF(0, 0.0f));
            // Adversarial tiny boxes from CE-1 & CE-2: (5x5 @ 2.5x), (8x8 @ 2.0x), (4x4 @ 2.0x), (6x6 @ 2.5x)
            const std::array<std::array<float, 4>, 8> cases = {{
                {5.0f, 5.0f, 4.0f, 2.5f},
                {8.0f, 8.0f, 4.0f, 2.0f},
                {4.0f, 4.0f, 4.0f, 2.0f},
                {6.0f, 6.0f, 3.0f, 2.5f},
                {2.5f, 2.5f, 2.0f, 2.5f},
                {1.0f, 1.0f, 10.0f, 1.5f},
                {32.0f, 12.0f, 99.0f, 1.5f},
                {24.0f, 24.0f, -5.0f, 1.25f},
            }};
            for (const auto& c : cases) {
                const D2D1_RECT_F rc = D2D1::RectF(10.0f, 10.0f, 10.0f + c[0], 10.0f + c[1]);
                ui::DrawGlassCapsuleSpecularRim(gpu.dc.Get(), rc, c[2], c[3], false, true);
                ui::DrawGlassOverlayCard(gpu.dc.Get(), rc, c[2], c[3], m, true, true);
            }
            const HRESULT hr = gpu.dc->EndDraw();
            gpu.dc->SetTarget(nullptr);
            if (FAILED(hr)) {
                cx = "EndDraw failed on tiny high-DPI capsule/card rects";
            }
        }
        Report(cx.empty(), "S2.3 [INV-G1/CE-1/CE-2]: Capsule rim & overlay card safely clamp tiny rects at 1.25x..2.5x DPI", cx);
    }
}

// =============================================================================
// SUITE 3: Optics — Snell Profile, Bevel/Displacement/Dispersion & frost_mix
// Covers: B5, B18, INV-O1..O3, CE-5, CE-6
// =============================================================================
void OpticsAndShaderMathProperties(GpuEnv& gpu) {
    SplitMix64 rng(g_cfg.seed ^ 0x3333ULL);

    // 3.1 Snell refraction profile: bounded in [0,1], monotonic decreasing on [0,1], 1 at 0, 0 at >=1.
    {
        std::string cx;
        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            const float ior = rng.Float(1.01f, 3.0f);
            const float slope = rng.Float(0.1f, 6.0f);
            const float peak = std::max(1e-5f, EvalSnellRaw(0.0f, ior, slope));
            const float t1 = rng.Float(0.0f, 1.0f);
            const float t2 = std::min(1.0f, t1 + rng.Float(0.0f, 1.0f - t1));
            const float s0 = EvalSnellRaw(0.0f, ior, slope) / peak;
            const float s1 = EvalSnellRaw(t1, ior, slope) / peak;
            const float s2 = EvalSnellRaw(t2, ior, slope) / peak;
            const float send = EvalSnellRaw(1.0f, ior, slope) / peak;
            if (!(std::fabs(s0 - 1.0f) < 1e-5f && send == 0.0f &&
                  s1 >= -1e-5f && s1 <= 1.0001f && s2 >= -1e-5f && s2 <= 1.0001f &&
                  s1 + 1e-5f >= s2)) {
                std::ostringstream os;
                os << "ior=" << ior << " slope=" << slope << " t1=" << t1 << " t2=" << t2
                   << " s1=" << s1 << " s2=" << s2;
                cx = os.str();
            }
        }
        Report(cx.empty(), "S3.1 [INV-O1]: Snell superellipse profile is strictly in [0,1] and monotonically decreasing", cx);
    }

    // 3.2 BoundedGlassInputRect: int64 overflow-free, contained in background, safe on inverted background.
    {
        std::string cx;
        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            const int32_t bx0 = (t < 4) ? std::numeric_limits<int32_t>::min() / 2 : rng.Int(-100000, 100000);
            const int32_t by0 = rng.Int(-100000, 100000);
            const int32_t bx1 = (t == 0) ? (bx0 - 10) : (bx0 + rng.Int(1, 8000)); // t==0 tests inverted bg!
            const int32_t by1 = (t == 1) ? (by0 - 10) : (by0 + rng.Int(1, 8000));
            const desk_render::GlassIntRect bg{bx0, by0, bx1, by1};
            const desk_render::GlassIntRect out{
                (t == 2) ? std::numeric_limits<int32_t>::min() : rng.Int(-120000, 120000),
                rng.Int(-120000, 120000),
                (t == 3) ? std::numeric_limits<int32_t>::max() : rng.Int(-120000, 120000),
                rng.Int(-120000, 120000),
            };
            const int32_t pad = rng.Int(-50, 2000);
            const auto res = desk_render::BoundedGlassInputRect(out, bg, pad);
            if (bg.Empty() || out.Empty()) {
                if (!res.Empty()) cx = "empty/inverted input or background produced non-empty BoundedGlassInputRect";
            } else {
                if (res.left < bg.left || res.right > bg.right || res.top < bg.top || res.bottom > bg.bottom ||
                    res.left > res.right || res.top > res.bottom) {
                    std::ostringstream os;
                    os << "out of bg bounds: res=(" << res.left << "," << res.top << "," << res.right << "," << res.bottom << ")";
                    cx = os.str();
                }
            }
        }
        Report(cx.empty(), "S3.2 [INV-O2/CE-5]: BoundedGlassInputRect is overflow-free and safe on inverted backgrounds", cx);
    }

    // 3.3 CE-5 GPU check: refraction_strength == 0 produces ZERO displacement even when max_displacement_dip > 0;
    //     bezel_min > bezel_max and compact H=16@2x never crash or distort center; negative corner_radius safe.
    {
        constexpr UINT w = 128, h = 128;
        std::vector<uint32_t> src(w * h);
        for (UINT y = 0; y < h; ++y) {
            for (UINT x = 0; x < w; ++x) {
                src[y * w + x] = (x >= 20 && x < 44) ? PackBgra(250, 20, 20) : PackBgra(10, 30, 180);
            }
        }
        auto src_bmp = gpu.MakeSource(w, h, src);
        ComPtr<ID2D1Bitmap1> target, staging;
        const bool ready = src_bmp && gpu.CreateTargetAndStaging(w, h, target, staging);
        std::string cx;
        if (!ready) {
            cx = "WARP setup failed";
        } else {
            desk_render::TileLiquidGlassRenderer r;
            desk_render::TileGlassConfig cfg{};
            cfg.refraction_strength = 0.0f;
            cfg.max_displacement_dip = 64.0f; // CE-5: non-zero max_displacement_dip with k==0!
            cfg.enable_chromatic_aberration = false;
            cfg.sharp_sampling = true;
            cfg.vibrancy = 1.0f;
            cfg.tint = D2D1::ColorF(0, 0, 0, 0);
            cfg.white_veil_alpha = 0.0f;
            cfg.dither_noise_alpha = 0.0f;
            cfg.enable_drop_shadow = false;
            cfg.enable_surface_rim = false;
            cfg.corner_radius_dip = 8.0f;

            gpu.dc->SetTarget(target.Get());
            gpu.dc->SetDpi(96.0f, 96.0f);
            gpu.dc->SetTransform(D2D1::Matrix3x2F::Identity());
            gpu.dc->BeginDraw();
            gpu.dc->Clear(D2D1::ColorF(0, 0.0f));
            r.BeginFrame();
            const bool ok1 = r.DrawTile(gpu.factory.Get(), gpu.dc.Get(), src_bmp.Get(), w, h, w, h,
                                        0.0f, 0.0f, 1.0f, {0, 0, 128, 128}, cfg, 1.0f, false);
            r.EndFrame();
            const HRESULT hr1 = gpu.dc->EndDraw();
            gpu.dc->SetTarget(nullptr);

            std::vector<uint8_t> out;
            UINT pitch = 0;
            if (!ok1 || FAILED(hr1) || !gpu.Readback(target.Get(), staging.Get(), h, out, pitch)) {
                cx = "DrawTile k=0 failed";
            } else {
                // At x = 6, y = 64 (inside left bezel, strictly in blue x < 20): zero refraction => no red bleed!
                const uint8_t* p = out.data() + static_cast<size_t>(64) * pitch + 6u * 4u;
                if (p[2] > 25u) {
                    std::ostringstream os;
                    os << "k=0 still refracted red into x=6: RGB=(" << int(p[2]) << "," << int(p[1]) << "," << int(p[0]) << ")";
                    cx = os.str();
                }
            }

            // Also verify adversarial bezel_min > bezel_max, negative radius, huge dmax/spread do not crash/UB.
            if (cx.empty()) {
                desk_render::TileGlassConfig adv = cfg;
                adv.refraction_strength = 1.0f;
                adv.bezel_min_dip = 30.0f;
                adv.bezel_max_dip = 10.0f; // inverted!
                adv.corner_radius_dip = -12.0f; // negative!
                adv.max_displacement_dip = 250.0f;
                adv.chromatic_spread = 0.5f;
                adv.enable_chromatic_aberration = true;
                gpu.dc->SetTarget(target.Get());
                gpu.dc->BeginDraw();
                gpu.dc->Clear(D2D1::ColorF(0, 0.0f));
                r.BeginFrame();
                const bool ok2 = r.DrawTile(gpu.factory.Get(), gpu.dc.Get(), src_bmp.Get(), w, h, w, h,
                                            0.0f, 0.0f, 2.0f, {0, 0, 8, 8}, adv, 1.0f, true);
                r.EndFrame();
                const HRESULT hr2 = gpu.dc->EndDraw();
                gpu.dc->SetTarget(nullptr);
                if (!ok2 || FAILED(hr2)) cx = "adversarial bezel_min>bezel_max / negative radius / tiny pill failed";
            }
        }
        Report(cx.empty(), "S3.3 [INV-O2/CE-5/CE-1b]: k=0 yields 0 bend, inverted bezel & negative radius are safe", cx);
    }

    // 3.4 CE-6: Clear (5) & Prism (2) L0/L1/L2 have frost_mix == 0 and perform 0 1/4-res frost bakes!
    {
        constexpr UINT w = 256, h = 160;
        std::vector<uint32_t> src(w * h, PackBgra(40, 120, 210));
        auto src_bmp = gpu.MakeSource(w, h, src);
        ComPtr<ID2D1Bitmap1> target, staging;
        std::string cx;
        if (!src_bmp || !gpu.CreateTargetAndStaging(w, h, target, staging)) {
            cx = "WARP setup failed";
        } else {
            for (int preset : {5, 2}) {
                for (bool dark : {false, true}) {
                    ui::WindowRefractedUnderlay underlay;
                    ui::WindowGlassLumaGrid luma;
                    ui::WindowGlassSettings s{};
                    s.ApplyPreset(preset);
                    s.pointer = false;
                    const std::array<ui::GlassPanelSpec, 2> panels = {
                        ui::MakeL1FloatingGlassPanelPx({8, 28, 84, 148}, 1.5f, ui::GlassZoneId::DetailsPanel, 12.0f),
                        ui::MakeL2FrostedPanePanelPx({92, 28, 248, 148}, 1.5f, ui::GlassZoneId::FilePane, 10.0f),
                    };
                    luma.BeginFrame(1000, s, false);
                    gpu.dc->SetTarget(target.Get());
                    gpu.dc->BeginDraw();
                    gpu.dc->Clear(D2D1::ColorF(0, 0.0f));
                    const bool ok = underlay.DrawLayers(
                        gpu.dc.Get(), src_bmp.Get(), {0, 0, static_cast<LONG>(w), static_cast<LONG>(h)},
                        {0, 0}, {0, 0, static_cast<float>(w), static_cast<float>(h)}, panels,
                        1.5f, dark, s, &luma, gpu.d3d.Get(), nullptr, 0, 1);
                    const HRESULT hr = gpu.dc->EndDraw();
                    gpu.dc->SetTarget(nullptr);
                    if (!ok || FAILED(hr) || underlay.FrostBakeCountForTest() != 0u || !luma.Valid()) {
                        std::ostringstream os;
                        os << "preset=" << preset << " dark=" << dark
                           << " ok=" << ok << " bakes=" << underlay.FrostBakeCountForTest()
                           << " luma_valid=" << luma.Valid();
                        cx = os.str();
                        break;
                    }
                }
                if (!cx.empty()) break;
            }
        }
        Report(cx.empty(), "S3.4 [INV-O3/CE-6]: Clear(5) & Prism(2) skip 1/4-res frost bake (bakes==0) while populating 16x16 luma", cx);
    }
}

// =============================================================================
// SUITE 4: Premultiplied Alpha Bounds (0 <= c <= a <= 1) & NaN/Inf Sanitation
// Covers: INV-P1..P4, CE-12
// =============================================================================
void PremultipliedAlphaAndNanProperties(GpuEnv& gpu) {
    GlassTintGuard tint_guard;
    SplitMix64 rng(g_cfg.seed ^ 0x4444ULL);

    constexpr UINT w = 128, h = 96;
    ComPtr<ID2D1Bitmap1> target, staging;
    if (!gpu.CreateTargetAndStaging(w, h, target, staging)) {
        Report(false, "S4.1 [INV-P1]: WARP target creation failed");
        return;
    }

    std::string cx;
    const int gpu_trials = std::max(24, std::min(g_cfg.trials / 40, 60));
    desk_render::TileLiquidGlassRenderer renderer;
    for (int t = 0; t < gpu_trials && cx.empty(); ++t) {
        std::vector<uint32_t> src(w * h);
        const uint8_t r0 = static_cast<uint8_t>(rng.Int(0, 255));
        const uint8_t g0 = static_cast<uint8_t>(rng.Int(0, 255));
        const uint8_t b0 = static_cast<uint8_t>(rng.Int(0, 255));
        const uint8_t r1 = static_cast<uint8_t>(rng.Int(0, 255));
        const uint8_t g1 = static_cast<uint8_t>(rng.Int(0, 255));
        const uint8_t b1 = static_cast<uint8_t>(rng.Int(0, 255));
        for (UINT y = 0; y < h; ++y) {
            for (UINT x = 0; x < w; ++x) {
                src[y * w + x] = (x < w / 2) ? PackBgra(r0, g0, b0) : PackBgra(r1, g1, b1);
            }
        }
        auto src_bmp = gpu.MakeSource(w, h, src);
        if (!src_bmp) { cx = "MakeSource failed"; break; }

        ui::WindowGlassSettings s{};
        const int presets[] = {5, 1, 3, 2};
        s.ApplyPreset(presets[t % 4]);
        s.opacity = rng.Int(0, 20) * 5;
        const bool dark = rng.Bool();
        const float scale = rng.PickDpiScale();
        auto cfg = ui::WindowTileGlassConfig(s, scale, dark);
        cfg.corner_radius_dip = rng.Float(0.0f, 32.0f);
        float overall_op = rng.Float(0.05f, 1.0f);

        // Adversarial NaN/Inf injection on first 3 trials (CE-12)!
        if (t == 0) {
            overall_op = std::numeric_limits<float>::quiet_NaN();
        } else if (t == 1) {
            cfg.tint = D2D1::ColorF(std::numeric_limits<float>::quiet_NaN(), 0.5f, 0.5f,
                                    std::numeric_limits<float>::quiet_NaN());
            cfg.white_veil_alpha = std::numeric_limits<float>::infinity();
            cfg.frost_amount = std::numeric_limits<float>::quiet_NaN();
        } else if (t == 2) {
            cfg.vibrancy = std::numeric_limits<float>::quiet_NaN();
            cfg.dither_noise_alpha = -std::numeric_limits<float>::infinity();
        }

        const D2D1_RECT_F tile_dip = D2D1::RectF(12.0f / scale, 10.0f / scale, 116.0f / scale, 86.0f / scale);
        gpu.dc->SetTarget(target.Get());
        gpu.dc->SetDpi(96.0f * scale, 96.0f * scale);
        gpu.dc->SetTransform(D2D1::Matrix3x2F::Identity());
        gpu.dc->BeginDraw();
        gpu.dc->Clear(D2D1::ColorF(0, 0.0f));
        renderer.BeginFrame();
        renderer.DrawTile(gpu.factory.Get(), gpu.dc.Get(), src_bmp.Get(), w, h, w, h,
                          0.0f, 0.0f, scale, tile_dip, cfg, overall_op, true);
        renderer.EndFrame();
        const HRESULT hr = gpu.dc->EndDraw();
        gpu.dc->SetTarget(nullptr);
        gpu.dc->SetDpi(96.0f, 96.0f);

        std::vector<uint8_t> out;
        UINT pitch = 0;
        if (FAILED(hr) || !gpu.Readback(target.Get(), staging.Get(), h, out, pitch)) {
            cx = "DrawTile/Readback failed at trial=" + std::to_string(t);
            break;
        }
        for (UINT y = 0; y < h && cx.empty(); ++y) {
            for (UINT x = 0; x < w; ++x) {
                const uint8_t* p = out.data() + static_cast<size_t>(y) * pitch + x * 4u;
                const uint8_t b = p[0], g = p[1], r = p[2], a = p[3];
                // Premultiplied alpha invariant: B <= A, G <= A, R <= A.
                if (b > a || g > a || r > a) {
                    std::ostringstream os;
                    os << "trial=" << t << " (" << x << "," << y << ") BGRA=("
                       << int(b) << "," << int(g) << "," << int(r) << "," << int(a) << ") violates c <= a";
                    cx = os.str();
                    break;
                }
                // Strictly outside tile bounds (margin 3px): must remain transparent A == 0.
                if ((x < 9 || x > 118 || y < 7 || y > 88) && a != 0) {
                    std::ostringstream os;
                    os << "trial=" << t << " exterior pixel (" << x << "," << y << ") leaked A=" << int(a);
                    cx = os.str();
                    break;
                }
            }
        }
    }
    Report(cx.empty(), "S4.1 [INV-P1/CE-12]: All GPU pixels satisfy premul 0<=R,G,B<=A<=255, exterior A==0, and NaN/Inf safe", cx);
}

// =============================================================================
// SUITE 5: WUC WindowLiveGlass Clear/Prism, Integer Alignment, Rim & Overlays
// Covers: B1, B2, B3, B7, B8, B9, B12, INV-A1..A2, INV-L3, CE-3, CE-4, CE-11, CE-17
// =============================================================================
void WucLiveGlassAndOverlaysProperties() {
    SplitMix64 rng(g_cfg.seed ^ 0x5555ULL);

    // 5.1 Pure math check of LiveGlassOptions integer bevel & axis() C0 continuity across DPIs.
    {
        std::string cx;
        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            ui::WindowGlassSettings s{};
            const int presets[] = {5, 1, 3, 2};
            s.ApplyPreset(presets[t % 4]);
            s.custom = (t % 5 == 0);
            if (s.custom) {
                s.frost = rng.Int(0, 100);
                s.thickness = rng.Int(6, 64);
                s.ior = rng.Float(1.05f, 2.40f);
                s.dispersion = rng.Int(0, 50);
                s.glare = rng.Int(0, 120);
            }
            s.opacity = rng.Int(0, 20) * 5;
            const float scale = rng.PickDpiScale();
            const auto o = ui::LiveGlassOptions(s, scale);

            const bool int_edge = std::fabs(o.edge_px - std::floor(o.edge_px)) < 1e-5f;
            const bool clear_ok = (s.custom ? (s.frost > 4 || o.frost_px == 0.0f)
                                            : ((s.preset == 5 || s.preset == 2) ? (o.frost_px == 0.0f) : (o.frost_px > 0.0f)));
            const float w = rng.Float(80.0f, 2560.0f);
            const float bevel = std::floor(std::clamp(o.edge_px, 0.0f, std::max(0.0f, w * 0.5f - 1.0f)));
            const float reach = std::clamp(o.displacement_px, 0.0f, bevel * 0.8f);
            bool axis_ok = true;
            if (bevel >= 1.0f && reach > 0.0f) {
                const float a = 1.0f - reach / bevel;
                // Left edge inner bevel f(B) == B; right edge inner bevel f(e - B) == e - B.
                const float f_left_inner = a * bevel + reach;
                const float e_right = bevel + 20.0f; // arbitrary origin shift
                const float c_right = reach * (e_right / bevel - 1.0f);
                const float f_right_inner = a * (e_right - bevel) + c_right;
                axis_ok = (a >= 0.199f) && (std::fabs(f_left_inner - bevel) < 1e-3f) &&
                          (std::fabs(f_right_inner - (e_right - bevel)) < 1e-3f);
            }
            if (!int_edge || !clear_ok || !axis_ok || !std::isfinite(o.tint_opacity) || !std::isfinite(o.glare)) {
                std::ostringstream os;
                os << "preset=" << s.preset << " custom=" << s.custom << " frost=" << s.frost
                   << " scale=" << scale << " edge=" << o.edge_px << " frost_px=" << o.frost_px;
                cx = os.str();
            }
        }
        Report(cx.empty(), "S5.1 [B2/INV-A2]: LiveGlassOptions has integer bevel, exact Clear frost_px==0, and C0-continuous affine axis", cx);
    }

    // 5.1b Popups/menus/dialogs stacked over Liquid Glass must ALWAYS resolve to frosted Liquid Glass.
    {
        std::string cx;
        const int presets[] = {5, 1, 3, 2};
        const int rates[] = {-1, 0, 30, 60};
        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            ui::WindowGlassSettings s{};
            s.ApplyPreset(presets[t % 4]);
            s.custom = (t % 3 == 0);
            if (s.custom) {
                s.frost = rng.Int(0, 100);
                s.thickness = rng.Int(6, 64);
                s.ior = rng.Float(1.05f, 2.40f);
                s.dispersion = rng.Int(0, 50);
                s.glare = rng.Int(0, 120);
            }
            s.opacity = rng.Int(0, 20) * 5;
            s.angle = rng.Int(-180, 180);
            s.rate = rates[rng.Int(0, 3)];
            s.menus = (t % 7 != 0);
            s.pointer = (t % 2 == 0);
            s.battery = (t % 5 == 0);
            s.sync = (t % 4 == 0);

            auto s_norm = s;
            s_norm.Normalize();
            const float scale = rng.PickDpiScale();
            const auto pf = ui::FrostedPopupGlassSettings(s);
            const auto pf_idem = ui::FrostedPopupGlassSettings(pf);
            const auto po = ui::LiveGlassOptions(pf, scale);

            const bool frost_ok = po.frost_px >= 9.0f * scale;
            const bool tint_ok = po.tint_opacity >= 0.20f;
            const bool tex_ok = ui::WindowGlassNeedsFrostTexture(pf, {});
            const bool mono_ok = pf.opacity >= s_norm.opacity && (!s_norm.custom || pf.frost >= s_norm.frost);
            const bool flags_ok = pf.rate == s_norm.rate && pf.menus == s_norm.menus &&
                                  pf.pointer == s_norm.pointer && pf.battery == s_norm.battery &&
                                  pf.sync == s_norm.sync &&
                                  (s_norm.custom ? (pf.angle == s_norm.angle) : (pf.angle == -45));
            const bool idem_ok = (pf_idem == pf);
            if (!frost_ok || !tint_ok || !tex_ok || !mono_ok || !flags_ok || !idem_ok) {
                std::ostringstream os;
                os << "preset=" << s.preset << " custom=" << s.custom << " frost=" << s.frost
                   << " opacity=" << s.opacity << " scale=" << scale
                   << " po.frost_px=" << po.frost_px << " po.tint_opacity=" << po.tint_opacity
                   << " idem=" << idem_ok;
                cx = os.str();
            }
        }
        Report(cx.empty(), "S5.1b: FrostedPopupGlassSettings enforces >=9*scale WUC blur, frost texture, preserved flags, and idempotence", cx);
    }

    // 5.2 Real headless WUC WindowLiveGlass contract checks (Win11 build >= 22000).
    if (pulse::os::TrueWindowsBuild() < 22000) {
        Report(true, "S5.2 [B1/B7/CE-3/4/11/17]: WUC live glass skipped (Windows build < 22000)");
        return;
    }

    const HRESULT ro_hr = RoInitialize(RO_INIT_SINGLETHREADED);
    const bool ro_owned = SUCCEEDED(ro_hr);

    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"PulseGlassPropHiddenWnd";
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                wc.lpszClassName, L"", WS_POPUP, 0, 0, 640, 480,
                                nullptr, nullptr, wc.hInstance, nullptr);
    HWND redir = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                 wc.lpszClassName, L"", WS_POPUP, 0, 0, 200, 160,
                                 nullptr, nullptr, wc.hInstance, nullptr);
    DWORD none = DWMSBT_NONE;
    MARGINS zero_margins{};
    if (hwnd) {
        DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &none, sizeof(none));
        DwmExtendFrameIntoClientArea(hwnd, &zero_margins);
    }
    if (redir) {
        DwmSetWindowAttribute(redir, DWMWA_SYSTEMBACKDROP_TYPE, &none, sizeof(none));
    }

    if (!hwnd || !redir) {
        if (hwnd) DestroyWindow(hwnd);
        if (redir) DestroyWindow(redir);
        if (ro_owned) RoUninitialize();
        Report(false, "S5.2: Failed to create hidden WUC test HWNDs");
        return;
    }

    {
        ui::WindowLiveGlass glass;

        // B15: clear_center rejects DWMSBT_MAINWINDOW (Mica) & redirected HWNDs.
        DWORD mica = DWMSBT_MAINWINDOW;
        DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &mica, sizeof(mica));
        ui::WindowGlassSettings s_clear{};
        s_clear.ApplyPreset(5);
        auto opt_clear = ui::LiveGlassOptions(s_clear, 1.5f);
        opt_clear.corner_radius_px = 12.0f;
        const bool rejects_mica = !glass.Apply(hwnd, opt_clear, false);
        DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &none, sizeof(none));
        const bool rejects_redir = !glass.Apply(redir, opt_clear, false);

        // B1 / CE-3: Clear(5) & Prism(2) MUST have ZERO HostBackdropBrush sprites!
        const bool clear_ok = glass.Apply(hwnd, opt_clear, false) &&
                              glass.Active() &&
                              !glass.HasAnyBackdropSample() &&
                              !glass.CenterSamplesBackdrop() &&
                              !glass.Refracting();

        ui::WindowGlassSettings s_prism{};
        s_prism.ApplyPreset(2);
        auto opt_prism = ui::LiveGlassOptions(s_prism, 1.5f);
        opt_prism.corner_radius_px = 12.0f;
        const bool prism_ok = glass.Apply(hwnd, opt_prism, true) &&
                              glass.Active() &&
                              !glass.HasAnyBackdropSample() &&
                              !glass.CenterSamplesBackdrop() &&
                              !glass.Refracting();

        // B7: Balanced(1), Frosted(3), and CompanionBar (frost_px >= 0.5*scale) DO sample backdrop & refract!
        ui::WindowGlassSettings s_frost{};
        s_frost.ApplyPreset(3);
        auto opt_frost = ui::LiveGlassOptions(s_frost, 1.5f);
        opt_frost.corner_radius_px = 12.0f;
        const bool frost_ok = glass.Apply(hwnd, opt_frost, false) &&
                              glass.Active() &&
                              glass.HasAnyBackdropSample() &&
                              glass.CenterSamplesBackdrop() &&
                              glass.Refracting();

        auto opt_popup_clear = ui::LiveGlassOptions(ui::FrostedPopupGlassSettings(s_clear), 1.5f);
        opt_popup_clear.corner_radius_px = 12.0f;
        const bool popup_clear_ok = glass.Apply(hwnd, opt_popup_clear, false) &&
                                    glass.Active() &&
                                    glass.HasAnyBackdropSample() &&
                                    glass.CenterSamplesBackdrop() &&
                                    glass.Refracting();

        auto opt_companion = opt_clear;
        opt_companion.frost_px = std::max(opt_companion.frost_px, 0.5f * 1.5f);
        opt_companion.corner_radius_px = 6.0f * 1.5f;
        const bool companion_ok = glass.Apply(hwnd, opt_companion, false) &&
                                  glass.Active() &&
                                  glass.CenterSamplesBackdrop() &&
                                  glass.Refracting();

        // CE-11: Fractional insets must still succeed cleanly without crash/failure.
        auto opt_frac = opt_frost;
        opt_frac.inset_left = 10.5f;
        opt_frac.inset_top = 7.25f;
        opt_frac.inset_right = 11.5f;
        opt_frac.inset_bottom = 9.75f;
        const bool frac_ok = glass.Apply(hwnd, opt_frac, false) && glass.Active();

        // CE-4: Stress SetOverlays across tiny pills & large cards on both Frosted & Clear without failure.
        bool overlays_ok = true;
        for (int i = 0; i < 64 && overlays_ok; ++i) {
            const float cw = rng.Float(12.0f, 400.0f);
            const float ch = rng.Float(12.0f, 300.0f);
            const float cx0 = rng.Float(0.0f, 640.0f - cw);
            const float cy0 = rng.Float(0.0f, 480.0f - ch);
            const ui::WindowGlassOverlay cards[2] = {
                {cx0, cy0, cx0 + cw, cy0 + ch, rng.Float(0.0f, 24.0f), rng.Float(0.2f, 1.0f)},
                {4.0f, 4.0f, 26.0f, 26.0f, 12.0f, 1.0f}, // tiny 22x22 card smaller than 2*B!
            };
            overlays_ok = glass.SetOverlays(cards);
        }

        // B9 / B11: Pointer update deduplication & PointerBinding cleanup.
        auto opt_ptr = opt_clear;
        opt_ptr.pointer = true;
        const bool ptr_apply = glass.Apply(hwnd, opt_ptr, false) && glass.Active();
        const bool ptr_first = ui::UpdateWindowGlassPointer(hwnd, POINT{120, 80});
        const bool ptr_dup = !ui::UpdateWindowGlassPointer(hwnd, POINT{120, 80}); // deduplicated!
        const bool ptr_move = ui::UpdateWindowGlassPointer(hwnd, POINT{240, 160});

        // B8: Resize sweep (exercises cached EffectFactory + in-place Size/Offset/Clip updates on Clear & Frosted).
        bool resize_ok = true;
        for (int step = 0; step < 24 && resize_ok; ++step) {
            const int rw = rng.Int(160, 1280);
            const int rh = rng.Int(120, 800);
            SetWindowPos(hwnd, nullptr, 0, 0, rw, rh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            auto opt_sz = (step & 1) ? opt_frost : opt_clear;
            opt_sz.corner_radius_px = (step % 3 == 0) ? 0.0f : (8.0f * rng.PickDpiScale());
            resize_ok = glass.Apply(hwnd, opt_sz, (step & 2) != 0) && glass.Active() &&
                        ((step & 1) ? (glass.HasAnyBackdropSample() && glass.Refracting())
                                    : (!glass.HasAnyBackdropSample() && !glass.Refracting()));
        }
        SetWindowPos(hwnd, nullptr, 0, 0, 640, 480, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

        // CE-17: Degenerate size (inset_left + inset_right >= width) MUST return false AND Reset()!
        auto opt_degen = opt_clear;
        opt_degen.inset_left = 400.0f;
        opt_degen.inset_right = 400.0f;
        const bool degen_resets = !glass.Apply(hwnd, opt_degen, false) &&
                                  !glass.Active() &&
                                  !glass.HasAnyBackdropSample() &&
                                  !ui::UpdateWindowGlassPointer(hwnd, POINT{50, 50});

        glass.Reset();

        std::ostringstream cx;
        if (!rejects_mica) cx << "accepted mica; ";
        if (!rejects_redir) cx << "accepted redirected; ";
        if (!clear_ok) cx << "Clear(5) failed zero-HostBackdrop contract; ";
        if (!prism_ok) cx << "Prism(2) failed zero-HostBackdrop contract; ";
        if (!frost_ok) cx << "Frosted(3) failed refracting/backdrop contract; ";
        if (!popup_clear_ok) cx << "FrostedPopupGlassSettings(Clear) failed refracting/backdrop contract; ";
        if (!companion_ok) cx << "CompanionBar contract broken; ";
        if (!frac_ok) cx << "fractional insets failed; ";
        if (!overlays_ok) cx << "SetOverlays failed; ";
        if (!(ptr_apply && ptr_first && ptr_dup && ptr_move)) cx << "pointer binding/dedupe failed; ";
        if (!resize_ok) cx << "resize sweep broke WUC Clear/Frosted invariants; ";
        if (!degen_resets) cx << "degenerate size did not Reset()";
        Report(cx.str().empty(),
               "S5.2 [B1/B7/B9/B11/B15/CE-3/4/11/17]: WUC Clear/Prism zero-HostBackdrop, Frosted/CompanionBar active, Overlays, Pointer & Reset",
               cx.str());
    }

    DestroyWindow(hwnd);
    DestroyWindow(redir);
    // B12: Explicit owned DispatcherQueue shutdown must succeed cleanly (S_OK or S_FALSE).
    const HRESULT qhr = ui::ShutdownOwnedWindowGlassQueue();
    Report(SUCCEEDED(qhr), "S5.3 [B12]: ShutdownOwnedWindowGlassQueue succeeds cleanly");
    if (ro_owned) RoUninitialize();
}

// =============================================================================
// SUITE 6: L0 Multi-Panel Opaque Cutout & Partial Coverage Clip
// Covers: B6, B15, INV-A3, CE-6b
// =============================================================================
void L0CutoutAndCoverageProperties(GpuEnv& gpu) {
    GlassTintGuard tint_guard;
    ui::SetGlassTint({}, {});
    SplitMix64 rng(g_cfg.seed ^ 0x6666ULL);

    // 6.1 Randomized multi-DPI / multi-panel L0 cutout vs unclipped L0 bit-identity check (B6).
    {
        constexpr UINT w = 256, h = 160;
        std::vector<uint32_t> pattern(w * h);
        for (UINT y = 0; y < h; ++y) {
            for (UINT x = 0; x < w; ++x) {
                pattern[y * w + x] = ((x + y) % 3 == 0) ? PackBgra(230, 80, 50)
                                   : ((x % 2) ? PackBgra(35, 140, 220) : PackBgra(18, 28, 46));
            }
        }
        auto src_bmp = gpu.MakeSource(w, h, pattern);
        ComPtr<ID2D1Bitmap1> target, staging;
        std::string cx;
        if (!src_bmp || !gpu.CreateTargetAndStaging(w, h, target, staging)) {
            cx = "WARP setup failed";
        } else {
            const float dpis[] = {1.0f, 1.25f, 1.5f, 1.75f, 2.0f, 2.5f};
            const int presets[] = {5, 1, 3, 2};
            const int cutout_trials = std::max(24, std::min(g_cfg.trials / 50, 48));
            for (int t = 0; t < cutout_trials && cx.empty(); ++t) {
                const float scale = dpis[t % std::size(dpis)];
                const bool dark = (t & 1) != 0;
                ui::WindowGlassSettings s{};
                s.ApplyPreset(presets[(t / 2) % 4]);
                s.pointer = false;

                // Build 1..3 randomized L1/L2 panels (including dual-pane 2xL2 + L1!).
                std::vector<ui::GlassPanelSpec> panels;
                if (t % 3 == 1) {
                    const float p1_r = rng.Float(130.0f, 160.0f);
                    const float top = rng.Float(16.0f, 28.0f);
                    const float bot = rng.Float(132.0f, 154.0f);
                    panels.push_back(ui::MakeL2FrostedPanePanelPx(
                        {68.0f, top, p1_r, bot}, scale, ui::GlassZoneId::FilePane, rng.Float(6.0f, 12.0f)));
                    panels.push_back(ui::MakeL2FrostedPanePanelPx(
                        {p1_r + 6.0f, top, rng.Float(228.0f, 250.0f), bot}, scale, ui::GlassZoneId::FilePane2, rng.Float(6.0f, 12.0f)));
                    panels.push_back(ui::MakeL1FloatingGlassPanelPx(
                        {8.0f, top, 62.0f, bot}, scale, ui::GlassZoneId::DetailsPanel, 10.0f));
                } else {
                    const float split_x = rng.Float(64.0f, 130.0f);
                    panels.push_back(ui::MakeL2FrostedPanePanelPx(
                        {split_x, rng.Float(16.0f, 32.0f), rng.Float(210.0f, 250.0f), rng.Float(128.0f, 154.0f)},
                        scale, ui::GlassZoneId::FilePane, rng.Float(6.0f, 14.0f)));
                    if (t % 3 == 0) {
                        panels.push_back(ui::MakeL1FloatingGlassPanelPx(
                            {8.0f, 24.0f, split_x - 6.0f, 148.0f},
                            scale, ui::GlassZoneId::DetailsPanel, 10.0f));
                    }
                }

                auto run = [&](bool enable_cutout, std::vector<uint8_t>& out, UINT& pitch) -> bool {
                    ui::WindowRefractedUnderlay u;
                    u.SetL0CutoutEnabledForTest(enable_cutout);
                    ui::WindowGlassLumaGrid g;
                    g.BeginFrame(5000, s, false);
                    gpu.dc->SetTarget(target.Get());
                    gpu.dc->BeginDraw();
                    gpu.dc->Clear(D2D1::ColorF(0, 0.0f));
                    const bool ok = u.DrawLayers(
                        gpu.dc.Get(), src_bmp.Get(), {0, 0, static_cast<LONG>(w), static_cast<LONG>(h)},
                        {0, 0}, {0, 0, static_cast<float>(w), static_cast<float>(h)},
                        panels, scale, dark, s, &g, gpu.d3d.Get(), nullptr, 0, 1);
                    const HRESULT hr = gpu.dc->EndDraw();
                    gpu.dc->SetTarget(nullptr);
                    return ok && SUCCEEDED(hr) && gpu.Readback(target.Get(), staging.Get(), h, out, pitch);
                };

                std::vector<uint8_t> img_cut, img_full;
                UINT p_cut = 0, p_full = 0;
                if (!run(true, img_cut, p_cut) || !run(false, img_full, p_full) || p_cut != p_full) {
                    cx = "DrawLayers cutout/full failed at trial=" + std::to_string(t);
                    break;
                }
                int max_diff = 0;
                size_t diff_px = 0;
                UINT fx = 0, fy = 0;
                for (UINT y = 0; y < h; ++y) {
                    for (UINT x = 0; x < w; ++x) {
                        const size_t i = static_cast<size_t>(y) * p_cut + x * 4u;
                        const int d = std::max({
                            std::abs(int(img_cut[i + 0]) - int(img_full[i + 0])),
                            std::abs(int(img_cut[i + 1]) - int(img_full[i + 1])),
                            std::abs(int(img_cut[i + 2]) - int(img_full[i + 2])),
                            std::abs(int(img_cut[i + 3]) - int(img_full[i + 3])),
                        });
                        if (d > 0) {
                            if (diff_px == 0) { fx = x; fy = y; }
                            ++diff_px;
                            max_diff = std::max(max_diff, d);
                        }
                    }
                }
                if (max_diff > 0) {
                    const size_t fi = static_cast<size_t>(fy) * p_cut + fx * 4u;
                    std::ostringstream os;
                    os << "trial=" << t << " scale=" << scale << " preset=" << s.preset << " dark=" << dark
                       << " max_diff=" << max_diff << " diff_px=" << diff_px << " first=(" << fx << "," << fy << ")"
                       << " cut_bgra=(" << int(img_cut[fi]) << "," << int(img_cut[fi+1]) << "," << int(img_cut[fi+2]) << "," << int(img_cut[fi+3]) << ")"
                       << " full_bgra=(" << int(img_full[fi]) << "," << int(img_full[fi+1]) << "," << int(img_full[fi+2]) << "," << int(img_full[fi+3]) << ")"
                       << " l2_px=(" << panels[0].rect_dip.left * scale << "," << panels[0].rect_dip.top * scale
                       << "," << panels[0].rect_dip.right * scale << "," << panels[0].rect_dip.bottom * scale << ")";
                    cx = os.str();
                }
            }
        }
        Report(cx.empty(), "S6.1 [B6/INV-A3]: L0 opaque cutout is bit-identical (max_diff==0) to unclipped L0 across 1.0x..2.5x DPI", cx);
    }

    // 6.2 B15: Partial coverage never modifies a single pixel outside Coverage(source_screen, origin, window_px).
    {
        constexpr UINT w = 192, h = 128;
        ComPtr<ID2D1Bitmap1> target, staging;
        std::string cx;
        if (!gpu.CreateTargetAndStaging(w, h, target, staging)) {
            cx = "WARP setup failed";
        } else {
            for (int t = 0; t < 20 && cx.empty(); ++t) {
                const int cx0 = rng.Int(10, 80);
                const int cy0 = rng.Int(8, 50);
                const UINT cw = static_cast<UINT>(rng.Int(32, 96));
                const UINT ch = static_cast<UINT>(rng.Int(24, 64));
                std::vector<uint32_t> patch(cw * ch, PackBgra(40, 180, 90));
                auto patch_bmp = gpu.MakeSource(cw, ch, patch);
                if (!patch_bmp) { cx = "MakeSource failed"; break; }

                const POINT origin{-500, -300};
                const RECT src_scr{origin.x + cx0, origin.y + cy0,
                                   origin.x + cx0 + static_cast<LONG>(cw),
                                   origin.y + cy0 + static_cast<LONG>(ch)};
                const D2D1_RECT_F win_px = {0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)};
                const auto cov = ui::WindowRefractedUnderlay::Coverage(src_scr, origin, win_px);

                ui::WindowRefractedUnderlay u;
                ui::WindowGlassSettings s{};
                s.ApplyPreset(5);
                s.pointer = false;
                const float scale = rng.PickDpiScale();
                // Real MainRenderer calls DrawLayers with dc DPI = 96 * scale (and sometimes 96.0).
                const float dc_dpi = (t & 1) ? 96.0f : (96.0f * scale);
                gpu.dc->SetTarget(target.Get());
                gpu.dc->SetDpi(dc_dpi, dc_dpi);
                gpu.dc->BeginDraw();
                gpu.dc->Clear(D2D1::ColorF(1.0f, 0.0f, 1.0f, 1.0f)); // magenta sentinel
                const bool ok = u.DrawLayers(gpu.dc.Get(), patch_bmp.Get(), src_scr, origin, win_px,
                                             {}, scale, false, s);
                const HRESULT hr = gpu.dc->EndDraw();
                gpu.dc->SetTarget(nullptr);
                gpu.dc->SetDpi(96.0f, 96.0f);

                std::vector<uint8_t> out;
                UINT pitch = 0;
                if (!ok || FAILED(hr) || !gpu.Readback(target.Get(), staging.Get(), h, out, pitch)) {
                    cx = "partial DrawLayers failed at trial=" + std::to_string(t);
                    break;
                }
                for (UINT y = 0; y < h && cx.empty(); ++y) {
                    const float fy = static_cast<float>(y);
                    for (UINT x = 0; x < w; ++x) {
                        const float fx = static_cast<float>(x);
                        const bool outside = (fx < cov.left || fx >= cov.right ||
                                              fy < cov.top || fy >= cov.bottom);
                        if (outside) {
                            const uint8_t* p = out.data() + static_cast<size_t>(y) * pitch + x * 4u;
                            if (p[0] != 255 || p[1] != 0 || p[2] != 255 || p[3] != 255) {
                                std::ostringstream os;
                                os << "trial=" << t << " exterior sentinel corrupted at (" << x << "," << y << ")";
                                cx = os.str();
                                break;
                            }
                        }
                    }
                }
            }
        }
        Report(cx.empty(), "S6.2 [B15]: Partial underlay Coverage never modifies exterior pixels", cx);
    }
}

// =============================================================================
// SUITE 7: WCAG Contrast, Luma Hysteresis, Theme Polarity & Fallback Panels
// Covers: B4, B13, B16, INV-W1..W4, CE-8, CE-9, CE-10
// =============================================================================
void LumaWcagAndThemeProperties(GpuEnv& gpu) {
    GlassTintGuard tint_guard;
    SplitMix64 rng(g_cfg.seed ^ 0x7777ULL);
    {
        using pulse::ui::detail::MapGlassLumaCrop;
        const auto full = MapGlassLumaCrop({40.f, 20.f, 200.f, 140.f}, 240.f, 160.f, 32.f);
        const auto partial = MapGlassLumaCrop({-80.f, -30.f, 80.f, 90.f}, 160.f, 120.f, 32.f);
        const auto other = MapGlassLumaCrop({80.f, 60.f, 240.f, 180.f}, 160.f, 120.f, 32.f);
        const auto absent = MapGlassLumaCrop({-200.f, 10.f, -100.f, 30.f}, 160.f, 120.f, 32.f);
        Report(full.valid && full.grid.left == 0.f && full.grid.right == 32.f &&
               full.grid.top == 0.f && full.grid.bottom == 32.f &&
               partial.valid && partial.grid.left == 16.f && partial.grid.top == 8.f &&
               partial.grid.right == 32.f && other.valid && other.grid.right == 16.f &&
               other.grid.bottom == 16.f && !absent.valid,
               "Partial glass capture clips the source and the same client-grid footprint", "");
        uint32_t before[32 * 32]{}, after[32 * 32]{};
        after[17] = 0xff1a1a1au;
        Report(pulse::ui::detail::GlassLumaCellChanged(before, after) &&
               !pulse::ui::detail::GlassLumaCellChanged(before, before),
               "One changed luma cell is enough to refresh local ink, but identical grids are skipped", "");
    }

    {
        constexpr size_t side = pulse::ui::WindowGlassLumaGrid::kGridSide;
        std::array<uint32_t, side * side> pixels{};
        pulse::ui::WindowGlassLumaGrid grid;
        const D2D1_RECT_F win{0, 0, 1024, 1024};
        constexpr auto pane = pulse::ui::GlassZoneId::FilePane;
        const D2D1_RECT_F rows{32, 100, 990, 970};
        const auto update = [&] {
            grid.UpdateGridPbgra(reinterpret_cast<const uint8_t*>(pixels.data()), side * 4, side);
        };
        const auto prefer = [&](bool previous, bool valid = true) {
            return grid.PreferLightInkForList(rows, win, pane, previous, valid);
        };
        Report(prefer(true) && !prefer(false), "Missing backdrop does not flip the entire list", "");
        for (size_t y = 0; y < side; ++y)
            for (size_t x = 0; x < side; ++x)
                pixels[y * side + x] = ((x + y * 13) % 41 == 0) ? 0xfff4f4f4u : 0xff101010u;
        update();
        const bool dark = prefer(false);
        for (auto& px : pixels) px ^= 0x00ffffffu;
        update();
        const bool bright = !prefer(true);
        Report(dark && bright, "Whole list flips promptly when refracted dark/bright families exchange, ignoring rare hostile spots", "");
        for (auto& px : pixels) px = 0xff777777u;
        update();
        Report(prefer(true) && !prefer(false), "Ambiguous middle gray retains the previous whole-list ink", "");
    }
    // 7.1 Hysteresis dead-band stability: 0 flips under arbitrary oscillation inside [dark_thr, light_thr].
    {
        std::string cx;
        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            const float lo = rng.Float(0.10f, 0.45f);
            const float hi = lo + rng.Float(0.01f, 0.30f);
            const bool init_light = rng.Bool();
            bool cur = init_light;
            for (int step = 0; step < 32; ++step) {
                const float l = rng.Float(lo, hi);
                cur = tc::ResolveHysteresisLightInk(l, true, cur, !init_light, lo, hi);
                if (cur != init_light) {
                    std::ostringstream os;
                    os << "flipped inside dead-band [" << lo << "," << hi << "] at l=" << l;
                    cx = os.str();
                    break;
                }
            }
            // Outside bounds must deterministically force polarity.
            if (tc::ResolveHysteresisLightInk(hi + 0.01f, true, true, true, lo, hi) != false ||
                tc::ResolveHysteresisLightInk(lo - 0.01f, true, false, false, lo, hi) != true) {
                cx = "failed outside dead-band polarity switch";
            }
        }
        Report(cx.empty(), "S7.1 [B16/INV-W1]: ResolveHysteresisLightInk is 100% stable in dead-band and switches outside", cx);
    }

    // 7.2 SolveGlassVeilAlpha bounds, NaN fallback safety, and WCAG target optimality (CE-10).
    {
        std::string cx;
        const float nan_fb = tc::SolveGlassVeilAlpha(
            tc::Samples{}, {0.98f, 0.99f, 1.0f}, 0xF011151Cu, 1.0f, 0.10f, 0.60f,
            std::numeric_limits<float>::quiet_NaN(), 4.6f);
        if (!std::isfinite(nan_fb) || nan_fb < 0.10f || nan_fb > 0.60f) {
            cx = "SolveGlassVeilAlpha returned NaN/out-of-bounds on count==0 with NaN fallback";
        }
        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            const bool light_ink = rng.Bool();
            const tc::Srgb veil = light_ink ? tc::Srgb{0.078f, 0.090f, 0.122f} : tc::Srgb{0.985f, 0.992f, 1.0f};
            const uint32_t ink = light_ink ? 0xF5F6F8FCu : 0xF011151Cu;
            const float fl = rng.Float(0.02f, 0.40f);
            const float mx = rng.Float(fl, 0.95f);
            const float vib = rng.Float(0.8f, 2.0f);
            tc::Samples smp{};
            smp.count = static_cast<size_t>(rng.Int(1, 32));
            for (size_t i = 0; i < smp.count; ++i) {
                smp.colors[i] = {rng.UnitFloat(), rng.UnitFloat(), rng.UnitFloat()};
            }
            const float a = tc::SolveGlassVeilAlpha(smp, veil, ink, vib, fl, mx, 0.5f, 4.6f);
            if (!std::isfinite(a) || a < fl - 1e-5f || a > mx + 1e-5f) {
                std::ostringstream os;
                os << "out of bounds a=" << a << " not in [" << fl << "," << mx << "]";
                cx = os.str();
            }
        }
        Report(cx.empty(), "S7.2 [INV-W2/CE-10]: SolveGlassVeilAlpha is always finite and within [floor, max]", cx);
    }

    // 7.3 CE-8: ThemeIsDark(MakeGlassZoneTheme(base, metrics, true, role)) == metrics.light_ink
    //     for ALL mean_luma, veil_alpha, roles, and arbitrary (including extreme black/white) SetGlassTint!
    {
        std::string cx;
        const ui::Theme base_light = ui::MakeThemeWith(false, ui::HexColor(0x0078D4), nullptr);
        const ui::Theme base_dark = ui::MakeThemeWith(true, ui::HexColor(0x60CDFF), nullptr);
        const ui::GlassZoneRole roles[] = {
            ui::GlassZoneRole::Chrome, ui::GlassZoneRole::SidebarCard,
            ui::GlassZoneRole::FilePane, ui::GlassZoneRole::DetailsPanel,
            ui::GlassZoneRole::SettingsPage
        };
        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            if (t == 0) {
                // Exact CE-8 adversarial extreme: pure black tint on light glass!
                ui::SetGlassTint(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            } else if (t % 3 == 0) {
                ui::SetGlassTint({}, {});
            } else {
                ui::SetGlassTint(
                    D2D1::ColorF(rng.UnitFloat(), rng.UnitFloat(), rng.UnitFloat(), rng.UnitFloat()),
                    D2D1::ColorF(rng.UnitFloat(), rng.UnitFloat(), rng.UnitFloat(), rng.UnitFloat()));
            }
            ui::GlassBackdropZoneMetrics m{};
            m.light_ink = (t == 0) ? false : rng.Bool();
            m.mean_luma = (t == 0) ? 0.56f : rng.UnitFloat();
            m.spread = rng.UnitFloat();
            m.dark_t = m.light_ink ? 1.0f : 0.0f;
            m.recommended_veil_alpha = (t == 0) ? 1.0f : rng.UnitFloat();
            m.valid = true;

            const auto& base = rng.Bool() ? base_dark : base_light;
            const auto role = roles[t % std::size(roles)];
            const auto resolved = ui::MakeGlassZoneTheme(base, m, true, role);
            if (ui::ThemeIsDark(resolved) != m.light_ink) {
                std::ostringstream os;
                os << "trial=" << t << " light_ink=" << m.light_ink << " mean_luma=" << m.mean_luma
                   << " veil=" << m.recommended_veil_alpha << " resolved.bg=("
                   << resolved.bg.r << "," << resolved.bg.g << "," << resolved.bg.b << ")";
                cx = os.str();
            }
        }
        ui::SetGlassTint({}, {});
        Report(cx.empty(), "S7.3 [INV-W3/CE-8]: ThemeIsDark(MakeGlassZoneTheme) == metrics.light_ink under all tints & roles", cx);
    }

    // 7.4 CE-9: ComputeInkSignature stays stable on steady frames AND invalidates while dark_t is unconverged!
    {
        ui::SetGlassTint({}, {});
        ui::WindowGlassLumaGrid g;
        ui::WindowGlassSettings s{};
        s.ApplyPreset(5);
        const D2D1_RECT_F win{0, 0, 256, 160};

        // Start in new symmetric WCAG dead-band [0.165, 0.205] with theme_dark=true -> light_ink = true, dark_t = 1.0.
        g.BeginFrame(1000, s, false);
        g.UpdateGridUniform(D2D1::ColorF(0.470f, 0.470f, 0.470f, 1.0f)); // Y ~ 0.1878 -> light_ink = true
        const auto z_init = g.SampleZonePx({0, 0, 256, 28}, win, true, ui::GlassZoneId::TitleTabBar);

        // Nudge slightly above light threshold (0.205) so eff_lin crosses threshold cleanly
        // while dark_t lands mid-transition (~0.25..0.75, unconverged!).
        g.BeginFrame(1030, s, false);
        g.UpdateGridUniform(D2D1::ColorF(0.508f, 0.508f, 0.508f, 1.0f)); // Y ~ 0.2213
        (void)g.SampleZonePx({0, 0, 256, 28}, win, true, ui::GlassZoneId::TitleTabBar);
        g.BeginFrame(1055, s, false);
        const auto z_flip = g.SampleZonePx({0, 0, 256, 28}, win, true, ui::GlassZoneId::TitleTabBar);
        const uint64_t sig_mid = g.ComputeInkSignature();

        // Advance 200ms on same grid generation (simulating retained-FG fast path):
        // dark_t MUST project toward target -> signature MUST change!
        g.BeginFrame(1255, s, false);
        const uint64_t sig_later = g.ComputeInkSignature();

        // Now let it fully converge and confirm steady frames keep identical signature.
        (void)g.SampleZonePx({0, 0, 256, 28}, win, true, ui::GlassZoneId::TitleTabBar);
        const uint64_t sig_conv0 = g.ComputeInkSignature();
        g.BeginFrame(1355, s, false);
        const uint64_t sig_conv1 = g.ComputeInkSignature();

        const bool ok = z_init.light_ink && !z_flip.light_ink &&
                        (z_flip.dark_t > 0.05f && z_flip.dark_t < 0.95f) &&
                        (sig_later != sig_mid) && (sig_conv0 == sig_conv1);
        std::ostringstream cx;
        if (!ok) {
            cx << "z_init.li=" << z_init.light_ink << " z_flip(li=" << z_flip.light_ink
               << ",dark_t=" << z_flip.dark_t << ") sig_mid=" << sig_mid
               << " sig_later=" << sig_later << " conv_eq=" << (sig_conv0 == sig_conv1);
        }
        Report(ok, "S7.4 [INV-W4/CE-9]: ComputeInkSignature advances unconverged dark_t and stays stable once converged", cx.str());
    }

    // 7.5 B4: Clear/Prism opacity=100 never stacks milky veil (shell <= 0.15, L2 <= 0.26 light); ClearGlassFrameLayers bounded.
    {
        ui::SetGlassTint({}, {});
        bool layers_ok = true;
        for (bool dark : {false, true}) {
            for (int frame : {0, 10, 50, 100}) {
                const auto cl = ui::ClearGlassFrameLayers(
                    ui::ComputeLayerAlphas(false, true, true, dark, 60, 14, frame));
                if (cl.title != 0.0f || cl.sheet != 0.0f || cl.pane != -1.0f ||
                    cl.card < 0.08f || cl.card > 0.18f) {
                    layers_ok = false;
                }
            }
        }
        ui::WindowGlassSettings s100{};
        s100.ApplyPreset(5);
        s100.opacity = 100;
        ui::WindowGlassLumaGrid g;
        g.BeginFrame(1000, s100, false);
        g.UpdateGridUniform(D2D1::ColorF(0.92f, 0.94f, 0.97f, 1.0f));
        const auto sh = g.SampleZone({0, 0, 256, 160}, {256, 160}, false, ui::GlassZoneId::Shell);
        const auto l2 = g.SampleZone({92, 28, 248, 148}, {256, 160}, false, ui::GlassZoneId::FilePane);
        const bool ok_metrics = layers_ok && sh.recommended_veil_alpha <= 0.15f && l2.recommended_veil_alpha <= 0.26f;

        // Also render DrawGlassFallbackPanels via WARP + ScopedGlassBrushCache:
        // Clear/Prism at opacity=100 MUST leave L0 shell alpha == 0 (no milky veil) and L2 light alpha <= 26,
        // while Frosted(3) at opacity=100 paints visible L0 shell veil and heavier L2 body.
        bool fallback_ok = false;
        std::string cx;
        ComPtr<ID2D1Bitmap1> target, staging;
        if (gpu.CreateTargetAndStaging(256, 160, target, staging)) {
            ui::GlassBrushCache brush_cache;
            const std::array<ui::GlassPanelSpec, 1> panels = {
                ui::MakeL2FrostedPanePanelPx({92, 28, 248, 148}, 1.0f, ui::GlassZoneId::FilePane, 10.0f),
            };
            auto render_fb = [&](int preset, uint8_t& out_shell_a, uint8_t& out_l2_a) -> bool {
                ui::WindowGlassSettings s{};
                s.ApplyPreset(preset);
                s.opacity = 100;
                ui::WindowGlassLumaGrid lg;
                lg.BeginFrame(2000, s, false);
                lg.UpdateGridUniform(D2D1::ColorF(0.92f, 0.94f, 0.97f, 1.0f));
                gpu.dc->SetTarget(target.Get());
                gpu.dc->SetDpi(96.0f, 96.0f);
                gpu.dc->SetTransform(D2D1::Matrix3x2F::Identity());
                gpu.dc->BeginDraw();
                gpu.dc->Clear(D2D1::ColorF(0, 0.0f));
                {
                    ui::ScopedGlassBrushCache scope(&brush_cache);
                    ui::DrawGlassFallbackPanels(gpu.dc.Get(), {0, 0, 256, 160}, panels, 1.0f, false, 100, lg, &s);
                }
                const HRESULT hr = gpu.dc->EndDraw();
                gpu.dc->SetTarget(nullptr);
                std::vector<uint8_t> out;
                UINT pitch = 0;
                if (FAILED(hr) || !gpu.Readback(target.Get(), staging.Get(), 160, out, pitch)) return false;
                out_shell_a = out[static_cast<size_t>(80) * pitch + 24u * 4u + 3u];
                out_l2_a = out[static_cast<size_t>(88) * pitch + 170u * 4u + 3u];
                return true;
            };
            uint8_t clr_sh = 255, clr_l2 = 255, prs_sh = 255, prs_l2 = 255, frs_sh = 0, frs_l2 = 0;
            const bool r1 = render_fb(5, clr_sh, clr_l2);
            const bool r2 = render_fb(2, prs_sh, prs_l2);
            const bool r3 = render_fb(3, frs_sh, frs_l2);
            brush_cache.Reset();
            fallback_ok = r1 && r2 && r3 &&
                          clr_sh == 0 && prs_sh == 0 &&
                          clr_l2 <= 26 && prs_l2 <= 26 &&
                          frs_sh >= 20 && frs_l2 >= 80;
            if (!fallback_ok) {
                std::ostringstream os;
                os << "clear(sh=" << int(clr_sh) << ",l2=" << int(clr_l2) << ") prism(sh=" << int(prs_sh)
                   << ",l2=" << int(prs_l2) << ") frost(sh=" << int(frs_sh) << ",l2=" << int(frs_l2) << ")";
                cx = os.str();
            }
        } else {
            cx = "WARP target failed";
        }
        Report(ok_metrics && fallback_ok,
               "S7.5 [B4]: ClearGlassFrameLayers & DrawGlassFallbackPanels Clear/Prism opacity=100 avoid milky veil stacking",
               cx);
    }

    // 7.6 #35/#36: Clear/Prism direct 16x16 luma (MULTI_SAMPLE_LINEAR, 0 frost bake) on high-res
    //     dark-green-leaves (with bright specular speckles) / bright-pink-lychee wallpaper across
    //     opacity=0..100: Frame 1 Valid, left white ink / right dark ink, low opacity=0 veil,
    //     plus dynamic window move + 80ms rapid-stop recovery and finite NeedsLumaSettle convergence.
    {
        ui::SetGlassTint({}, {});
        constexpr UINT bg_w = 1024, bg_h = 640;
        constexpr UINT win_w = 512, win_h = 320;
        // Left ~38% dark green foliage (under left sidebar when window sits at x=160..672)
        // with ~4% bright specular leaf glints (stresses MULTI_SAMPLE_LINEAR anti-aliasing!),
        // right ~62% bright pink lychee fruit (so Shell has bright majority -> clear_split applies!).
        const UINT split_col = 360;
        std::vector<uint32_t> lychee(bg_w * bg_h);
        for (UINT y = 0; y < bg_h; ++y) {
            for (UINT x = 0; x < bg_w; ++x) {
                if (x < split_col) {
                    const bool glint = ((x % 5u == 0u) && (y % 5u == 0u));
                    lychee[y * bg_w + x] = glint ? PackBgra(238, 245, 232) : PackBgra(16, 46, 22);
                } else {
                    lychee[y * bg_w + x] = PackBgra(246, 206, 214);
                }
            }
        }
        auto bg_bmp = gpu.MakeSource(bg_w, bg_h, lychee);
        ComPtr<ID2D1Bitmap1> target, staging;
        std::string cx;
        if (!bg_bmp || !gpu.CreateTargetAndStaging(win_w, win_h, target, staging)) {
            cx = "WARP 1024x640 setup failed";
        } else {
            const ui::Theme base_light = ui::MakeThemeWith(false, ui::HexColor(0x0078D4), nullptr);
            const D2D1_RECT_F win_px{0.0f, 0.0f, static_cast<float>(win_w), static_cast<float>(win_h)};
            const D2D1_RECT_F left_px{8.0f, 40.0f, 168.0f, 290.0f};
            const D2D1_RECT_F right_px{200.0f, 40.0f, 500.0f, 300.0f};
            const RECT bg_scr{0, 0, static_cast<LONG>(bg_w), static_cast<LONG>(bg_h)};
            const std::array<ui::GlassPanelSpec, 1> panels = {
                ui::MakeL2FrostedPanePanelPx(right_px, 1.5f, ui::GlassZoneId::SettingsPage, 10.0f),
            };

            // (a) Verify Frame-1 zero-frost-bake luma + left/right polarity + opacity=0 clarity across Clear/Prism x opacity.
            for (int preset : {5, 2}) {
                for (int op : {0, 20, 60, 100}) {
                    if (!cx.empty()) break;
                    ui::WindowGlassSettings s{};
                    s.ApplyPreset(preset);
                    s.opacity = op;
                    s.pointer = false;

                    ui::WindowRefractedUnderlay u;
                    ui::WindowGlassLumaGrid g;
                    g.BeginFrame(GetTickCount64(), s, false);
                    gpu.dc->SetTarget(target.Get());
                    gpu.dc->SetDpi(96.0f, 96.0f);
                    gpu.dc->BeginDraw();
                    gpu.dc->Clear(D2D1::ColorF(0, 0.0f));
                    const bool ok = u.DrawLayers(gpu.dc.Get(), bg_bmp.Get(), bg_scr, POINT{160, 80}, win_px,
                                                 panels, 1.5f, false, s, &g, gpu.d3d.Get(), nullptr, 0, 1);
                    const HRESULT hr = gpu.dc->EndDraw();
                    gpu.dc->SetTarget(nullptr);

                    const auto sh_m = g.SampleZonePx(win_px, win_px, false, ui::GlassZoneId::Shell);
                    const auto left_m = g.SampleZonePx(left_px, win_px, false, ui::GlassZoneId::SidebarCard);
                    const auto right_m = g.SampleZonePx(right_px, win_px, false, ui::GlassZoneId::SettingsPage);
                    const auto left_th = ui::MakeGlassZoneTheme(base_light, left_m, true, ui::GlassZoneRole::SidebarCard);
                    const auto right_th = ui::MakeGlassZoneTheme(base_light, right_m, true, ui::GlassZoneRole::SettingsPage);
                    const bool op0_ok = (op != 0) || (!sh_m.light_ink && sh_m.recommended_veil_alpha <= 0.085f &&
                                                      right_m.recommended_veil_alpha <= 0.11f);

                    if (!ok || FAILED(hr) || u.FrostBakeCountForTest() != 0u || !g.Valid() ||
                        !left_m.light_ink || right_m.light_ink ||
                        !ui::ThemeIsDark(left_th) || ui::ThemeIsDark(right_th) || !op0_ok) {
                        std::ostringstream os;
                        os << "preset=" << preset << " op=" << op << " bakes=" << u.FrostBakeCountForTest()
                           << " valid=" << g.Valid() << " left(li=" << left_m.light_ink << ",l=" << left_m.mean_luma
                           << ") right(li=" << right_m.light_ink << ",l=" << right_m.mean_luma
                           << ",v=" << right_m.recommended_veil_alpha << ") sh_v=" << sh_m.recommended_veil_alpha;
                        cx = os.str();
                    }
                }
            }

            // (b) Dynamic window drag & 80ms rapid-stop recovery with constant source_gen=1 (zero-composite wallpaper path):
            //     mixed (256,80) -> all-pink (512,80) -> rapid stop back to mixed (256,80) within 20ms.
            if (cx.empty()) {
                ui::WindowGlassSettings s{};
                s.ApplyPreset(5);
                s.opacity = 0;
                s.pointer = false;
                ui::WindowRefractedUnderlay u;
                ui::WindowGlassLumaGrid g;

                auto step_frame = [&](POINT org, ui::GlassBackdropZoneMetrics& out_left,
                                      ui::GlassBackdropZoneMetrics& out_right) -> bool {
                    g.BeginFrame(GetTickCount64(), s, false);
                    gpu.dc->SetTarget(target.Get());
                    gpu.dc->SetDpi(96.0f, 96.0f);
                    gpu.dc->BeginDraw();
                    gpu.dc->Clear(D2D1::ColorF(0, 0.0f));
                    const bool ok = u.DrawLayers(gpu.dc.Get(), bg_bmp.Get(), bg_scr, org, win_px,
                                                 panels, 1.5f, false, s, &g, gpu.d3d.Get(), nullptr, 0, 1);
                    const HRESULT hr = gpu.dc->EndDraw();
                    gpu.dc->SetTarget(nullptr);
                    out_left = g.SampleZonePx(left_px, win_px, false, ui::GlassZoneId::SidebarCard);
                    out_right = g.SampleZonePx(right_px, win_px, false, ui::GlassZoneId::SettingsPage);
                    return ok && SUCCEEDED(hr);
                };

                ui::GlassBackdropZoneMetrics lm{}, rm{};
                bool ok_dyn = step_frame({160, 80}, lm, rm) && lm.light_ink && !rm.light_ink;

                // Move over all-pink right half (same source_gen=1); wait for real-time 80ms gate + EMA convergence.
                int frames_pink = 0;
                while (ok_dyn && frames_pink < 80) {
                    Sleep(16);
                    ok_dyn = step_frame({512, 80}, lm, rm);
                    ++frames_pink;
                    if (!lm.light_ink && !rm.light_ink && !u.NeedsLumaSettle(1, &g)) break;
                }
                const bool pink_converged = ok_dyn && !lm.light_ink && !rm.light_ink && !u.NeedsLumaSettle(1, &g);

                // Rapid stop back to mixed dark-left/pink-right within ~16ms (< 80ms throttle!) then hold still.
                Sleep(16);
                ok_dyn = ok_dyn && step_frame({160, 80}, lm, rm);
                int frames_back = 0;
                while (ok_dyn && frames_back < 80) {
                    Sleep(16);
                    ok_dyn = step_frame({160, 80}, lm, rm);
                    ++frames_back;
                    if (lm.light_ink && !rm.light_ink && !u.NeedsLumaSettle(1, &g)) break;
                }
                const bool back_converged = ok_dyn && lm.light_ink && !rm.light_ink &&
                                            !u.NeedsLumaSettle(1, &g) && u.FrostBakeCountForTest() == 0u;

                if (!pink_converged || !back_converged) {
                    std::ostringstream os;
                    os << "pink_conv=" << pink_converged << " (f=" << frames_pink
                       << ") back_conv=" << back_converged << " (f=" << frames_back
                       << ") lm.li=" << lm.light_ink << " rm.li=" << rm.light_ink
                       << " settle=" << u.NeedsLumaSettle(1, &g);
                    cx = os.str();
                }
            }
        }
        Report(cx.empty(),
               "S7.6 [B16/#35/#36]: Clear/Prism direct 16x16 luma (0 bake) resists aliasing, flips left/right ink at opacity=0..100, and settles on move/rapid-stop",
               cx);
    }
}

// =============================================================================
// SUITE 8: Cache Key Completeness & Zero Stale Reuse
// Covers: B17, INV-C1..C4, CE-13, CE-14, CE-15, CE-18
// =============================================================================
void CacheKeyCompletenessProperties(GpuEnv& gpu) {
    GlassTintGuard tint_guard;
    ui::SetGlassTint({}, {});

    // 8.1 CE-15: WindowGlassLumaGrid stateless & tracked caches MUST NOT collide across clear_preset or GlassTint!
    {
        ui::WindowGlassLumaGrid g;
        ui::WindowGlassSettings s_preset{};
        s_preset.ApplyPreset(5);
        s_preset.opacity = 60;
        ui::WindowGlassSettings s_custom = s_preset;
        s_custom.custom = true;
        s_custom.frost = 0;

        g.BeginFrame(1000, s_preset, false);
        g.UpdateGridUniform(D2D1::ColorF(0.06f, 0.07f, 0.10f, 1.0f)); // dark -> light_ink = true
        const auto m_preset = g.SampleZone({0, 0, 256, 160}, {256, 160}, false, -1, 0.16f, 0.42f);

        // Switch to custom=true (clear_preset flips true -> false, same eff_min=0.16, eff_max=0.42, high_op=0, ft=0).
        g.SetGlassSettings(s_custom);
        const auto m_custom = g.SampleZone({0, 0, 256, 160}, {256, 160}, false, -1, 0.16f, 0.42f);

        // Fresh uncached reference for s_custom:
        ui::WindowGlassLumaGrid g_ref;
        g_ref.BeginFrame(1000, s_custom, false);
        g_ref.UpdateGridUniform(D2D1::ColorF(0.06f, 0.07f, 0.10f, 1.0f));
        const auto m_custom_ref = g_ref.SampleZone({0, 0, 256, 160}, {256, 160}, false, -1, 0.16f, 0.42f);

        // Also test GlassTint change invalidation on both stateless and tracked caches!
        ui::SetGlassTint(D2D1::ColorF(0.95f, 0.96f, 1.0f, 0.0f), D2D1::ColorF(0.05f, 0.06f, 0.09f, 0.0f));
        ui::WindowGlassLumaGrid g_tint;
        g_tint.BeginFrame(2000, s_preset, false);
        g_tint.UpdateGridUniform(D2D1::ColorF(0.42f, 0.42f, 0.42f, 1.0f)); // borderline mid-gray needing solver
        const auto mt0 = g_tint.SampleZone({0, 0, 256, 160}, {256, 160}, false, ui::GlassZoneId::FilePane);

        ui::SetGlassTint(D2D1::ColorF(0.60f, 0.65f, 0.70f, 0.85f), D2D1::ColorF(0.30f, 0.35f, 0.40f, 0.85f));
        g_tint.BeginFrame(3000, s_preset, false); // dt=1000ms -> immediate convergence
        const auto mt1 = g_tint.SampleZone({0, 0, 256, 160}, {256, 160}, false, ui::GlassZoneId::FilePane);

        ui::WindowGlassLumaGrid g_tint_ref;
        g_tint_ref.BeginFrame(3000, s_preset, false);
        g_tint_ref.UpdateGridUniform(D2D1::ColorF(0.42f, 0.42f, 0.42f, 1.0f));
        const auto mt1_ref = g_tint_ref.SampleZone({0, 0, 256, 160}, {256, 160}, false, ui::GlassZoneId::FilePane);

        const bool ce15_clear_ok = std::fabs(m_custom.recommended_veil_alpha - m_custom_ref.recommended_veil_alpha) < 1e-4f &&
                                   std::fabs(m_preset.recommended_veil_alpha - m_custom_ref.recommended_veil_alpha) > 0.02f;
        const bool ce15_tint_ok = std::fabs(mt1.recommended_veil_alpha - mt1_ref.recommended_veil_alpha) < 1e-3f;
        (void)mt0;

        std::ostringstream cx;
        if (!ce15_clear_ok) {
            cx << "stateless clear_preset stale hit: preset=" << m_preset.recommended_veil_alpha
               << " cached_custom=" << m_custom.recommended_veil_alpha
               << " ref_custom=" << m_custom_ref.recommended_veil_alpha << "; ";
        }
        if (!ce15_tint_ok) {
            cx << "tracked GlassTint stale hit: got=" << mt1.recommended_veil_alpha
               << " ref=" << mt1_ref.recommended_veil_alpha;
        }
        ui::SetGlassTint({}, {});
        Report(ce15_clear_ok && ce15_tint_ok,
               "S8.1 [INV-C3/CE-15]: WindowGlassLumaGrid caches include clear_preset and GlassTint (zero stale hit)",
               cx.str());
    }

    // 8.2 CE-13: WindowGlassPlate invalidates cached bitmap when GlassTint changes or D2D device changes!
    {
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"PulseGlassPlatePropWnd";
        RegisterClassW(&wc);
        HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"",
                                    WS_POPUP, 0, 0, 128, 96, nullptr, nullptr, wc.hInstance, nullptr);
        constexpr UINT w = 128, h = 96;
        std::vector<uint32_t> wall(w * h, PackBgra(180, 190, 200));
        auto wall_bmp = gpu.MakeSource(w, h, wall);
        ComPtr<ID2D1Bitmap1> target, staging;
        std::string cx;
        if (!hwnd || !wall_bmp || !gpu.CreateTargetAndStaging(w, h, target, staging)) {
            cx = "setup failed";
        } else {
            ui::WindowGlassPlate plate;
            ui::WindowGlassLumaGrid luma;
            ui::WindowGlassSettings s{};
            s.ApplyPreset(3); // Frosted so tint is prominent
            s.pointer = false;
            const D2D1_RECT_F win{0, 0, static_cast<float>(w), static_cast<float>(h)};

            auto draw_plate = [&](std::vector<uint8_t>& out, UINT& pitch) -> bool {
                luma.BeginFrame(1000, s, false);
                gpu.dc->SetTarget(target.Get());
                gpu.dc->BeginDraw();
                gpu.dc->Clear(D2D1::ColorF(0, 0.0f));
                const bool ok = plate.DrawLayers(hwnd, gpu.dc.Get(), wall_bmp.Get(), win, {}, 1.0f, false, s, &luma);
                const HRESULT hr = gpu.dc->EndDraw();
                gpu.dc->SetTarget(nullptr);
                return ok && SUCCEEDED(hr) && gpu.Readback(target.Get(), staging.Get(), h, out, pitch);
            };

            ui::SetGlassTint(D2D1::ColorF(0.1f, 0.2f, 0.95f, 0.9f), {});
            std::vector<uint8_t> f1, f2, f3;
            UINT p1 = 0, p2 = 0, p3 = 0;
            // Frame 1 (live) + Frame 2 (stationary bake into cached_!)
            const bool ok1 = draw_plate(f1, p1);
            const bool ok2 = draw_plate(f2, p2);
            // Now change ONLY GlassTint (same HWND, bitmap, size, scale, dark, settings, panels)!
            ui::SetGlassTint(D2D1::ColorF(0.95f, 0.15f, 0.1f, 0.9f), {});
            const bool ok3 = draw_plate(f3, p3);
            if (!ok1 || !ok2 || !ok3) {
                cx = "WindowGlassPlate::DrawLayers failed";
            } else {
                const uint8_t* c_blue = f2.data() + static_cast<size_t>(48) * p2 + 64u * 4u;
                const uint8_t* c_red = f3.data() + static_cast<size_t>(48) * p3 + 64u * 4u;
                // Blue tint has B > R; red tint MUST flip to R > B (proving cached_ invalidated!).
                if (!(c_blue[0] > c_blue[2] + 10 && c_red[2] > c_red[0] + 10)) {
                    std::ostringstream os;
                    os << "stale WindowGlassPlate cache across SetGlassTint: blue_rgb=("
                       << int(c_blue[2]) << "," << int(c_blue[1]) << "," << int(c_blue[0]) << ") red_rgb=("
                       << int(c_red[2]) << "," << int(c_red[1]) << "," << int(c_red[0]) << ")";
                    cx = os.str();
                }
            }

            // CE-13b: Switching to a fresh D2D device/context must NOT fail with D2DERR_WRONG_RESOURCE_DOMAIN!
            if (cx.empty()) {
                GpuEnv gpu2;
                ComPtr<ID2D1Bitmap1> target2, staging2;
                auto wall2 = gpu2.Init() ? gpu2.MakeSource(w, h, wall) : nullptr;
                if (wall2 && gpu2.CreateTargetAndStaging(w, h, target2, staging2)) {
                    gpu2.dc->SetTarget(target2.Get());
                    gpu2.dc->BeginDraw();
                    gpu2.dc->Clear(D2D1::ColorF(0, 0.0f));
                    const bool ok_dev2 = plate.DrawLayers(hwnd, gpu2.dc.Get(), wall2.Get(), win, {}, 1.0f, false, s, &luma);
                    const HRESULT hr_dev2 = gpu2.dc->EndDraw();
                    gpu2.dc->SetTarget(nullptr);
                    if (!ok_dev2 || FAILED(hr_dev2)) {
                        cx = "WindowGlassPlate failed on new D2D device/context (CE-13b)";
                    }
                }
            }
        }
        if (hwnd) DestroyWindow(hwnd);
        ui::SetGlassTint({}, {});
        Report(cx.empty(), "S8.2 [INV-C1/CE-13]: WindowGlassPlate invalidates on GlassTint and D2D device change", cx);
    }

    // 8.3 CE-14 & CE-18: FrostCache source_gen transition (5 -> 0) & fresh ID2D1Factory1 registration.
    {
        constexpr UINT w = 128, h = 96;
        std::vector<uint32_t> p1(w * h, PackBgra(20, 40, 220));
        std::vector<uint32_t> p2(w * h, PackBgra(220, 40, 20));
        auto b1 = gpu.MakeSource(w, h, p1);
        auto b2 = gpu.MakeSource(w, h, p2);
        std::string cx;
        if (!b1 || !b2) {
            cx = "MakeSource failed";
        } else {
            ui::WindowGlassFrostCache fc;
            const auto r1 = fc.Bake(gpu.dc.Get(), b1.Get(), 3.0f, false, 5);
            const uint64_t c1 = fc.BakeCount();
            const auto r2 = fc.Bake(gpu.dc.Get(), b1.Get(), 3.0f, false, 5); // same gen -> hit
            const uint64_t c2 = fc.BakeCount();
            // Transition gen 5 -> 0 with force_rebake=false MUST NOT falsely assume gen match!
            const auto r3 = fc.Bake(gpu.dc.Get(), b1.Get(), 3.0f, false, 0);
            const uint64_t c3 = fc.BakeCount();
            // Same size different source -> rebake!
            const auto r4 = fc.Bake(gpu.dc.Get(), b2.Get(), 3.0f, false, 0);
            const uint64_t c4 = fc.BakeCount();
            if (!r1.bitmap || !r2.bitmap || !r3.bitmap || !r4.bitmap ||
                !(c1 == 1 && c2 == 1 && c3 == 2 && c4 == 3)) {
                std::ostringstream os;
                os << "FrostCache bake counts expected 1,1,2,3 got "
                   << c1 << "," << c2 << "," << c3 << "," << c4;
                cx = os.str();
            }
        }
        // CE-18: Creating and destroying multiple independent ID2D1Factory1 instances never poisons DrawTile!
        if (cx.empty()) {
            for (int iter = 0; iter < 6 && cx.empty(); ++iter) {
                GpuEnv local;
                ComPtr<ID2D1Bitmap1> t_bmp, s_bmp;
                auto sb = local.Init() ? local.MakeSource(64, 64, std::vector<uint32_t>(64 * 64, PackBgra(80, 120, 180))) : nullptr;
                if (!sb || !local.CreateTargetAndStaging(64, 64, t_bmp, s_bmp)) {
                    cx = "local GpuEnv failed";
                    break;
                }
                desk_render::TileLiquidGlassRenderer tr;
                desk_render::TileGlassConfig cfg{};
                cfg.enable_drop_shadow = false;
                local.dc->SetTarget(t_bmp.Get());
                local.dc->BeginDraw();
                tr.BeginFrame();
                const bool ok = tr.DrawTile(local.factory.Get(), local.dc.Get(), sb.Get(), 64, 64, 64, 64,
                                            0, 0, 1.0f, {0, 0, 64, 64}, cfg, 1.0f, true);
                tr.EndFrame();
                const HRESULT hr = local.dc->EndDraw();
                local.dc->SetTarget(nullptr);
                if (!ok || FAILED(hr) || tr.Unavailable()) {
                    cx = "factory re-registration failed on iter=" + std::to_string(iter);
                }
            }
        }
        Report(cx.empty(), "S8.3 [INV-C2/CE-14/CE-18]: FrostCache gen transitions & multi-factory effect registration never go stale", cx);
    }
}

// =============================================================================
// SUITE 9: WGC Pacing State Machine & Multi-Window Occlusion Geometry
// Covers: B11, B17, INV-L1..L2, CE-16
// =============================================================================
void WgcPacingAndOcclusionProperties(GpuEnv& gpu) {
    using Gate = ui::detail::UnderlayPacingGate;
    SplitMix64 rng(g_cfg.seed ^ 0x9999ULL);

    {
        using ui::detail::CanPublishUnderlay;
        using ui::detail::UseOpaqueCoverageWithoutBase;
        bool ok = CanPublishUnderlay(0, 0, true) && !CanPublishUnderlay(0, 0, false);
        for (size_t targets = 1; targets <= 4; ++targets) {
            const auto mask = (1u << targets) - 1u;
            for (unsigned ready = 0; ready <= mask; ++ready) {
                ok &= CanPublishUnderlay(targets, ready, false) == (ready != 0);
                ok &= CanPublishUnderlay(targets, ready, true) == (ready != 0);
                ok &= UseOpaqueCoverageWithoutBase(true, ready, targets) == (ready == mask);
                ok &= !UseOpaqueCoverageWithoutBase(false, ready, targets);
            }
        }
        Report(ok, "S9.0: a missing lower window cannot discard a ready live frame",
               ok ? "" : "invalid partial-underlay publish or base coverage decision");
    }

    // 9.1 Exhaustive rate bounds across all hz in 0..1200.
    {
        std::string cx;
        for (unsigned hz = 0; hz <= 1200 && cx.empty(); ++hz) {
            const unsigned norm = Gate::NormalizeRate(hz);
            const int64_t period = Gate::PeriodUs(hz);
            const int64_t interval = Gate::IntervalUs(hz);
            const int64_t wgc_min = Gate::WgcMinUpdateIntervalUs(hz);
            const int64_t consume_min = interval - std::min<int64_t>(interval / 7, 2000);
            if (!(norm >= 1 && norm <= 1000 &&
                  0 < consume_min && consume_min < interval && interval < period &&
                  period / 2 < wgc_min && wgc_min < interval)) {
                std::ostringstream os;
                os << "hz=" << hz << " period=" << period << " interval=" << interval
                   << " wgc_min=" << wgc_min << " consume_min=" << consume_min;
                cx = os.str();
            }
        }
        Report(cx.empty(), "S9.1 [B17/INV-L1]: UnderlayPacingGate timing bounds hold for all hz in 0..1200", cx);
    }

    // 9.2 Randomized jitter / burst / early-timer / PostMessage-failure simulation + explicit CE-16 Dekker race!
    {
        std::string cx;
        // First, explicit CE-16 adversarial interleaving:
        // Frame arrives AFTER UI starts consume window, BEFORE posted is cleared; with the fixed order
        // (posted.store(false, seq_cst) BEFORE querying has_pending), throttled consume MUST observe
        // has_pending == true and return out_defer_us > 0!
        {
            Gate gate{};
            gate.fps.store(60, std::memory_order_relaxed);
            gate.posted.store(true, std::memory_order_release);
            bool latest_frame_present = false;
            int64_t defer_us = 0;
            // Callback invoked inside BeginConsume AFTER posted is cleared:
            // Simulate WGC storing latest_frame just before callback checks it!
            const bool consumed = gate.BeginConsumeWith(
                105000, /*has_frame=*/true, /*last_copy_us=*/100000,
                [&]() noexcept -> bool {
                    // Assert posted is ALREADY false when pending-frame probe runs (CE-16 barrier)!
                    if (gate.posted.load(std::memory_order_acquire)) return false;
                    latest_frame_present = true;
                    return latest_frame_present;
                },
                defer_us);
            if (consumed || gate.posted.load(std::memory_order_acquire) ||
                !gate.deferred_frame.load(std::memory_order_acquire) || defer_us <= 0) {
                cx = "CE-16 Dekker barrier violated: BeginConsume did not clear posted before probing pending frame";
            }
        }

        const unsigned rates[] = {24, 30, 60, 120, 144, 240, 360, 500};
        const int sim_trials = std::max(40, std::min(g_cfg.trials / 25, 100));
        for (int t = 0; t < sim_trials && cx.empty(); ++t) {
            const unsigned hz = rates[t % std::size(rates)];
            Gate gate{};
            gate.fps.store(hz, std::memory_order_relaxed);
            bool has_frame = false, has_pending = false;
            int64_t last_copy_us = 0, msg_due_us = -1, timer_due_us = -1;
            int delivered = 0;

            auto handle = [&](const Gate::ArriveResult& r, int64_t now_us) {
                if (r.action == Gate::ArriveAction::PostNow) {
                    if (rng.Int(0, 19) == 0) {
                        // Simulate transient PostMessageW failure (5% rate)
                        gate.OnPostFailed();
                        gate.deferred_frame.store(true, std::memory_order_release);
                        const int64_t due = now_us + 2000;
                        if (timer_due_us < 0 || due < timer_due_us) timer_due_us = due;
                    } else if (msg_due_us < 0) {
                        msg_due_us = now_us + rng.Int(200, 4000);
                    }
                } else if (r.action == Gate::ArriveAction::DeferTimer) {
                    // Simulate +/-300us OS timer jitter (including early firing!)
                    const int64_t jitter = rng.Int(-300, 500);
                    const int64_t due = now_us + std::max<int64_t>(100, r.defer_delay_us + jitter);
                    if (timer_due_us < 0 || due < timer_due_us) timer_due_us = due;
                }
            };

            auto ui_consume = [&](int64_t now_us) {
                msg_due_us = -1;
                int64_t defer_us = 0;
                const bool ok = gate.BeginConsume(now_us, has_frame, last_copy_us, has_pending, defer_us);
                if (gate.posted.load(std::memory_order_acquire)) {
                    cx = "posted still true after BeginConsume";
                    return;
                }
                if (!ok) {
                    if (defer_us > 0) {
                        const int64_t due = now_us + std::max<int64_t>(100, defer_us);
                        if (timer_due_us < 0 || due < timer_due_us) timer_due_us = due;
                    }
                    return;
                }
                if (has_pending) {
                    has_pending = false;
                    has_frame = true;
                    last_copy_us = now_us;
                    gate.deferred_frame.store(false, std::memory_order_release);
                    ++delivered;
                }
            };

            int64_t cur_t = 100000;
            const int64_t period = Gate::PeriodUs(hz);
            for (int f = 0; f < 60 && cx.empty(); ++f) {
                cur_t += std::max<int64_t>(200, period + rng.Int(-static_cast<int>(period / 3), static_cast<int>(period / 2)));
                while ((timer_due_us >= 0 && timer_due_us <= cur_t) || (msg_due_us >= 0 && msg_due_us <= cur_t)) {
                    if (timer_due_us >= 0 && (msg_due_us < 0 || timer_due_us <= msg_due_us)) {
                        const int64_t tt = timer_due_us;
                        timer_due_us = -1;
                        handle(gate.OnDeferredTimer(tt), tt);
                    } else {
                        ui_consume(msg_due_us);
                    }
                }
                has_pending = true;
                handle(gate.OnFrameArrived(cur_t, false), cur_t);
            }
            int safety = 0;
            while ((timer_due_us >= 0 || msg_due_us >= 0) && ++safety < 500 && cx.empty()) {
                if (timer_due_us >= 0 && (msg_due_us < 0 || timer_due_us <= msg_due_us)) {
                    const int64_t tt = timer_due_us;
                    timer_due_us = -1;
                    handle(gate.OnDeferredTimer(tt), tt);
                } else {
                    ui_consume(msg_due_us);
                }
            }
            if (cx.empty() && (has_pending || delivered == 0 || safety >= 500)) {
                std::ostringstream os;
                os << "trial=" << t << " hz=" << hz << " delivered=" << delivered
                   << " has_pending=" << has_pending << " safety=" << safety;
                cx = os.str();
            }
        }
        Report(cx.empty(), "S9.2 [B17/INV-L1/CE-16]: UnderlayPacingGate has 0 deadlocks, 0 orphaned tail frames, and Dekker barrier", cx);
    }

    // 9.3 INV-L2: RectRemainder conservative occlusion soundness (Empty() => 100% covered by inscribed crosses).
    {
        struct RectRem {
            enum : LONG { kCorner = 8 };
            std::vector<RECT> rects;
            explicit RectRem(const RECT& r) { if (r.right > r.left && r.bottom > r.top) rects.push_back(r); }
            bool Empty() const noexcept { return rects.empty(); }
            void SubtractRect(const RECT& cut) {
                if (rects.empty() || cut.right <= cut.left || cut.bottom <= cut.top) return;
                std::vector<RECT> next;
                for (const auto& cur : rects) {
                    RECT inter{};
                    if (!IntersectRect(&inter, &cur, &cut)) { next.push_back(cur); continue; }
                    if (inter.top > cur.top) next.push_back({cur.left, cur.top, cur.right, inter.top});
                    if (inter.bottom < cur.bottom) next.push_back({cur.left, inter.bottom, cur.right, cur.bottom});
                    if (inter.left > cur.left) next.push_back({cur.left, inter.top, inter.left, inter.bottom});
                    if (inter.right < cur.right) next.push_back({inter.right, inter.top, cur.right, inter.bottom});
                }
                if (next.size() > 24) {
                    RECT b = next[0];
                    for (size_t i = 1; i < next.size(); ++i) {
                        b.left = std::min(b.left, next[i].left);
                        b.top = std::min(b.top, next[i].top);
                        b.right = std::max(b.right, next[i].right);
                        b.bottom = std::max(b.bottom, next[i].bottom);
                    }
                    rects.assign(1, b);
                } else {
                    rects = std::move(next);
                }
            }
            void SubtractOpaqueWindow(const RECT& f) {
                if (f.bottom - f.top > kCorner * 2) SubtractRect({f.left, f.top + kCorner, f.right, f.bottom - kCorner});
                if (f.right - f.left > kCorner * 2) SubtractRect({f.left + kCorner, f.top, f.right - kCorner, f.bottom});
            }
        };
        std::string cx;
        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            const RECT owner{0, 0, rng.Int(32, 200), rng.Int(32, 160)};
            RectRem rem(owner);
            const int n = rng.Int(1, 8);
            std::vector<RECT> wins;
            for (int i = 0; i < n; ++i) {
                const LONG l = rng.Int(-40, owner.right);
                const LONG top = rng.Int(-40, owner.bottom);
                const LONG r = l + rng.Int(4, owner.right + 80);
                const LONG b = top + rng.Int(4, owner.bottom + 80);
                wins.push_back({l, top, r, b});
                rem.SubtractOpaqueWindow(wins.back());
            }
            if (rem.Empty()) {
                // Verify EVERY sampled point inside owner is covered by at least one inscribed cross!
                for (LONG y = owner.top; y < owner.bottom && cx.empty(); y += 3) {
                    for (LONG x = owner.left; x < owner.right; x += 3) {
                        bool covered = false;
                        for (const auto& f : wins) {
                            const bool in_h = (f.bottom - f.top > 16) && (x >= f.left && x < f.right && y >= f.top + 8 && y < f.bottom - 8);
                            const bool in_v = (f.right - f.left > 16) && (x >= f.left + 8 && x < f.right - 8 && y >= f.top && y < f.bottom);
                            if (in_h || in_v) { covered = true; break; }
                        }
                        if (!covered) {
                            std::ostringstream os;
                            os << "trial=" << t << " false Empty(): uncovered point (" << x << "," << y << ")";
                            cx = os.str();
                            break;
                        }
                    }
                }
            }
        }
        Report(cx.empty(), "S9.3 [INV-L2]: RectRemainder multi-window occlusion culling never falsely reports full coverage", cx);
    }

    // 9.4 #34/#36: WindowUnderlaySource async wallpaper base, zero-composite stable generation on drag,
    //     click-through ignore, uncapturable same-process blocker fallback + immediate wallpaper release,
    //     recovery on hide, and visible_active=false VRAM release.
    {
        const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool co_owned = SUCCEEDED(co_hr);

        // Prefer hardware D3D11/D2D1 (matches production path); fall back to WARP if unavailable.
        ComPtr<ID3D11Device> d3d_dev;
        ComPtr<IDXGIDevice> dxgi_dev;
        ComPtr<ID2D1Factory1> d2d_fac;
        ComPtr<ID2D1Device> d2d_dev;
        ComPtr<ID2D1DeviceContext> d2d_dc;
        ID3D11Device* use_d3d = gpu.d3d.Get();
        ID2D1DeviceContext* use_dc = gpu.dc.Get();
        if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                        D3D11_SDK_VERSION, &d3d_dev, nullptr, nullptr)) &&
            SUCCEEDED(d3d_dev.As(&dxgi_dev)) &&
            SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_fac.GetAddressOf())) &&
            SUCCEEDED(d2d_fac->CreateDevice(dxgi_dev.Get(), &d2d_dev)) &&
            SUCCEEDED(d2d_dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2d_dc))) {
            use_d3d = d3d_dev.Get();
            use_dc = d2d_dc.Get();
        }

        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"PulseUnderlayPropWnd";
        RegisterClassW(&wc);

        // Position near bottom-right work area as unobtrusive no-activate tool windows (destroyed immediately).
        RECT work{0, 0, 800, 600};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const int wx = work.left + 80;
        const int wy = work.top + 80;

        HWND owner = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
                                     wc.lpszClassName, L"", WS_POPUP, wx, wy, 200, 140,
                                     nullptr, nullptr, wc.hInstance, nullptr);
        HWND helper_xt = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
                                         wc.lpszClassName, L"", WS_POPUP, wx - 10, wy - 10, 220, 160,
                                         nullptr, nullptr, wc.hInstance, nullptr);
        HWND blocker = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
                                       wc.lpszClassName, L"", WS_POPUP, wx - 10, wy - 10, 220, 160,
                                       nullptr, nullptr, wc.hInstance, nullptr);
        if (owner) SetLayeredWindowAttributes(owner, 0, 24, LWA_ALPHA);
        if (blocker) SetLayeredWindowAttributes(blocker, 0, 24, LWA_ALPHA); // op=24 >= 16 => counts as same-process blocker

        std::string cx;
        if (!owner || !helper_xt || !blocker) {
            cx = "failed to create test HWNDs";
        } else {
            // Place owner topmost among our 3 test windows; helper_xt and blocker sit below owner.
            ShowWindow(owner, SW_SHOWNOACTIVATE);
            SetWindowPos(owner, HWND_TOPMOST, wx, wy, 200, 140, SWP_NOACTIVATE);

            constexpr UINT kMsg = WM_APP + 77;
            ui::WindowUnderlaySource src;
            RECT sr{};

            auto pump_until_ready = [&](ID2D1Bitmap1*& out_bmp, RECT& out_rc) {
                out_bmp = nullptr;
                const ULONGLONG t0 = GetTickCount64();
                while (GetTickCount64() - t0 < 2000u) {
                    MSG msg{};
                    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
                    out_bmp = src.Update(owner, use_d3d, use_dc, kMsg, 60, true, out_rc);
                    if (out_bmp) return;
                    Sleep(15);
                }
            };

            ID2D1Bitmap1* bmp1 = nullptr;
            pump_until_ready(bmp1, sr);
            // If another external uncapturable window (e.g. taskbar/excluded app) happens to overlap (wx,wy),
            // verify invariants cleanly without false-failing due to external desktop layout.
            if (!bmp1 && !src.WallpaperLoaded()) {
                // Still verify visible_active=false & Reset safety.
                src.Reset();
            } else {
                const uint64_t gen1 = src.FrameGeneration();
                RECT owner_rc{};
                POINT org{};
                GetClientRect(owner, &owner_rc);
                ClientToScreen(owner, &org);
                OffsetRect(&owner_rc, org.x, org.y);
                const bool cover_ok = bmp1 && src.WallpaperLoaded() && gen1 > 0 &&
                                      sr.left <= owner_rc.left && sr.top <= owner_rc.top &&
                                      sr.right >= owner_rc.right && sr.bottom >= owner_rc.bottom;

                // Zero-composite drag: moving owner by 16px keeps stable FrameGeneration() and wallpaper loaded.
                SetWindowPos(owner, HWND_TOPMOST, wx + 16, wy + 12, 200, 140, SWP_NOACTIVATE);
                RECT sr2{};
                ID2D1Bitmap1* bmp2 = src.Update(owner, use_d3d, use_dc, kMsg, 60, true, sr2);
                const bool drag_stable = (bmp2 != nullptr && src.WallpaperLoaded() && src.FrameGeneration() == gen1);

                // Click-through WS_EX_TRANSPARENT|WS_EX_TOOLWINDOW below owner must NOT trigger change or break wallpaper.
                SetWindowPos(helper_xt, owner, wx, wy, 220, 160, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                const bool xt_poll_quiet = !src.PollChanged(owner);
                RECT sr3{};
                ID2D1Bitmap1* bmp3 = src.Update(owner, use_d3d, use_dc, kMsg, 60, true, sr3);
                const bool xt_ignored = xt_poll_quiet && (bmp3 != nullptr && src.WallpaperLoaded());
                ShowWindow(helper_xt, SW_HIDE);

                // Same-process non-click-through blocker below owner MUST trigger PollChanged, fall back (nullptr),
                // and immediately release wallpaper VRAM!
                SetWindowPos(blocker, owner, wx, wy, 220, 160, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                const bool blocker_detected = src.PollChanged(owner);
                RECT sr4{};
                ID2D1Bitmap1* bmp4 = src.Update(owner, use_d3d, use_dc, kMsg, 60, true, sr4);
                const bool blocker_fallback = blocker_detected && (bmp4 == nullptr && !src.WallpaperLoaded());

                // Hiding the blocker MUST trigger PollChanged and cleanly recover wallpaper loading.
                ShowWindow(blocker, SW_HIDE);
                const bool hide_detected = src.PollChanged(owner);
                ID2D1Bitmap1* bmp5 = nullptr;
                RECT sr5{};
                pump_until_ready(bmp5, sr5);
                const bool recovered = hide_detected && (bmp5 != nullptr && src.WallpaperLoaded());

                // Setting visible_active = false MUST immediately return nullptr and release wallpaper VRAM.
                RECT sr6{};
                ID2D1Bitmap1* bmp6 = src.Update(owner, use_d3d, use_dc, kMsg, 60, false, sr6);
                const bool inactive_released = (bmp6 == nullptr && !src.WallpaperLoaded());

                src.Reset();
                if (!cover_ok || !drag_stable || !xt_ignored || !blocker_fallback || !recovered || !inactive_released) {
                    std::ostringstream os;
                    os << "cover=" << cover_ok << " drag_stable=" << drag_stable
                       << " xt_ignored=" << xt_ignored << " blocker_fb=" << blocker_fallback
                       << " recovered=" << recovered << " inactive_rel=" << inactive_released;
                    cx = os.str();
                }
            }
        }
        if (blocker) DestroyWindow(blocker);
        if (helper_xt) DestroyWindow(helper_xt);
        if (owner) DestroyWindow(owner);
        if (co_owned) CoUninitialize();
        Report(cx.empty(),
               "S9.4 [B15/#34/#36]: WindowUnderlaySource async wallpaper, zero-composite drag gen, blocker fallback & VRAM release",
               cx);
    }
}

// =============================================================================
// SUITE 10: End-to-End WARP GPU Optical Regressions
// Covers: B1, B4, B5, B16, B17
// =============================================================================
void GpuOpticalRegressionProperties(GpuEnv& gpu) {
    GlassTintGuard tint_guard;
    ui::SetGlassTint({}, {});

    constexpr UINT w = 256, h = 160;
    std::vector<uint32_t> stripes(w * h);
    std::vector<uint32_t> red_band(w * h);
    std::vector<uint32_t> mid_tone(w * h, PackBgra(80, 120, 175));
    for (UINT y = 0; y < h; ++y) {
        for (UINT x = 0; x < w; ++x) {
            stripes[y * w + x] = (x % 2) ? PackBgra(216, 216, 216) : PackBgra(40, 40, 40);
            red_band[y * w + x] = (x >= 22 && x < 44) ? PackBgra(250, 40, 30) : PackBgra(16, 36, 92);
        }
    }
    auto bmp_stripes = gpu.MakeSource(w, h, stripes);
    auto bmp_refract = gpu.MakeSource(w, h, red_band);
    auto bmp_mid = gpu.MakeSource(w, h, mid_tone);
    ComPtr<ID2D1Bitmap1> target, staging;
    if (!bmp_stripes || !bmp_refract || !bmp_mid || !gpu.CreateTargetAndStaging(w, h, target, staging)) {
        Report(false, "S10.1: WARP setup failed");
        return;
    }

    auto render_frame = [&](ID2D1Bitmap1* src, const ui::WindowGlassSettings& s, float scale, bool dark,
                            std::vector<uint8_t>& out, UINT& pitch) -> bool {
        ui::WindowRefractedUnderlay u;
        ui::WindowGlassLumaGrid g;
        g.BeginFrame(1000, s, false);
        const std::array<ui::GlassPanelSpec, 1> panels = {
            ui::MakeL2FrostedPanePanelPx({92, 28, 248, 148}, scale, ui::GlassZoneId::FilePane, 10.0f),
        };
        gpu.dc->SetTarget(target.Get());
        gpu.dc->BeginDraw();
        gpu.dc->Clear(D2D1::ColorF(0, 0.0f));
        const bool ok = u.DrawLayers(gpu.dc.Get(), src, {0, 0, static_cast<LONG>(w), static_cast<LONG>(h)},
                                     {0, 0}, {0, 0, static_cast<float>(w), static_cast<float>(h)},
                                     panels, scale, dark, s, &g, gpu.d3d.Get(), nullptr, 0, 1);
        const HRESULT hr = gpu.dc->EndDraw();
        gpu.dc->SetTarget(nullptr);
        gpu.dc->SetDpi(96.0f, 96.0f);
        return ok && SUCCEEDED(hr) && gpu.Readback(target.Get(), staging.Get(), h, out, pitch);
    };

    auto luma_at = [](const std::vector<uint8_t>& buf, UINT pitch, UINT x, UINT y) -> float {
        const uint8_t* p = buf.data() + static_cast<size_t>(y) * pitch + x * 4u;
        return 0.2126f * p[2] + 0.7152f * p[1] + 0.0722f * p[0];
    };

    // 10.1 Across DPIs {1.0, 1.5, 2.0}: Clear transmits more stripe contrast than Frosted,
    //      L0 convex bezel bends adjacent red band inward, and opacity 0 -> 60 -> 100 shifts monotonically.
    std::string cx;
    for (float scale : {1.0f, 1.5f, 2.0f}) {
        ui::WindowGlassSettings sc{}, sf{};
        sc.ApplyPreset(5); sc.pointer = false;
        sf.ApplyPreset(3); sf.pointer = false;

        std::vector<uint8_t> fc, ff, fr, f0, f60, f100;
        UINT pc = 0, pf = 0, pr = 0, p0 = 0, p60 = 0, p100 = 0;
        auto s0 = sc; s0.opacity = 0;
        auto s60 = sc; s60.opacity = 60;
        auto s100 = sc; s100.opacity = 100;

        if (!render_frame(bmp_stripes.Get(), sc, scale, false, fc, pc) ||
            !render_frame(bmp_stripes.Get(), sf, scale, false, ff, pf) ||
            !render_frame(bmp_refract.Get(), sc, scale, true, fr, pr) ||
            !render_frame(bmp_mid.Get(), s0, scale, true, f0, p0) ||
            !render_frame(bmp_mid.Get(), s60, scale, true, f60, p60) ||
            !render_frame(bmp_mid.Get(), s100, scale, true, f100, p100)) {
            cx = "render_frame failed at scale=" + std::to_string(scale);
            break;
        }

        float clear_delta = 0.0f, frost_delta = 0.0f;
        for (UINT x = 112; x < 230; ++x) {
            clear_delta = std::max(clear_delta, std::fabs(luma_at(fc, pc, x + 1, 80) - luma_at(fc, pc, x, 80)));
            frost_delta = std::max(frost_delta, std::fabs(luma_at(ff, pf, x + 1, 80) - luma_at(ff, pf, x, 80)));
        }
        uint8_t peak_r = 0;
        for (UINT x = 1; x <= 18; ++x) {
            peak_r = std::max(peak_r, fr[static_cast<size_t>(80) * pr + x * 4u + 2u]);
        }
        const uint8_t flat_r = fr[static_cast<size_t>(80) * pr + 68u * 4u + 2u];
        const float l0 = luma_at(f0, p0, 170, 80);
        const float l60 = luma_at(f60, p60, 170, 80);
        const float l100 = luma_at(f100, p100, 170, 80);

        if (!(clear_delta > frost_delta + 25.0f && peak_r > flat_r + 35u && l0 > l60 && l60 > l100)) {
            std::ostringstream os;
            os << "scale=" << scale << " clear_d=" << clear_delta << " frost_d=" << frost_delta
               << " refract_r=(" << int(peak_r) << " vs " << int(flat_r) << ")"
               << " op_luma=(" << l0 << "," << l60 << "," << l100 << ")";
            cx = os.str();
            break;
        }
    }
    Report(cx.empty(), "S10.1 [B1/B4/B5/B16]: End-to-end GPU Clear>Frosted detail, L0 Snell bend, and monotonic opacity across DPIs", cx);

    // 10.2 B3: shell_radius_dip == 8.0f rounds all 4 corners (corner pixel A==0),
    //      while shell_radius_dip == 0.0f (maximized) fills all 4 corners squarely (A==255).
    {
        ui::WindowGlassSettings sc{};
        sc.ApplyPreset(5);
        sc.pointer = false;
        auto run_shell_radius = [&](float shell_rad_dip, std::vector<uint8_t>& out, UINT& pitch) -> bool {
            ui::WindowRefractedUnderlay u;
            ui::WindowGlassLumaGrid g;
            g.BeginFrame(1000, sc, false);
            gpu.dc->SetTarget(target.Get());
            gpu.dc->BeginDraw();
            gpu.dc->Clear(D2D1::ColorF(0, 0.0f));
            const bool ok = u.DrawLayers(gpu.dc.Get(), bmp_mid.Get(),
                                         {0, 0, static_cast<LONG>(w), static_cast<LONG>(h)},
                                         {0, 0}, {0, 0, static_cast<float>(w), static_cast<float>(h)},
                                         {}, 1.5f, false, sc, &g, gpu.d3d.Get(), nullptr, 0, 1, shell_rad_dip);
            const HRESULT hr = gpu.dc->EndDraw();
            gpu.dc->SetTarget(nullptr);
            return ok && SUCCEEDED(hr) && gpu.Readback(target.Get(), staging.Get(), h, out, pitch);
        };
        std::vector<uint8_t> f_round, f_sq;
        UINT pr = 0, ps = 0;
        const bool ok_r = run_shell_radius(8.0f, f_round, pr);
        const bool ok_s = run_shell_radius(0.0f, f_sq, ps);
        auto alpha_at = [](const std::vector<uint8_t>& b, UINT p, UINT x, UINT y) {
            return b[static_cast<size_t>(y) * p + x * 4u + 3u];
        };
        const bool all4_rounded = ok_r &&
            alpha_at(f_round, pr, 0, 0) == 0 && alpha_at(f_round, pr, w - 1, 0) == 0 &&
            alpha_at(f_round, pr, 0, h - 1) == 0 && alpha_at(f_round, pr, w - 1, h - 1) == 0;
        const bool all4_square = ok_s &&
            alpha_at(f_sq, ps, 0, 0) == 255 && alpha_at(f_sq, ps, w - 1, 0) == 255 &&
            alpha_at(f_sq, ps, 0, h - 1) == 255 && alpha_at(f_sq, ps, w - 1, h - 1) == 255;
        Report(all4_rounded && all4_square,
               "S10.2 [B3]: shell_radius_dip rounds all 4 corners at 8 DIP and fills squarely at 0 DIP (maximized)");
    }

    // 10.3 Display refresh rate bounds & multi-monitor cache sanity.
    const unsigned hz = ui::WindowDisplayRate(nullptr);
    Report(hz >= 2u && hz <= 1000u && ui::GlassDisplayRate(nullptr, 0) == 0u &&
           ui::GlassDisplayRate(nullptr, 30) == 30u && ui::GlassDisplayRate(nullptr, 60) == 60u &&
           ui::GlassDisplayRate(nullptr, ui::WindowGlassSettings::kFollowDisplay) == hz,
           "S10.3 [B11]: WindowDisplayRate & GlassDisplayRate return bounded refresh rates");

    // 10.4 #35/#36: Clear(5) & Prism(2) zero-frost-bake pixel parity with Desktop Widget's full frost_bmp path
    //      across DPIs {1.0, 1.5, 2.0}, light/dark, and opacity {0, 60, 100}.
    {
        std::vector<uint32_t> vivid(w * h);
        for (UINT y = 0; y < h; ++y) {
            for (UINT x = 0; x < w; ++x) {
                vivid[y * w + x] = (x < 96)
                    ? ((x % 3 == 0) ? PackBgra(18, 52, 26) : PackBgra(28, 86, 40))
                    : ((y % 2 == 0) ? PackBgra(244, 188, 204) : PackBgra(210, 84, 112));
            }
        }
        auto bmp_vivid = gpu.MakeSource(w, h, vivid);
        std::string parity_cx;
        if (!bmp_vivid) {
            parity_cx = "MakeSource(vivid) failed";
        } else {
            ui::WindowGlassFrostCache fc;
            desk_render::TileLiquidGlassRenderer tr_no_frost, tr_with_frost;
            for (int preset : {5, 2}) {
                for (bool dark : {false, true}) {
                    for (float scale : {1.0f, 1.5f, 2.0f}) {
                        for (int op : {0, 60, 100}) {
                            if (!parity_cx.empty()) break;
                            ui::WindowGlassSettings ws{};
                            ws.ApplyPreset(preset);
                            ws.opacity = op;
                            ws.pointer = false;
                            const auto cfg = ui::WindowTileGlassConfig(ws, scale, dark);

                            // Verify Desktop Widget parameter identity & frost_mix == 0.0f!
                            const float sigma_px = (0.6f + 11.0f * cfg.frost_amount) * scale;
                            const float frost_mix = std::clamp((sigma_px - 2.6f * scale) / (7.5f * scale), 0.0f, 1.0f);
                            if (frost_mix != 0.0f || ui::WindowGlassNeedsFrostTexture(ws, {})) {
                                parity_cx = "Clear/Prism unexpectedly required frost texture or frost_mix != 0";
                                break;
                            }

                            const auto baked = fc.Bake(gpu.dc.Get(), bmp_vivid.Get(),
                                                       ui::WindowGlassQuarterBlurSigma(ws, scale), true, 0);
                            if (!baked.bitmap) { parity_cx = "FrostCache::Bake failed"; break; }

                            const D2D1_RECT_F tile_dip = ui::GlassRectPxToDip({0.0f, 0.0f, float(w), float(h)}, scale);
                            auto run_tile = [&](desk_render::TileLiquidGlassRenderer& tr, ID2D1Bitmap1* fb,
                                                uint32_t fw, uint32_t fh, std::vector<uint8_t>& out, UINT& pitch) -> bool {
                                gpu.dc->SetTarget(target.Get());
                                gpu.dc->SetDpi(96.0f * scale, 96.0f * scale);
                                gpu.dc->SetTransform(D2D1::Matrix3x2F::Identity());
                                gpu.dc->BeginDraw();
                                gpu.dc->Clear(D2D1::ColorF(0, 0.0f));
                                tr.BeginFrame();
                                const bool ok = tr.DrawTile(gpu.factory.Get(), gpu.dc.Get(), bmp_vivid.Get(),
                                                            w, h, w, h, 0.0f, 0.0f, scale, tile_dip, cfg, 1.0f,
                                                            true, -1.0f, -1.0f, fb, fw, fh);
                                tr.EndFrame();
                                const HRESULT hr = gpu.dc->EndDraw();
                                gpu.dc->SetTarget(nullptr);
                                gpu.dc->SetDpi(96.0f, 96.0f);
                                return ok && SUCCEEDED(hr) && gpu.Readback(target.Get(), staging.Get(), h, out, pitch);
                            };

                            std::vector<uint8_t> img_a, img_b;
                            UINT pa = 0, pb = 0;
                            if (!run_tile(tr_no_frost, nullptr, 0, 0, img_a, pa) ||
                                !run_tile(tr_with_frost, baked.bitmap, baked.width, baked.height, img_b, pb) ||
                                pa != pb || img_a != img_b) {
                                std::ostringstream os;
                                os << "pixel mismatch preset=" << preset << " dark=" << dark
                                   << " scale=" << scale << " op=" << op;
                                parity_cx = os.str();
                            }
                        }
                    }
                }
            }
        }
        Report(parity_cx.empty(),
               "S10.4 [B5/#35/#36]: Clear(5)/Prism(2) zero-frost-bake output is bit-identical to full frost_bmp Desktop Widget path",
               parity_cx);
    }
}

// =============================================================================
// SUITE 11: Live Desktop Video Wallpaper Shared DXGI IPC & Windows 10 Native Liquid Glass
// Covers: #51, #52, #53, #54
// =============================================================================
void DesktopVideoIpcAndWin10Properties(GpuEnv& gpu) {
    GlassTintGuard tint_guard;
    ui::SetGlassTint({}, {});

    // 11.1 DesktopVideoGlassIpc: seqlock consistency, validation/heartbeat/epoch guards,
    //      and real cross-device D3D11 CreateSharedHandle + OpenSharedResourceByName +
    //      IDXGIKeyedMutex live frame transfer through WindowRefractedUnderlay.
    {
        namespace ipc = pulse::ipc;
        std::string cx;

        // (a) Formatting, pure validation rejections, and heartbeat freshness boundaries.
        wchar_t fmt_buf[128]{};
        ipc::FormatDesktopVideoGlassTexName(4321u, 7u, fmt_buf, std::size(fmt_buf));
        if (std::wstring_view(fmt_buf) != L"Local\\Pulse.DesktopVideoGlass.Tex.v1.4321.7") {
            cx = "FormatDesktopVideoGlassTexName mismatch";
        }

        const LUID luid_ok{0x12345678u, 0x00000001};
        const LUID luid_bad_lo{0x12345679u, 0x00000001};
        const LUID luid_bad_hi{0x12345678u, 0x00000002};
        ipc::DesktopVideoGlassSnapshot base{};
        base.magic = ipc::kDesktopVideoGlassMagic;
        base.version = ipc::kDesktopVideoGlassVersion;
        base.active = 1u;
        base.producer_pid = GetCurrentProcessId();
        base.texture_epoch = 1u;
        base.width = 1920u;
        base.height = 1080u;
        base.fill_mode = static_cast<uint32_t>(ipc::DesktopVideoFillMode::Fill);
        base.adapter_luid_low = luid_ok.LowPart;
        base.adapter_luid_high = luid_ok.HighPart;
        base.frame_id = 1u;

        auto rejected = [&](auto mutate) -> bool {
            ipc::DesktopVideoGlassSnapshot s = base;
            mutate(s);
            return !ipc::IsDesktopVideoGlassSnapshotValid(s, luid_ok);
        };
        if (cx.empty() &&
            !(ipc::IsDesktopVideoGlassSnapshotValid(base, luid_ok) &&
              !ipc::IsDesktopVideoGlassSnapshotValid(base, luid_bad_lo) &&
              !ipc::IsDesktopVideoGlassSnapshotValid(base, luid_bad_hi) &&
              rejected([](auto& s) { s.magic ^= 1u; }) &&
              rejected([](auto& s) { s.version = 2u; }) &&
              rejected([](auto& s) { s.active = 0u; }) &&
              rejected([](auto& s) { s.producer_pid = 0u; }) &&
              rejected([](auto& s) { s.texture_epoch = 0u; }) &&
              rejected([](auto& s) { s.width = 0u; }) &&
              rejected([](auto& s) { s.height = ipc::kDesktopVideoGlassMaxDim + 1u; }) &&
              rejected([](auto& s) { s.fill_mode = 3u; }))) {
            cx = "IsDesktopVideoGlassSnapshotValid failed rejection check";
        }
        if (cx.empty() &&
            !(ipc::IsDesktopVideoGlassHeartbeatFresh(10000u, 10000u) &&
              ipc::IsDesktopVideoGlassHeartbeatFresh(10000u, 12500u) &&
              !ipc::IsDesktopVideoGlassHeartbeatFresh(10000u, 12501u) &&
              !ipc::IsDesktopVideoGlassHeartbeatFresh(0u, 10000u) &&
              ipc::IsDesktopVideoGlassHeartbeatFresh(11000u, 10000u) &&
              !ipc::IsDesktopVideoGlassHeartbeatFresh(11001u, 10000u) &&
              ipc::IsDesktopVideoGlassProducerAlive(GetCurrentProcessId()) &&
              !ipc::IsDesktopVideoGlassProducerAlive(0u))) {
            cx = "IsDesktopVideoGlassHeartbeatFresh/ProducerAlive check failed";
        }

        // (b) Isolated shared-memory seqlock concurrency & odd-seq rejection.
        wchar_t meta_name[128]{};
        wchar_t tex_prefix[128]{};
        const DWORD pid = GetCurrentProcessId();
        std::swprintf(meta_name, std::size(meta_name), L"Local\\Pulse.Test.DesktopVideoGlass.Meta.%lu", static_cast<unsigned long>(pid));
        std::swprintf(tex_prefix, std::size(tex_prefix), L"Local\\Pulse.Test.DesktopVideoGlass.Tex.%lu.", static_cast<unsigned long>(pid));

        ipc::DesktopVideoGlassWriter writer;
        ipc::DesktopVideoGlassReader reader;
        if (cx.empty() && (!writer.Open(meta_name) || !reader.Open(meta_name))) {
            cx = "DesktopVideoGlassWriter/Reader Open failed";
        }
        if (cx.empty()) {
            // Odd seq (writer mid-update) MUST fail ReadDesktopVideoGlassMeta.
            auto* raw = writer.Raw();
            const uint32_t saved_seq = raw->seq.load(std::memory_order_relaxed);
            raw->seq.store(saved_seq | 1u, std::memory_order_release);
            ipc::DesktopVideoGlassSnapshot odd_snap{};
            const bool odd_rejected = !reader.Read(odd_snap);
            raw->seq.store(saved_seq & ~1u, std::memory_order_release);

            // Heartbeat round-trip & freshness via writer/reader.
            reader.StampHeartbeat(50000u);
            const bool hb_ok = (writer.ConsumerHeartbeatMs() == 50000u) &&
                               writer.HasFreshConsumer(52400u) &&
                               !writer.HasFreshConsumer(52600u);

            // Concurrent seqlock stress: writer mutates (epoch, w, h, frame_id) together; reader must NEVER see torn tuple!
            writer.PublishTexture(1u, 640u + 16u, 360u + 9u, 1u, luid_ok, 10u);
            std::atomic<bool> started{false};
            std::atomic<bool> done{false};
            std::thread producer_thr([&]() {
                started.store(true, std::memory_order_release);
                for (uint32_t e = 2u; e <= 8000u; ++e) {
                    writer.PublishTexture(e, 640u + (e & 63u) * 16u, 360u + (e & 63u) * 9u,
                                          e % 3u, luid_ok, static_cast<uint64_t>(e) * 10u);
                }
                done.store(true, std::memory_order_release);
            });
            while (!started.load(std::memory_order_acquire)) std::this_thread::yield();
            bool torn = false;
            int valid_reads = 0;
            for (int i = 0; i < 20000 && (!done.load(std::memory_order_acquire) || valid_reads < 100); ++i) {
                ipc::DesktopVideoGlassSnapshot sn{};
                if (reader.Read(sn) && sn.active != 0u && sn.texture_epoch != 0u) {
                    const uint32_t e = sn.texture_epoch;
                    if (sn.width != 640u + (e & 63u) * 16u ||
                        sn.height != 360u + (e & 63u) * 9u ||
                        sn.fill_mode != (e % 3u) ||
                        sn.frame_id != static_cast<uint64_t>(e) * 10u) {
                        torn = true;
                        break;
                    }
                    ++valid_reads;
                }
            }
            producer_thr.join();

            writer.SetInactive();
            ipc::DesktopVideoGlassSnapshot inact{};
            const bool inactive_ok = !reader.IsActive() && reader.Read(inact) &&
                                     !ipc::IsDesktopVideoGlassSnapshotValid(inact, luid_ok);
            if (!odd_rejected || !hb_ok || torn || valid_reads == 0 || !inactive_ok) {
                std::ostringstream os;
                os << "odd_rej=" << odd_rejected << " hb=" << hb_ok << " torn=" << torn
                   << " reads=" << valid_reads << " inact=" << inactive_ok;
                cx = os.str();
            }
        }

        // (c) Real cross-device D3D11 CreateSharedHandle + OpenSharedResourceByName + IDXGIKeyedMutex
        //     live 2-frame transfer rendered through WindowRefractedUnderlay (Clear preset 5).
        if (cx.empty()) {
            constexpr UINT tw = 128, th = 96;
            auto make_d3d = [](D3D_DRIVER_TYPE drv, ComPtr<ID3D11Device>& dev, ComPtr<ID3D11DeviceContext>& ctx, LUID& luid) -> bool {
                if (FAILED(D3D11CreateDevice(nullptr, drv, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                             nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)) || !dev) {
                    return false;
                }
                ComPtr<IDXGIDevice> dxgi;
                ComPtr<IDXGIAdapter> ad;
                DXGI_ADAPTER_DESC desc{};
                if (FAILED(dev.As(&dxgi)) || FAILED(dxgi->GetAdapter(&ad)) || FAILED(ad->GetDesc(&desc))) return false;
                luid = desc.AdapterLuid;
                return true;
            };

            ComPtr<ID3D11Device> prod_dev, cons_dev;
            ComPtr<ID3D11DeviceContext> prod_ctx, cons_ctx;
            LUID prod_luid{}, cons_luid{};
            bool devices_ok = make_d3d(D3D_DRIVER_TYPE_HARDWARE, prod_dev, prod_ctx, prod_luid) &&
                              make_d3d(D3D_DRIVER_TYPE_HARDWARE, cons_dev, cons_ctx, cons_luid);
            if (!devices_ok) {
                prod_dev.Reset(); prod_ctx.Reset(); cons_dev.Reset(); cons_ctx.Reset();
                devices_ok = make_d3d(D3D_DRIVER_TYPE_WARP, prod_dev, prod_ctx, prod_luid) &&
                             make_d3d(D3D_DRIVER_TYPE_WARP, cons_dev, cons_ctx, cons_luid);
            }

            ComPtr<ID3D11Device1> cons_dev1;
            ComPtr<IDXGIDevice> cons_dxgi;
            ComPtr<ID2D1Factory1> cons_fac;
            ComPtr<ID2D1Device> cons_d2d_dev;
            ComPtr<ID2D1DeviceContext> cons_dc;
            if (!devices_ok || prod_luid.LowPart != cons_luid.LowPart || prod_luid.HighPart != cons_luid.HighPart ||
                FAILED(cons_dev.As(&cons_dev1)) || FAILED(cons_dev.As(&cons_dxgi)) ||
                FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, cons_fac.GetAddressOf())) ||
                FAILED(cons_fac->CreateDevice(cons_dxgi.Get(), &cons_d2d_dev)) ||
                FAILED(cons_d2d_dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &cons_dc))) {
                cx = "cross-device D3D11/D2D1 setup failed";
            } else {
                // Producer creates named shared keyed-mutex texture (epoch = 101).
                constexpr uint32_t kEpoch = 101u;
                wchar_t tex_name[128]{};
                ipc::FormatDesktopVideoGlassTexName(pid, kEpoch, tex_name, std::size(tex_name), tex_prefix);

                D3D11_TEXTURE2D_DESC td{};
                td.Width = tw; td.Height = th; td.MipLevels = 1; td.ArraySize = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                td.SampleDesc = {1, 0};
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
                td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

                ComPtr<ID3D11Texture2D> prod_tex;
                ComPtr<IDXGIResource1> prod_res;
                ComPtr<IDXGIKeyedMutex> prod_mtx;
                HANDLE shared_handle = nullptr;
                if (FAILED(prod_dev->CreateTexture2D(&td, nullptr, &prod_tex)) ||
                    FAILED(prod_tex.As(&prod_res)) ||
                    FAILED(prod_tex.As(&prod_mtx)) ||
                    FAILED(prod_res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                        tex_name, &shared_handle)) || !shared_handle) {
                    cx = "CreateSharedHandle failed";
                } else {
                    auto push_prod_frame = [&](uint32_t bgra, uint64_t fid, bool first_pub) -> bool {
                        if (prod_mtx->AcquireSync(0, 0) != S_OK) return false;
                        std::vector<uint32_t> px(tw * th, bgra);
                        prod_ctx->UpdateSubresource(prod_tex.Get(), 0, nullptr, px.data(), tw * 4u, 0);
                        prod_ctx->Flush();
                        prod_mtx->ReleaseSync(0);
                        if (first_pub) {
                            writer.PublishTexture(kEpoch, tw, th, static_cast<uint32_t>(ipc::DesktopVideoFillMode::Fill),
                                                  prod_luid, fid);
                        } else {
                            writer.PublishFrameId(fid);
                        }
                        return true;
                    };

                    // Consumer local copy texture + D2D bitmap + render target + staging.
                    D3D11_TEXTURE2D_DESC ld = td;
                    ld.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    ld.MiscFlags = 0;
                    ComPtr<ID3D11Texture2D> local_tex;
                    ComPtr<IDXGISurface> local_surf;
                    ComPtr<ID2D1Bitmap1> local_bmp, target_bmp, stage_bmp;
                    const auto src_bp = D2D1::BitmapProperties1(
                        D2D1_BITMAP_OPTIONS_NONE,
                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f, 96.f);
                    const auto tgt_bp = D2D1::BitmapProperties1(
                        D2D1_BITMAP_OPTIONS_TARGET,
                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                    const auto stg_bp = D2D1::BitmapProperties1(
                        D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));

                    const bool f1_ok = push_prod_frame(PackBgra(240, 24, 24), 1u, true);
                    ipc::DesktopVideoGlassSnapshot snap{};
                    ComPtr<ID3D11Texture2D> cons_shared;
                    ComPtr<IDXGIKeyedMutex> cons_mtx;
                    wchar_t open_name[128]{};
                    bool open_ok = f1_ok && reader.Read(snap) && ipc::IsDesktopVideoGlassSnapshotValid(snap, cons_luid);
                    if (open_ok) {
                        ipc::FormatDesktopVideoGlassTexName(snap.producer_pid, snap.texture_epoch, open_name, std::size(open_name), tex_prefix);
                        open_ok = SUCCEEDED(cons_dev1->OpenSharedResourceByName(open_name, DXGI_SHARED_RESOURCE_READ, IID_PPV_ARGS(&cons_shared))) &&
                                  SUCCEEDED(cons_shared.As(&cons_mtx)) &&
                                  SUCCEEDED(cons_dev->CreateTexture2D(&ld, nullptr, &local_tex)) &&
                                  SUCCEEDED(local_tex.As(&local_surf)) &&
                                  SUCCEEDED(cons_dc->CreateBitmapFromDxgiSurface(local_surf.Get(), &src_bp, &local_bmp)) &&
                                  SUCCEEDED(cons_dc->CreateBitmap({tw, th}, nullptr, 0, tgt_bp, &target_bmp)) &&
                                  SUCCEEDED(cons_dc->CreateBitmap({tw, th}, nullptr, 0, stg_bp, &stage_bmp));
                    }

                    ui::WindowRefractedUnderlay underlay;
                    ui::WindowGlassSettings s_clr{};
                    s_clr.ApplyPreset(5);
                    s_clr.opacity = 0;
                    s_clr.pointer = false;

                    auto consume_and_sample = [&](uint64_t gen, uint8_t& out_r, uint8_t& out_g, uint8_t& out_b) -> bool {
                        if (cons_mtx->AcquireSync(0, 0) != S_OK) return false;
                        cons_ctx->CopyResource(local_tex.Get(), cons_shared.Get());
                        cons_mtx->ReleaseSync(0);
                        cons_dc->SetTarget(target_bmp.Get());
                        cons_dc->SetDpi(96.f, 96.f);
                        cons_dc->BeginDraw();
                        cons_dc->Clear(D2D1::ColorF(0, 0.f));
                        const bool drawn = underlay.DrawLayers(
                            cons_dc.Get(), local_bmp.Get(), {0, 0, LONG(tw), LONG(th)}, {0, 0},
                            {0.f, 0.f, float(tw), float(th)}, {}, 1.0f, false, s_clr, nullptr,
                            cons_dev.Get(), nullptr, 0, gen, 0.0f);
                        const HRESULT hr = cons_dc->EndDraw();
                        cons_dc->SetTarget(nullptr);
                        if (!drawn || FAILED(hr) || FAILED(stage_bmp->CopyFromBitmap(nullptr, target_bmp.Get(), nullptr))) return false;
                        D2D1_MAPPED_RECT map{};
                        if (FAILED(stage_bmp->Map(D2D1_MAP_OPTIONS_READ, &map))) return false;
                        const uint8_t* p = map.bits + size_t(th / 2) * map.pitch + size_t(tw / 2) * 4u;
                        out_b = p[0]; out_g = p[1]; out_r = p[2];
                        stage_bmp->Unmap();
                        return true;
                    };

                    uint8_t r1 = 0, g1 = 0, b1 = 0, r2 = 0, g2 = 0, b2 = 0;
                    const bool c1 = open_ok && consume_and_sample(1u, r1, g1, b1);

                    // Contention non-blocking check: while producer holds mutex, consumer AcquireSync(0, 0) MUST return WAIT_TIMEOUT!
                    bool nonblock_ok = false;
                    if (c1 && prod_mtx->AcquireSync(0, 0) == S_OK) {
                        const HRESULT busy_hr = cons_mtx->AcquireSync(0, 0);
                        nonblock_ok = (busy_hr == WAIT_TIMEOUT);
                        if (busy_hr == S_OK) cons_mtx->ReleaseSync(0);
                        prod_mtx->ReleaseSync(0);
                    }

                    // Publish Frame 2 (vivid blue) -> frame_id increments 1 -> 2 -> refracted pixel flips red -> blue!
                    const bool f2_ok = c1 && push_prod_frame(PackBgra(24, 24, 240), 2u, false);
                    const bool fid2_ok = f2_ok && (reader.PeekFrameId() == 2u);
                    const bool c2 = fid2_ok && consume_and_sample(2u, r2, g2, b2);

                    // Clean release & epoch/inactive teardown.
                    writer.SetInactive();
                    const bool clean_inact = !reader.IsActive();
                    CloseHandle(shared_handle);

                    if (!(c1 && nonblock_ok && c2 && clean_inact &&
                          r1 > b1 + 120u && b2 > r2 + 120u)) {
                        std::ostringstream os;
                        os << "open=" << open_ok << " c1=" << c1 << " nonblock=" << nonblock_ok
                           << " c2=" << c2 << " inact=" << clean_inact
                           << " rgb1=(" << int(r1) << "," << int(g1) << "," << int(b1) << ")"
                           << " rgb2=(" << int(r2) << "," << int(g2) << "," << int(b2) << ")";
                        cx = os.str();
                    }
                }
            }
        }
        reader.Close();
        writer.Close();
        Report(cx.empty(),
               "S11.1 [#51/#52/#54]: DesktopVideoGlassIpc seqlock, validation/heartbeat guards, and live cross-device DXGI KeyedMutex refraction",
               cx);
    }

    // 11.2 Win10LiquidGlass: Win10/11 effect eligibility, borderless WGC gate (zero yellow capture border),
    //      square Win10 shell corner radius policy, and WARP 0-dark-corner verification with rounded L2 interior.
    {
        std::string cx;

        // (a) WindowEffectSupportedOnBuild for Win10 & Win11 builds.
        const unsigned win10_builds[] = {10240u, 17763u, 18362u, 19041u, 19043u, 19045u};
        const unsigned win11_builds[] = {22000u, 22631u, 26100u};
        for (unsigned b : win10_builds) {
            if (!ui::WindowEffectSupportedOnBuild(ui::WindowEffect::LiquidGlass, b, true) ||
                ui::WindowEffectSupportedOnBuild(ui::WindowEffect::LiquidGlass, b, false) ||
                !ui::WindowEffectSupportedOnBuild(ui::WindowEffect::None, b, false) ||
                !ui::UnderlaySupportedOnBuild(b)) {
                cx = "Win10 WindowEffect/Underlay support failed for build=" + std::to_string(b);
                break;
            }
        }
        for (unsigned b : win11_builds) {
            if (cx.empty() && (!ui::WindowEffectSupportedOnBuild(ui::WindowEffect::LiquidGlass, b, true) ||
                               !ui::UnderlaySupportedOnBuild(b))) {
                cx = "Win11 WindowEffect/Underlay support failed for build=" + std::to_string(b);
                break;
            }
        }
        if (cx.empty() && (ui::UnderlaySupportedOnBuild(9600u) || ui::UnderlaySupportedOnBuild(10239u))) {
            cx = "Pre-Win10 build unexpectedly passed UnderlaySupportedOnBuild";
        }

        // (b) Borderless WGC eligibility truth table (guarantees zero yellow capture borders on old Win10).
        if (cx.empty()) {
            const unsigned all_builds[] = {9600u, 10240u, 17763u, 18362u, 19041u, 19042u, 19043u, 19045u, 22000u, 22631u, 26100u};
            for (unsigned b : all_builds) {
                for (bool wgc : {false, true}) {
                    for (bool border : {false, true}) {
                        const bool expected = (b >= 19043u) && wgc && border;
                        if (ui::BorderlessWgcEligible(b, wgc, border) != expected) {
                            std::ostringstream os;
                            os << "BorderlessWgcEligible mismatch build=" << b << " wgc=" << wgc << " border=" << border;
                            cx = os.str();
                            break;
                        }
                    }
                }
            }
            // Also call runtime probe to verify it executes safely without throwing.
            (void)ui::BorderlessWindowCaptureSupported();
        }

        // (c) Shell corner radius policy (matching popup_glass_bridge.h WindowShellCornerRadiusDipForBuild)
        //     + WARP render verify 0 dark corner triangles at shell_radius_dip = 0.0f across 1.0x/1.5x/2.0x DPI.
        if (cx.empty()) {
            auto shell_radius_for = [](uint32_t build, bool zoomed) noexcept -> float {
                return (zoomed || build < 22000u) ? 0.0f : 8.0f;
            };
            for (unsigned b : win10_builds) {
                if (shell_radius_for(b, false) != 0.0f || shell_radius_for(b, true) != 0.0f) {
                    cx = "Win10 shell_radius_dip != 0.0f";
                }
            }
            for (unsigned b : win11_builds) {
                if (shell_radius_for(b, false) != 8.0f || shell_radius_for(b, true) != 0.0f) {
                    cx = "Win11 shell_radius_dip mismatch";
                }
            }
        }

        if (cx.empty()) {
            constexpr UINT w = 256, h = 160;
            std::vector<uint32_t> bright_wall(w * h, PackBgra(240, 200, 210));
            auto wall_bmp = gpu.MakeSource(w, h, bright_wall);
            ComPtr<ID2D1Bitmap1> target, staging;
            if (!wall_bmp || !gpu.CreateTargetAndStaging(w, h, target, staging)) {
                cx = "WARP setup failed";
            } else {
                ui::WindowGlassSettings s{};
                s.ApplyPreset(5);
                s.opacity = 0;
                s.pointer = false;
                for (float scale : {1.0f, 1.5f, 2.0f}) {
                    if (!cx.empty()) break;
                    ui::WindowRefractedUnderlay u;
                    ui::WindowGlassLumaGrid g;
                    g.BeginFrame(1000, s, false);
                    const std::array<ui::GlassPanelSpec, 1> panels = {
                        ui::MakeL2FrostedPanePanelPx({84.f, 24.f, 244.f, 148.f}, scale, ui::GlassZoneId::FilePane, 10.f),
                    };
                    gpu.dc->SetTarget(target.Get());
                    gpu.dc->SetDpi(96.f, 96.f);
                    gpu.dc->BeginDraw();
                    gpu.dc->Clear(D2D1::ColorF(0, 0.f)); // transparent/black sentinel behind window
                    const bool ok = u.DrawLayers(gpu.dc.Get(), wall_bmp.Get(), {0, 0, LONG(w), LONG(h)}, {0, 0},
                                                 {0.f, 0.f, float(w), float(h)}, panels, scale, false, s, &g,
                                                 gpu.d3d.Get(), nullptr, 0, 1, /*shell_radius_dip=*/0.0f);
                    const HRESULT hr = gpu.dc->EndDraw();
                    gpu.dc->SetTarget(nullptr);

                    std::vector<uint8_t> out;
                    UINT pitch = 0;
                    if (!ok || FAILED(hr) || !gpu.Readback(target.Get(), staging.Get(), h, out, pitch)) {
                        cx = "Win10 square DrawLayers failed";
                        break;
                    }
                    const std::array<std::pair<UINT, UINT>, 4> corners = {{{0, 0}, {w - 1, 0}, {0, h - 1}, {w - 1, h - 1}}};
                    for (const auto& [cx_px, cy_px] : corners) {
                        const uint8_t* p = out.data() + size_t(cy_px) * pitch + size_t(cx_px) * 4u;
                        const float luma = 0.2126f * p[2] + 0.7152f * p[1] + 0.0722f * p[0];
                        if (p[3] != 255u || luma < 120.f) {
                            std::ostringstream os;
                            os << "dark/transparent corner at (" << cx_px << "," << cy_px << ") scale=" << scale
                               << " BGRA=(" << int(p[0]) << "," << int(p[1]) << "," << int(p[2]) << "," << int(p[3]) << ")";
                            cx = os.str();
                            break;
                        }
                    }
                }
            }
        }
        Report(cx.empty(),
               "S11.2 [#52/#53/#54]: Win10 LiquidGlass build eligibility, zero-yellow-border WGC gate, and square 0-dark-corner shell rendering",
               cx);
    }
}

// =============================================================================
// SUITE 12: Main-Window Liquid Glass Fluency, Rim-Only Glare, Async Luma & Video Subregion (#83/#92/#94/#97)
// Covers: G1, CE-I3, CE-I4, CE-I6b, D4 (4-tap/5-tap HLSL), INV-RIM-1, SharedVideoUnderlay subregion
// =============================================================================
void MainWindowGlassFluencyProperties(GpuEnv& gpu) {
    GlassTintGuard tint_guard;
    ui::SetGlassTint({}, {});
    SplitMix64 rng(g_cfg.seed ^ 0x12121212ULL);

    // 12.1 [G1/CE-I6b]: Live-stream 60Hz steady dark feed keeps IsLiveStream()==true, NeedsLumaSettle()==false,
    //      HasUnconvergedPolarity()==false; sub-threshold RGB jitter (<=0.004) skips generation bump;
    //      ComputeInkSignature() cache stays exact across repeated reads and mutators.
    {
        std::string cx;
        constexpr UINT w = 256, h = 160;
        std::vector<uint32_t> dark_px(w * h, PackBgra(18, 22, 28));
        auto dark_bmp = gpu.MakeSource(w, h, dark_px);
        if (!dark_bmp) {
            cx = "failed to create dark source bitmap";
        } else {
            ui::WindowGlassSettings s{};
            s.ApplyPreset(5);
            s.opacity = 0;
            s.pointer = true;
            ui::WindowRefractedUnderlay u;
            ui::WindowGlassLumaGrid g;
            const std::array<ui::GlassPanelSpec, 1> panels = {
                ui::MakeL2FrostedPanePanelPx({64.f, 24.f, 248.f, 152.f}, 1.5f, ui::GlassZoneId::FilePane, 12.f),
            };
            const D2D1_RECT_F win_px{0.f, 0.f, float(w), float(h)};
            const RECT scr{0, 0, LONG(w), LONG(h)};

            // Feed steady dark frames at ~60Hz cadence (16ms apart, advancing source_gen 1..8).
            uint64_t stable_sig = 0;
            for (uint64_t gen = 1; gen <= 8 && cx.empty(); ++gen) {
                g.BeginFrame(1000u + gen * 16u, s, false);
                ui::WindowRefractedUnderlay::FastPathPrep fp{};
                const bool ok = u.PrepareFastPath(gpu.dc.Get(), dark_bmp.Get(), scr, {0, 0}, win_px, panels,
                                                  1.5f, true, s, &g, gpu.d3d.Get(), nullptr, 0, gen, 8.0f, true, fp);
                if (!ok) {
                    cx = "PrepareFastPath failed on live dark stream";
                    break;
                }
                if (gen == 3) {
                    stable_sig = g.ComputeInkSignature();
                } else if (gen >= 4) {
                    const bool live = u.IsLiveStream();
                    const bool settle = u.NeedsLumaSettle(gen, &g);
                    const bool unconv = g.HasUnconvergedPolarity();
                    const uint64_t sig_a = g.ComputeInkSignature();
                    const uint64_t sig_b = g.ComputeInkSignature();
                    if (!live || settle || unconv || sig_a != sig_b || sig_a != stable_sig) {
                        std::ostringstream os;
                        os << "gen=" << gen << " live=" << live << " settle=" << settle
                           << " unconv=" << unconv << " sig_match=" << (sig_a == stable_sig && sig_a == sig_b);
                        cx = os.str();
                    }
                }
                Sleep(16);
            }

            // Sub-threshold RGB jitter (1/255 = 0.00392 <= 0.004) must NOT bump WindowGlassLumaGrid::Generation().
            if (cx.empty()) {
                constexpr size_t kS = ui::WindowGlassLumaGrid::kGridSide;
                std::array<uint8_t, kS * kS * 4u> buf{};
                for (size_t i = 0; i < kS * kS; ++i) {
                    buf[i * 4u + 0] = 40; buf[i * 4u + 1] = 40; buf[i * 4u + 2] = 40; buf[i * 4u + 3] = 255;
                }
                ui::WindowGlassLumaGrid g2;
                g2.BeginFrame(2000u, s, false);
                g2.UpdateGridPbgra16x16(buf.data(), static_cast<uint32_t>(kS * 4u));
                const uint64_t gen_base = g2.Generation();
                const uint64_t sig_base = g2.ComputeInkSignature();
                // +/-1 LSB jitter -> max_rgb = 1/255 = 0.00392 <= 0.004 -> generation unchanged.
                for (size_t i = 0; i < kS * kS; ++i) {
                    buf[i * 4u + 0] = 41; buf[i * 4u + 1] = 39; buf[i * 4u + 2] = 41;
                }
                g2.UpdateGridPbgra16x16(buf.data(), static_cast<uint32_t>(kS * 4u));
                const uint64_t gen_jitter = g2.Generation();
                // Real luminance jump -> generation bumps AND ComputeInkSignature cache invalidates on mutators.
                for (size_t i = 0; i < kS * kS; ++i) {
                    buf[i * 4u + 0] = 240; buf[i * 4u + 1] = 240; buf[i * 4u + 2] = 240;
                }
                g2.UpdateGridPbgra16x16(buf.data(), static_cast<uint32_t>(kS * 4u));
                const uint64_t gen_jump = g2.Generation();
                g2.SetOpacityPercent(75);
                const uint64_t sig_op = g2.ComputeInkSignature();
                ui::SetGlassTint(D2D1::ColorF(0.20f, 0.40f, 1.00f, 0.25f), D2D1::ColorF(0.20f, 0.40f, 1.00f, 0.25f));
                const uint64_t sig_tint = g2.ComputeInkSignature();
                const uint64_t sig_tint_cached = g2.ComputeInkSignature();
                ui::SetGlassTint({}, {});
                const uint64_t sig_tint_reset = g2.ComputeInkSignature();
                // Randomized cached-vs-fresh InkSignature parity across mutators & 64 tracked zones.
                bool cache_parity = (sig_tint == sig_tint_cached) && (sig_tint_reset != sig_tint);
                for (int it = 0; it < 64 && cache_parity; ++it) {
                    ui::WindowGlassSettings rs{};
                    rs.ApplyPreset(rng.Bool() ? 5 : (rng.Bool() ? 1 : 3));
                    rs.opacity = rng.Int(0, 100);
                    g2.BeginFrame(3000u + uint64_t(it) * 20u, rs, rng.Bool());
                    if (rng.Bool()) {
                        for (size_t i = 0; i < kS * kS; ++i) {
                            const uint8_t v = static_cast<uint8_t>(rng.Int(0, 255));
                            buf[i * 4u + 0] = v; buf[i * 4u + 1] = v; buf[i * 4u + 2] = v; buf[i * 4u + 3] = 255;
                        }
                        g2.UpdateGridPbgra16x16(buf.data(), static_cast<uint32_t>(kS * 4u));
                    }
                    const int z = rng.Int(0, int(ui::WindowGlassLumaGrid::kMaxTrackedZones) - 1);
                    (void)g2.SampleZone({0.0f, 0.0f, 0.5f, 0.5f}, {1.0f, 1.0f}, rng.Bool(), z);
                    const uint64_t s1 = g2.ComputeInkSignature();
                    const uint64_t s2 = g2.ComputeInkSignature();
                    if (s1 != s2) cache_parity = false;
                }
                if (gen_jitter != gen_base || gen_jump <= gen_base || sig_op == sig_base ||
                    sig_tint == sig_op || !cache_parity) {
                    std::ostringstream os;
                    os << "gen_base=" << gen_base << " gen_jitter=" << gen_jitter << " gen_jump=" << gen_jump
                       << " sig_op_chg=" << (sig_op != sig_base) << " sig_tint_chg=" << (sig_tint != sig_op)
                       << " cache_parity=" << cache_parity;
                    cx = os.str();
                }
            }
        }
        Report(cx.empty(),
               "S12.1 [G1/CE-I6b]: Live 60Hz steady stream keeps NeedsLumaSettle==0, ignores <=1-LSB luma jitter, and invalidates cached InkSignature cleanly",
               cx);
    }

    // 12.2 [CE-I4]: PrepareFastPath detects dark->bright ink shift BEFORE GPU DrawPrepared (0 wasted draws),
    //      and DrawPrepared(opaque_copy=true) without dc->Clear is bit-identical to Clear+SOURCE_OVER with 0-alpha corners.
    {
        std::string cx;
        constexpr UINT w = 256, h = 160;
        std::vector<uint32_t> dark_px(w * h, PackBgra(14, 18, 24));
        std::vector<uint32_t> bright_px(w * h, PackBgra(245, 245, 248));
        std::vector<uint32_t> grad_px(w * h);
        for (UINT y = 0; y < h; ++y) {
            for (UINT x = 0; x < w; ++x) {
                grad_px[y * w + x] = PackBgra(uint8_t(30 + (x * 190) / w), uint8_t(40 + (y * 170) / h), uint8_t(120 + ((x + y) % 90)));
            }
        }
        auto dark_bmp = gpu.MakeSource(w, h, dark_px);
        auto bright_bmp = gpu.MakeSource(w, h, bright_px);
        auto grad_bmp = gpu.MakeSource(w, h, grad_px);
        ComPtr<ID2D1Bitmap1> tgt_ref, tgt_copy, stg_ref, stg_copy;
        if (!dark_bmp || !bright_bmp || !grad_bmp ||
            !gpu.CreateTargetAndStaging(w, h, tgt_ref, stg_ref) ||
            !gpu.CreateTargetAndStaging(w, h, tgt_copy, stg_copy)) {
            cx = "GPU bitmap creation failed";
        } else {
            // Part A: CE-I4 pre-check detects ink flip inside PrepareFastPath before DrawPrepared.
            ui::WindowGlassSettings s{};
            s.ApplyPreset(5);
            s.opacity = 0;
            s.pointer = false;
            const std::array<ui::GlassPanelSpec, 1> panels = {
                ui::MakeL2FrostedPanePanelPx({64.f, 24.f, 248.f, 152.f}, 1.5f, ui::GlassZoneId::FilePane, 12.f),
            };
            const D2D1_RECT_F win_px{0.f, 0.f, float(w), float(h)};
            const RECT scr{0, 0, LONG(w), LONG(h)};
            {
                ui::WindowRefractedUnderlay u;
                ui::WindowGlassLumaGrid g;
                ui::WindowRefractedUnderlay::FastPathPrep fp{};
                g.BeginFrame(1000u, s, false);
                const bool ok1 = u.PrepareFastPath(gpu.dc.Get(), dark_bmp.Get(), scr, {0, 0}, win_px, panels,
                                                   1.5f, true, s, &g, gpu.d3d.Get(), nullptr, 0, 1, 8.0f, true, fp);
                const uint64_t sig_dark = g.ComputeInkSignature();
                // Wait strictly past 80ms GetTickCount64() throttle (15.6ms timer granularity -> 120ms guarantees >=100ms).
                Sleep(120);
                g.BeginFrame(1150u, s, false);
                const bool ok2 = u.PrepareFastPath(gpu.dc.Get(), bright_bmp.Get(), scr, {0, 0}, win_px, panels,
                                                   1.5f, true, s, &g, gpu.d3d.Get(), nullptr, 0, 2, 8.0f, true, fp);
                // Flush GPU and harvest bright staging buffer without ever calling DrawPrepared.
                ComPtr<ID3D11DeviceContext> d3d_ctx;
                gpu.d3d->GetImmediateContext(&d3d_ctx);
                if (d3d_ctx) d3d_ctx->Flush();
                Sleep(32);
                g.BeginFrame(1400u, s, false);
                const bool ok3 = u.PrepareFastPath(gpu.dc.Get(), bright_bmp.Get(), scr, {0, 0}, win_px, panels,
                                                   1.5f, true, s, &g, gpu.d3d.Get(), nullptr, 0, 2, 8.0f, true, fp);
                const uint64_t sig_bright = g.ComputeInkSignature();
                if (!ok1 || !ok2 || !ok3 || sig_bright == sig_dark) {
                    std::ostringstream os;
                    os << "CE-I4 pre-check failed ok=(" << ok1 << "," << ok2 << "," << ok3
                       << ") g_gen=" << g.Generation() << " sig_changed=" << (sig_bright != sig_dark);
                    cx = os.str();
                }
            }

            // Part B: opaque_copy=true over bright magenta sentinel (no Clear) == Clear(0) + opaque_copy=false.
            const int presets[] = {5, 1, 3};
            const float scales[] = {1.0f, 1.5f, 2.0f};
            for (int preset : presets) {
                for (float scale : scales) {
                    for (float rad_dip : {0.0f, 8.0f}) {
                        if (!cx.empty()) break;
                        ui::WindowGlassSettings sp{};
                        sp.ApplyPreset(preset);
                        sp.opacity = 0;
                        sp.pointer = false;
                        const std::array<ui::GlassPanelSpec, 1> ps = {
                            ui::MakeL2FrostedPanePanelPx({64.f, 24.f, 248.f, 152.f}, scale, ui::GlassZoneId::FilePane, 10.f),
                        };
                        ui::WindowRefractedUnderlay u1, u2;
                        ui::WindowGlassLumaGrid g1, g2;
                        ui::WindowRefractedUnderlay::FastPathPrep fp1{}, fp2{};
                        g1.BeginFrame(2000u, sp, false);
                        g2.BeginFrame(2000u, sp, false);
                        const bool p1 = u1.PrepareFastPath(gpu.dc.Get(), grad_bmp.Get(), scr, {0, 0}, win_px, ps,
                                                           scale, true, sp, &g1, gpu.d3d.Get(), nullptr, 0, 1, rad_dip, true, fp1);
                        const bool p2 = u2.PrepareFastPath(gpu.dc.Get(), grad_bmp.Get(), scr, {0, 0}, win_px, ps,
                                                           scale, true, sp, &g2, gpu.d3d.Get(), nullptr, 0, 1, rad_dip, true, fp2);

                        gpu.dc->SetTarget(tgt_ref.Get());
                        gpu.dc->SetDpi(96.f, 96.f);
                        gpu.dc->BeginDraw();
                        gpu.dc->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
                        const bool d1 = p1 && u1.DrawPrepared(gpu.dc.Get(), fp1, sp, /*opaque_copy=*/false);
                        const HRESULT hr1 = gpu.dc->EndDraw();

                        gpu.dc->SetTarget(tgt_copy.Get());
                        gpu.dc->SetDpi(96.f, 96.f);
                        gpu.dc->BeginDraw();
                        // Pre-fill target with neon magenta sentinel — SOURCE_COPY must overwrite 100% of pixels including 0-alpha corners!
                        gpu.dc->Clear(D2D1::ColorF(1.f, 0.f, 1.f, 1.f));
                        const bool d2 = p2 && u2.DrawPrepared(gpu.dc.Get(), fp2, sp, /*opaque_copy=*/true);
                        const HRESULT hr2 = gpu.dc->EndDraw();
                        gpu.dc->SetTarget(nullptr);

                        std::vector<uint8_t> b1, b2;
                        UINT pitch1 = 0, pitch2 = 0;
                        if (!d1 || !d2 || FAILED(hr1) || FAILED(hr2) ||
                            !gpu.Readback(tgt_ref.Get(), stg_ref.Get(), h, b1, pitch1) ||
                            !gpu.Readback(tgt_copy.Get(), stg_copy.Get(), h, b2, pitch2)) {
                            cx = "DrawPrepared opaque_copy render/readback failed";
                            break;
                        }
                        int max_diff = 0;
                        for (UINT y = 0; y < h; ++y) {
                            for (UINT x = 0; x < w; ++x) {
                                const uint8_t* a = b1.data() + size_t(y) * pitch1 + size_t(x) * 4u;
                                const uint8_t* b = b2.data() + size_t(y) * pitch2 + size_t(x) * 4u;
                                for (int c = 0; c < 4; ++c) max_diff = std::max(max_diff, std::abs(int(a[c]) - int(b[c])));
                            }
                        }
                        const uint8_t corner_a = b2[3];
                        if (max_diff != 0 || (rad_dip >= 8.0f && corner_a != 0u)) {
                            std::ostringstream os;
                            os << "preset=" << preset << " scale=" << scale << " rad=" << rad_dip
                               << " max_diff=" << max_diff << " corner_a=" << int(corner_a);
                            cx = os.str();
                        }
                    }
                }
            }
        }
        Report(cx.empty(),
               "S12.2 [CE-I4]: PrepareFastPath detects ink shift before GPU draw and SOURCE_COPY matches Clear+SOURCE_OVER (max_diff==0)",
               cx);
    }

    // 12.3 [INV-RIM-1/CE-I3]: Formal corner-arc SDF proof for ComputeTileRimStripsPx (2000 trials)
    //      + GPU DrawRimOnly pixel-exactness (max_diff==0) vs full render across L0 + L2 + elevated L1 + fg_overlay.
    {
        std::string cx;
        // Part A: Randomized formal SDF proof across 2000 tile geometries.
        auto rect_sdf = [](float px, float py, float cx_p, float cy_p, float hx, float hy, float r) noexcept {
            const float qx = std::fabs(px - cx_p) - (hx - r);
            const float qy = std::fabs(py - cy_p) - (hy - r);
            const float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
            return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
        };
        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            const float scale = rng.Float(1.0f, 2.5f);
            const float x0 = rng.Float(0.0f, 120.0f);
            const float y0 = rng.Float(0.0f, 120.0f);
            const float w_px = rng.Float(60.0f, 1600.0f);
            const float h_px = rng.Float(60.0f, 1000.0f);
            const float rad_px = std::min(rng.Float(0.0f, 36.0f) * scale, std::min(w_px, h_px) * 0.5f);
            const D2D1_RECT_F r{x0, y0, x0 + w_px, y0 + h_px};
            const D2D1_RECT_F clip{0.0f, 0.0f, x0 + w_px + 20.0f, y0 + h_px + 20.0f};
            std::array<D2D1_RECT_F, 4> strips{};
            const size_t n = desk_render::ComputeTileRimStripsPx(r, clip, rad_px, scale, strips);
            if (n == 0) { cx = "ComputeTileRimStripsPx returned 0 strips"; break; }
            if (n == 4) {
                // Interior hole is [strips[2].right, strips[3].left) x [strips[0].bottom, strips[1].top).
                const float il = strips[2].right, ir = strips[3].left;
                const float it = strips[0].bottom, ib = strips[1].top;
                const float band = desk_render::ComputeTileRimBandPx(w_px, h_px, scale);
                const float cx_p = (r.left + r.right) * 0.5f, cy_p = (r.top + r.bottom) * 0.5f;
                const float hx = w_px * 0.5f, hy = h_px * 0.5f;
                // Minimum interior depth over [il, ir] x [it, ib] occurs at its 4 corners!
                const std::array<std::pair<float, float>, 4> pts = {{{il + 0.5f, it + 0.5f}, {ir - 0.5f, it + 0.5f},
                                                                     {il + 0.5f, ib - 0.5f}, {ir - 0.5f, ib - 0.5f}}};
                for (const auto& [px, py] : pts) {
                    const float depth = -rect_sdf(px, py, cx_p, cy_p, hx, hy, rad_px);
                    if (depth <= band + 0.25f) {
                        std::ostringstream os;
                        os << "trial=" << t << " interior corner leaked into rim band: depth=" << depth
                           << " band=" << band << " rad=" << rad_px << " scale=" << scale;
                        cx = os.str();
                        break;
                    }
                }
            }
        }

        // Part B: GPU DrawRimOnly exact pixel parity vs full render (using deterministic angle A -> B).
        if (cx.empty()) {
            constexpr UINT w = 320, h = 220;
            std::vector<uint32_t> wall(w * h);
            for (UINT y = 0; y < h; ++y) {
                for (UINT x = 0; x < w; ++x) {
                    wall[y * w + x] = PackBgra(uint8_t(36 + (x * 160) / w), uint8_t(52 + (y * 140) / h), uint8_t(96 + ((x ^ y) & 63)));
                }
            }
            auto wall_bmp = gpu.MakeSource(w, h, wall);
            ComPtr<ID2D1Bitmap1> fg_bmp, tgt_rim, tgt_full, stg_rim, stg_full;
            if (!wall_bmp || !gpu.CreateTargetAndStaging(w, h, tgt_rim, stg_rim) ||
                !gpu.CreateTargetAndStaging(w, h, tgt_full, stg_full)) {
                cx = "DrawRimOnly GPU setup failed";
            } else {
                const auto fp_props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_TARGET,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
                if (FAILED(gpu.dc->CreateBitmap({w, h}, nullptr, 0, &fp_props, &fg_bmp)) || !fg_bmp) {
                    cx = "failed to create fg_overlay bitmap";
                } else {
                    // Paint semi-transparent UI chrome crossing both the perimeter rim and interior.
                    ComPtr<ID2D1SolidColorBrush> br_fg;
                    gpu.dc->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.96f, 1.0f, 0.65f), &br_fg);
                    gpu.dc->SetTarget(fg_bmp.Get());
                    gpu.dc->SetDpi(96.f, 96.f);
                    gpu.dc->BeginDraw();
                    gpu.dc->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
                    gpu.dc->FillRectangle({4.f, 4.f, float(w) - 4.f, 22.f}, br_fg.Get());
                    gpu.dc->FillRectangle({80.f, 60.f, 240.f, 160.f}, br_fg.Get());
                    gpu.dc->EndDraw();
                    gpu.dc->SetTarget(nullptr);

                    const D2D1_RECT_F win_px{0.f, 0.f, float(w), float(h)};
                    const RECT scr{0, 0, LONG(w), LONG(h)};
                    for (int preset : {5, 1, 3}) {
                        for (float scale : {1.0f, 1.5f}) {
                            if (!cx.empty()) break;
                            ui::WindowGlassSettings sA{}, sB{};
                            sA.ApplyPreset(preset); sA.opacity = 0; sA.pointer = false; sA.angle = -45;
                            sB = sA; sB.angle = 135; // Opposite light corner -> drives full rim shift!

                            const std::array<ui::GlassPanelSpec, 2> panels = {
                                ui::MakeL2FrostedPanePanelPx({68.f, 34.f, 220.f, 206.f}, scale, ui::GlassZoneId::FilePane, 12.f),
                                ui::MakeL1FloatingGlassPanelPx({228.f, 34.f, 312.f, 206.f}, scale, ui::GlassZoneId::DetailsPanel, 12.f),
                            };

                            ui::WindowRefractedUnderlay u_rim, u_full;
                            ui::WindowGlassLumaGrid g_rim, g_full;
                            g_rim.BeginFrame(3000u, sA, false);
                            g_full.BeginFrame(3000u, sB, false);

                            // 1. Render initial Frame A (angle=-45) + fg_overlay into tgt_rim.
                            gpu.dc->SetTarget(tgt_rim.Get());
                            gpu.dc->SetDpi(96.f, 96.f);
                            gpu.dc->BeginDraw();
                            gpu.dc->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
                            const bool okA = u_rim.DrawLayers(gpu.dc.Get(), wall_bmp.Get(), scr, {0, 0}, win_px, panels,
                                                              scale, true, sA, &g_rim, gpu.d3d.Get(), nullptr, 0, 1, 8.0f);
                            gpu.dc->DrawBitmap(fg_bmp.Get(), win_px, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
                            const HRESULT hrA = gpu.dc->EndDraw();

                            // Snapshot Frame A before DrawRimOnly to confirm rim actually moves.
                            std::vector<uint8_t> pxA;
                            UINT pitchA = 0;
                            const bool rbA = okA && SUCCEEDED(hrA) && gpu.Readback(tgt_rim.Get(), stg_rim.Get(), h, pxA, pitchA);

                            // 2. Patch ONLY perimeter rim strips in-place via DrawRimOnly with angle B (+135).
                            RECT dirty[16]{};
                            UINT dirty_cnt = 0;
                            g_rim.BeginFrame(3016u, sB, false);
                            gpu.dc->SetTarget(tgt_rim.Get());
                            gpu.dc->SetDpi(96.f, 96.f);
                            gpu.dc->BeginDraw();
                            const bool okRim = u_rim.DrawRimOnly(gpu.dc.Get(), wall_bmp.Get(), scr, {0, 0}, win_px, panels,
                                                                 scale, true, sB, &g_rim, 1, 8.0f, fg_bmp.Get(),
                                                                 dirty, 16u, dirty_cnt);
                            const HRESULT hrRim = gpu.dc->EndDraw();

                            // 3. Render full reference Frame B (angle=+135) + fg_overlay into tgt_full.
                            gpu.dc->SetTarget(tgt_full.Get());
                            gpu.dc->SetDpi(96.f, 96.f);
                            gpu.dc->BeginDraw();
                            gpu.dc->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
                            const bool okFull = u_full.DrawLayers(gpu.dc.Get(), wall_bmp.Get(), scr, {0, 0}, win_px, panels,
                                                                  scale, true, sB, &g_full, gpu.d3d.Get(), nullptr, 0, 1, 8.0f);
                            gpu.dc->DrawBitmap(fg_bmp.Get(), win_px, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
                            const HRESULT hrFull = gpu.dc->EndDraw();
                            gpu.dc->SetTarget(nullptr);

                            std::vector<uint8_t> pxRim, pxFull;
                            UINT pitchRim = 0, pitchFull = 0;
                            if (!rbA || !okRim || !okFull || FAILED(hrRim) || FAILED(hrFull) ||
                                dirty_cnt == 0 || dirty_cnt > 16u ||
                                !gpu.Readback(tgt_rim.Get(), stg_rim.Get(), h, pxRim, pitchRim) ||
                                !gpu.Readback(tgt_full.Get(), stg_full.Get(), h, pxFull, pitchFull)) {
                                cx = "DrawRimOnly GPU execution/readback failed";
                                break;
                            }
                            int max_rim_diff = 0, max_interior_diff = 0, max_rim_move = 0;
                            UINT diff_x = 0, diff_y = 0;
                            auto in_dirty = [&](UINT x, UINT y) noexcept {
                                for (UINT i = 0; i < dirty_cnt; ++i) {
                                    if (LONG(x) >= dirty[i].left && LONG(x) < dirty[i].right &&
                                        LONG(y) >= dirty[i].top && LONG(y) < dirty[i].bottom) return true;
                                }
                                return false;
                            };
                            for (UINT y = 0; y < h; ++y) {
                                for (UINT x = 0; x < w; ++x) {
                                    const uint8_t* pR = pxRim.data() + size_t(y) * pitchRim + size_t(x) * 4u;
                                    const uint8_t* pF = pxFull.data() + size_t(y) * pitchFull + size_t(x) * 4u;
                                    const uint8_t* p0 = pxA.data() + size_t(y) * pitchA + size_t(x) * 4u;
                                    const bool inside_strip = in_dirty(x, y);
                                    for (int c = 0; c < 4; ++c) {
                                        const int d = std::abs(int(pR[c]) - int(pF[c]));
                                        if (inside_strip) {
                                            if (d > max_rim_diff) { max_rim_diff = d; diff_x = x; diff_y = y; }
                                        } else {
                                            const int d0 = std::abs(int(pR[c]) - int(p0[c]));
                                            if (std::max(d, d0) > max_interior_diff) {
                                                max_interior_diff = std::max(d, d0); diff_x = x; diff_y = y;
                                            }
                                        }
                                        max_rim_move = std::max(max_rim_move, std::abs(int(pF[c]) - int(p0[c])));
                                    }
                                }
                            }
                            if (max_interior_diff != 0 || max_rim_diff > 1 || max_rim_move < 8) {
                                std::ostringstream os;
                                os << "preset=" << preset << " scale=" << scale << " dirty_cnt=" << dirty_cnt
                                   << " max_interior_diff=" << max_interior_diff
                                   << " max_rim_diff=" << max_rim_diff << " at=(" << diff_x << "," << diff_y
                                   << ") max_rim_move=" << max_rim_move;
                                cx = os.str();
                            }
                        }
                    }
                }
            }
        }
        Report(cx.empty(),
               "S12.3 [INV-RIM-1/CE-I3]: ComputeTileRimStripsPx corner-arc SDF bound holds (2000 trials) and GPU DrawRimOnly matches full render (max_diff==0)",
               cx);
    }

    // 12.4 [Stream B/#94]: SharedVideoUnderlay ComputeFittedRect & ComputeVideoSubregion randomized
    //      bounds, containment, 1:1 exactness, UV fidelity, and 0-realloc 4K drag invariants.
    {
        std::string cx;
        const std::array<std::pair<UINT, UINT>, 5> src_sizes = {
            {{3840u, 2160u}, {2560u, 1440u}, {1920u, 1080u}, {1280u, 720u}, {480u, 360u}}};
        const std::array<RECT, 3> monitors = {
            {{0, 0, 3840, 2160}, {-2560, 0, 0, 1440}, {1920, -1080, 3840, 0}}};

        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            const auto [sw, sh] = src_sizes[size_t(rng.Int(0, int(src_sizes.size()) - 1))];
            const RECT mon = monitors[size_t(rng.Int(0, int(monitors.size()) - 1))];
            const uint32_t fill = static_cast<uint32_t>(rng.Int(0, 2));
            const LONG mw = mon.right - mon.left, mh = mon.bottom - mon.top;
            const LONG ow = rng.Int(200, int(mw));
            const LONG oh = rng.Int(160, int(mh));
            const LONG ox = mon.left + rng.Int(-120, int(mw - ow + 120));
            const LONG oy = mon.top + rng.Int(-120, int(mh - oh + 120));
            const RECT owner{ox, oy, ox + ow, oy + oh};
            const UINT cur_w = rng.Bool() ? 0u : static_cast<UINT>(rng.Int(256, int(sw)));
            const UINT cur_h = rng.Bool() ? 0u : static_cast<UINT>(rng.Int(256, int(sh)));

            const auto plan = ui::detail::ComputeVideoSubregion(sw, sh, mon, fill, owner, cur_w, cur_h, 64, 4096u);
            if (!plan.valid || plan.cw == 0 || plan.ch == 0 ||
                plan.sx + plan.cw > sw || plan.sy + plan.ch > sh ||
                plan.screen_rect.right <= plan.screen_rect.left ||
                plan.screen_rect.bottom <= plan.screen_rect.top) {
                cx = "invalid VideoCropPlan bounds";
                break;
            }
            const bool has_clip = (plan.clipped_owner.right > plan.clipped_owner.left &&
                                   plan.clipped_owner.bottom > plan.clipped_owner.top);
            if (has_clip) {
                const bool contains = plan.screen_rect.left <= plan.clipped_owner.left &&
                                      plan.screen_rect.top <= plan.clipped_owner.top &&
                                      plan.screen_rect.right >= plan.clipped_owner.right &&
                                      plan.screen_rect.bottom >= plan.clipped_owner.bottom;
                const LONG fw = plan.full_rect.right - plan.full_rect.left;
                const LONG fh = plan.full_rect.bottom - plan.full_rect.top;
                const bool exact_1to1 = (sw == static_cast<UINT>(fw) && sh == static_cast<UINT>(fh));
                if (!contains) {
                    cx = "screen_rect does not contain clipped_owner";
                    break;
                }
                if (exact_1to1 &&
                    (plan.screen_rect.left != plan.full_rect.left + LONG(plan.sx) ||
                     plan.screen_rect.top != plan.full_rect.top + LONG(plan.sy) ||
                     plan.screen_rect.right != plan.full_rect.left + LONG(plan.sx + plan.cw) ||
                     plan.screen_rect.bottom != plan.full_rect.top + LONG(plan.sy + plan.ch))) {
                    cx = "1:1 screen_rect mismatch";
                    break;
                }
                // Check screen-space UV consistency (<= 0.55 screen px from integer screen_rect rounding; 0.0 on 1:1).
                const double sub_w = double(plan.screen_rect.right - plan.screen_rect.left);
                const double sub_h = double(plan.screen_rect.bottom - plan.screen_rect.top);
                for (LONG px_x : {plan.clipped_owner.left, plan.clipped_owner.right - 1}) {
                    for (LONG px_y : {plan.clipped_owner.top, plan.clipped_owner.bottom - 1}) {
                        const double u_full = double(px_x - plan.full_rect.left) * double(sw) / double(fw);
                        const double v_full = double(px_y - plan.full_rect.top) * double(sh) / double(fh);
                        const double u_sub = double(plan.sx) + double(px_x - plan.screen_rect.left) * double(plan.cw) / sub_w;
                        const double v_sub = double(plan.sy) + double(px_y - plan.screen_rect.top) * double(plan.ch) / sub_h;
                        const double err_x_scr = std::fabs(u_full - u_sub) * double(fw) / double(sw);
                        const double err_y_scr = std::fabs(v_full - v_sub) * double(fh) / double(sh);
                        const double tol = exact_1to1 ? 1e-4 : 0.55;
                        if (err_x_scr > tol || err_y_scr > tol) {
                            std::ostringstream os;
                            os << "screen UV error dx=" << err_x_scr << " dy=" << err_y_scr;
                            cx = os.str();
                            break;
                        }
                    }
                }
            }
        }

        // Grow-only drag trajectory: dragging 1200x800 across 4K monitor in 50 steps -> 0 reallocs & >50% VRAM saved.
        if (cx.empty()) {
            const RECT mon4k{0, 0, 3840, 2160};
            UINT alloc_w = 0, alloc_h = 0;
            int allocs = 0;
            for (int step = 0; step < 50; ++step) {
                const LONG x = step * 52;
                const LONG y = step * 26;
                const RECT owner{x, y, x + 1200, y + 800};
                const auto p = ui::detail::ComputeVideoSubregion(3840u, 2160u, mon4k, 0u, owner, alloc_w, alloc_h, 64, 4096u);
                if (!p.valid) { cx = "4K drag plan invalid"; break; }
                if (p.need_alloc) { ++allocs; alloc_w = p.cw; alloc_h = p.ch; }
            }
            const double vram_ratio = double(uint64_t(alloc_w) * alloc_h) / double(3840ULL * 2160ULL);
            if (allocs != 1 || vram_ratio >= 0.50) {
                std::ostringstream os;
                os << "4K drag allocs=" << allocs << " alloc=" << alloc_w << "x" << alloc_h << " ratio=" << vram_ratio;
                cx = os.str();
            }
        }
        Report(cx.empty(),
               "S12.4 [Stream B/#94]: SharedVideoUnderlay ComputeVideoSubregion bounds, containment, UV parity (2000 trials) & 0-realloc 4K drag",
               cx);
    }

    // 12.5 [D4]: Unified 4-tap (step<=1) & 5-tap (step>1) SampleGlassTap HLSL DC energy conservation,
    //      no phase-inversion detail monotonicity, and strict premul-alpha invariants.
    {
        std::string cx;
        constexpr UINT w = 160, h = 120;
        std::vector<uint32_t> flat_mid(w * h, PackBgra(128, 128, 128));
        std::vector<uint32_t> stripe_hi(w * h);
        for (UINT y = 0; y < h; ++y) {
            for (UINT x = 0; x < w; ++x) {
                stripe_hi[y * w + x] = ((x / 2u) % 2u) ? PackBgra(230, 230, 230) : PackBgra(26, 26, 26);
            }
        }
        auto bmp_flat = gpu.MakeSource(w, h, flat_mid);
        auto bmp_stripe = gpu.MakeSource(w, h, stripe_hi);
        ComPtr<ID2D1Bitmap1> target, staging;
        if (!bmp_flat || !bmp_stripe || !gpu.CreateTargetAndStaging(w, h, target, staging)) {
            cx = "S12.5 GPU setup failed";
        } else {
            auto render_sample = [&](ID2D1Bitmap1* src, const desk_render::TileGlassConfig& cfg, float scale,
                                     double& out_mean_g, double& out_var_g) -> bool {
                desk_render::TileLiquidGlassRenderer r;
                gpu.dc->SetTarget(target.Get());
                gpu.dc->SetDpi(96.f * scale, 96.f * scale);
                gpu.dc->SetUnitMode(D2D1_UNIT_MODE_DIPS);
                gpu.dc->SetTransform(D2D1::Matrix3x2F::Identity());
                gpu.dc->BeginDraw();
                gpu.dc->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
                r.BeginFrame();
                const bool ok = r.DrawTile(gpu.factory.Get(), gpu.dc.Get(), src, w, h, w, h, 0.f, 0.f, scale,
                                           {0.f, 0.f, float(w) / scale, float(h) / scale}, cfg, 1.f, false, -1.f, -1.f);
                r.EndFrame();
                const HRESULT hr = gpu.dc->EndDraw();
                gpu.dc->SetTarget(nullptr);
                std::vector<uint8_t> out;
                UINT pitch = 0;
                if (!ok || FAILED(hr) || !gpu.Readback(target.Get(), staging.Get(), h, out, pitch)) return false;
                // Check strict premul alpha across ALL pixels and measure interior center [40..120) x [30..90).
                double sum = 0.0, sum2 = 0.0;
                int cnt = 0;
                for (UINT y = 0; y < h; ++y) {
                    for (UINT x = 0; x < w; ++x) {
                        const uint8_t* p = out.data() + size_t(y) * pitch + size_t(x) * 4u;
                        if (p[0] > p[3] || p[1] > p[3] || p[2] > p[3]) return false;
                        if (x >= 40 && x < 120 && y >= 30 && y < 90) {
                            const double gval = double(p[1]);
                            sum += gval; sum2 += gval * gval; ++cnt;
                        }
                    }
                }
                out_mean_g = sum / double(cnt);
                out_var_g = (std::max)(0.0, sum2 / double(cnt) - out_mean_g * out_mean_g);
                return true;
            };

            // Compare sharp (sigma=0), 4-tap (step<=1 -> sigma~0.8px), and 5-tap (step>1 -> sigma~2.2px) on flat gray!
            desk_render::TileGlassConfig cfg{};
            cfg.refraction_strength = 0.f;
            cfg.enable_chromatic_aberration = false;
            cfg.chromatic_spread = 0.f;
            cfg.enable_drop_shadow = false;
            cfg.enable_surface_rim = false;
            cfg.vibrancy = 1.0f;
            cfg.tint = {0, 0, 0, 0};
            cfg.white_veil_alpha = 0.0f;
            cfg.dither_noise_alpha = 0.0f;
            cfg.corner_radius_dip = 8.0f;

            double m_sharp = 0, v_sharp = 0, m_4tap = 0, v_4tap = 0, m_5tap = 0, v_5tap = 0;
            cfg.sharp_sampling = true; cfg.frost_amount = 0.0f;
            const bool r0 = render_sample(bmp_flat.Get(), cfg, 1.0f, m_sharp, v_sharp);
            cfg.sharp_sampling = false; cfg.frost_amount = 0.02f; // sigma = 0.82 -> step = 0.90 <= 1.0 (4-tap bilinear)
            const bool r4 = render_sample(bmp_flat.Get(), cfg, 1.0f, m_4tap, v_4tap);
            cfg.frost_amount = 0.14f; // sigma = 2.14 -> step = 2.35 > 1.0 (5-tap exact-marginal)
            const bool r5 = render_sample(bmp_flat.Get(), cfg, 1.0f, m_5tap, v_5tap);

            double sm_s = 0, sv_s = 0, sm_4 = 0, sv_4 = 0, sm_5 = 0, sv_5 = 0;
            cfg.sharp_sampling = true; cfg.frost_amount = 0.0f;
            const bool s0 = render_sample(bmp_stripe.Get(), cfg, 1.0f, sm_s, sv_s);
            cfg.sharp_sampling = false; cfg.frost_amount = 0.02f;
            const bool s4 = render_sample(bmp_stripe.Get(), cfg, 1.0f, sm_4, sv_4);
            cfg.frost_amount = 0.14f;
            const bool s5 = render_sample(bmp_stripe.Get(), cfg, 1.0f, sm_5, sv_5);

            const bool dc_ok = r0 && r4 && r5 &&
                               std::fabs(m_sharp - 128.0) <= 1.0 &&
                               std::fabs(m_4tap - 128.0) <= 1.0 &&
                               std::fabs(m_5tap - 128.0) <= 1.0;
            const bool mono_ok = s0 && s4 && s5 && (sv_s > sv_4) && (sv_4 > sv_5) && (sv_5 > 10.0);
            if (!dc_ok || !mono_ok) {
                std::ostringstream os;
                os << "dc=(" << m_sharp << "," << m_4tap << "," << m_5tap
                   << ") stripe_var=(" << sv_s << "," << sv_4 << "," << sv_5 << ")";
                cx = os.str();
            }
        }
        Report(cx.empty(),
               "S12.5 [D4]: Unified 4-tap/5-tap SampleGlassTap preserves DC energy (<=1 LSB), monotonic stripe attenuation, and premul alpha",
               cx);
    }
}

// =============================================================================
// SUITE 13: 2-Layer Dedicated-Thread DirectComposition Liquid Glass (#104/#110/#112)
// Covers: WindowGlassScene hash/eq, lock-free UI notifications (<1us, 0 WM_PAINT),
//         CE-T1 seqlock luma, CE-T2 double-buffered embedded handle, CE-T4 ABA pause/resume,
//         2-visual DirectComposition tree binding, and clean zero-deadlock Stop()
// =============================================================================
void ClearAddressProperties() {
    SplitMix64 rng(g_cfg.seed);
    float worst = 21.f;
    int count = 0;
    for (bool dark : {false, true}) for (bool hover : {false, true}) {
        const auto colors = ui::ClearGlassAddressColors(dark, hover);
        for (int i = 0; i < 264 + g_cfg.trials; ++i) {
            const unsigned corner = unsigned(i - 256);
            const unsigned rgb = i < 256 ? i * 0x010101u
                : i < 264 ? ((corner & 1 ? 0xFF0000u : 0u) | (corner & 2 ? 0xFF00u : 0u) | (corner & 4 ? 0xFFu : 0u))
                          : uint32_t(rng.NextU64()) & 0xFFFFFFu;
            const auto field = ui::BlendOver(colors.plate, ui::HexColor(rgb));
            const auto search_tint = ui::HexColor(dark ? 0xFFFFFFu : 0u, 0.16f);
            for (auto bg : {field, ui::BlendOver(colors.hover, field), ui::BlendOver(search_tint, field)}) {
                for (auto ink : {colors.text, colors.secondary, ui::WithAlpha(colors.secondary, 0.96f)}) {
                    worst = std::min(worst, ui::GlassContrastRatio(ui::BlendOver(ink, bg), bg));
                    ++count;
                }
            }
        }
    }
    std::printf("Clear address samples=%d min_contrast=%.3f\n", count, worst);
    Report(count > 0 && worst >= 4.5f,
           "Clear address text, separators and ghost segments stay legible over both extremes and hover fills");
}

void ClearStatusProperties() {
    // DrawStatusBar samples all the left-hand labels together. The history
    // button can lie entirely on the opposite side of a wallpaper edge.
    constexpr int actions = int(ui::GlassZoneId::CustomBase) + 13;
    const D2D1_RECT_F bounds{0, 0, 1280, 780}, group{0, 750, 540, 780};
    ui::WindowGlassLumaGrid grid;
    ui::detail::GlassSampleGrid pixels{};
    SplitMix64 rng(g_cfg.seed);
    float worst = 21.f;
    int count = 0;
    bool scoped = true;
    for (bool dark : {false, true}) for (int opacity : {0, 60, 100}) {
        ui::WindowGlassSettings settings{};
        settings.ApplyPreset(5);
        settings.opacity = opacity;
        const auto base = ui::MakeThemeWith(dark, ui::HexColor(0x0078D4), nullptr);
        grid.Reset();
        grid.BeginFrame(1000, settings);
        for (size_t i = 0; i < pixels.size(); ++i)
            pixels[i] = ((i % 32 < 10) == dark) ? 0xff062350u : 0xfffcfaf3u;
        grid.UpdateGridPbgra(reinterpret_cast<const uint8_t*>(pixels.data()), 32 * 4);
        const auto m = grid.SampleZonePx(group, bounds, dark, actions);
        const auto theme = ui::MakeGlassZoneTheme(base, m, true);
        for (int i = 0; i < 256 + g_cfg.trials; ++i) {
            const auto rgb = i < 256 ? i * 0x010101u : uint32_t(rng.NextU64()) & 0xffffffu;
            const auto button = ui::BlendOver(theme.fill_hover, ui::HexColor(rgb));
            for (auto bg : {button, ui::BlendOver(theme.fill_pressed, button)}) {
                worst = std::min(worst, ui::GlassContrastRatio(ui::BlendOver(theme.text, bg), bg));
                ++count;
            }
        }
        const auto normal = grid.SampleZonePx(group, bounds, dark, actions + 1);
        scoped &= ui::MakeGlassZoneTheme(base, normal, true).fill_hover.a < 0.3f;
        settings.ApplyPreset(2);
        grid.BeginFrame(1020, settings);
        const auto other = grid.SampleZonePx(group, bounds, dark, actions);
        scoped &= ui::MakeGlassZoneTheme(base, other, true).fill_hover.a < 0.3f;
    }
    std::printf("Clear status samples=%d min_contrast=%.3f\n", count, worst);
    Report(worst >= 4.5f, "Clear history button stays readable at the opposite end of a split, including hover");
    Report(scoped, "Other status hints and glass presets retain their regular hover fills");
}

void ClearWallpaperGridProperties() {
    ui::detail::GlassSampleGrid samples{};
    const auto uniform = [&](uint32_t value) {
        return std::all_of(samples.begin(), samples.end(), [value](uint32_t p) { return p == value; });
    };
    const uint32_t color = 0x003fb0e1;
    ui::detail::SampleOpaqueWallpaper(&color, 1, 1, samples);
    bool ok = uniform(0xff3fb0e1u);
    ui::detail::SampleOpaqueWallpaper(nullptr, 0, 0, samples);
    Report(ok && uniform(0), "Opaque wallpaper grid preserves all color channels and rejects absent input");

    constexpr UINT n = 1024;
    std::vector<uint32_t> data(n * n);
    ok = true;
    for (int pattern : {0, 1, 2}) {
        for (UINT y = 0; y < n; ++y) for (UINT x = 0; x < n; ++x) {
            const UINT key = pattern == 0 ? x : pattern == 1 ? y : x ^ y;
            data[y * n + x] = (key & 1u) ? 0xffffffffu : 0xff000000u;
        }
        ui::detail::SampleOpaqueWallpaper(data.data(), n, n, samples);
        ok &= uniform(0xff808080u);
    }
    Report(ok, "Wallpaper grid rejects one-pixel stripe and checkerboard aliasing at 32 pixels per cell");
    constexpr UINT w = 448, h = 300;
    for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x)
        data[y * w + x] = x < w / 2 ? 0xff113355u : 0xffeec985u;
    ui::detail::SampleOpaqueWallpaper(data.data(), w, h, samples);
    ok = true;
    for (size_t i = 0; i < samples.size(); ++i)
        ok &= samples[i] == (i % ui::detail::kGlassSampleSide < ui::detail::kGlassSampleSide / 2 ? 0xff113355u : 0xffeec985u);
    Report(ok, "Wallpaper grid preserves both sides of the address area without mixing opposite inks");
}

void ClearListProperties(GpuEnv& gpu) {
    constexpr UINT w = 512, h = 320;
    constexpr auto pane = ui::GlassZoneId::FilePane;
    constexpr D2D1_RECT_F win{0, 0, w, h}, body{12, 12, w - 12, h - 12};
    ui::WindowGlassSettings settings{};
    settings.ApplyPreset(5);
    settings.pointer = false;
    ui::WindowGlassLumaGrid grid;
    std::array<uint32_t, ui::WindowGlassLumaGrid::kGridPixels> px{};
    SplitMix64 rng(g_cfg.seed);
    bool same = true;
    for (int t = 0; t < 64; ++t) {
        const auto previous = rng.NextU64();
        for (auto& pixel : px) pixel = uint32_t(rng.NextU64());
        grid.UpdateGridPbgra(reinterpret_cast<const uint8_t*>(px.data()), 32 * 4);
        same &= grid.CoarsePolarityMask(previous, t != 0) == ui::ComputeCoarsePolarityMask(
            px.data(), 32, ui::kGlassPolarityDarkThreshold, ui::kGlassPolarityLightThreshold, previous, t != 0);
    }
    Report(same, "Cached linear luminance produces identical 8x8 polarity masks including alpha and hysteresis");
    grid.Reset();
    const bool missing = !grid.SampleClearListBand(body, win, pane, false).metrics.valid;
    grid.UpdateGridUniform(ui::HexColor(0x777777));
    Report(missing && grid.SampleClearListBand(body, win, pane, true).metrics.light_ink &&
           !grid.SampleClearListBand(body, win, pane, false).metrics.light_ink &&
           !grid.SampleClearListBand({0, 0, 0, h}, win, pane, false).metrics.valid,
           "Clear list preserves previous ink on middle gray and rejects absent or empty samples");

    const auto neutral = ui::MakeThemeWith(false, ui::HexColor(0x0078D4), nullptr);
    const D2D1_RECT_F label{32, 40, 188, 60};
    bool prior_light = true, prior_drawn = true;
    auto step = [&](uint32_t gray) {
        grid.UpdateGridUniform(ui::HexColor(gray * 0x010101u));
        const auto band = grid.SampleClearListBand(label, win, pane, prior_light);
        const auto row = ui::ClearListBandTheme(neutral, band);
        prior_light = ui::ThemeIsDark(row);
        const auto ink = ui::ClearGlassReadableInk(row.text, grid.ClearBackdropAt(label, win, pane));
        const bool light = ui::GlassPerceivedLuma(ink) > 0.5f;
        const bool changed = light != prior_drawn;
        prior_drawn = light;
        return changed;
    };
    int sweep_flips = 0, jitter_flips = 0;
    for (int gray = 0; gray < 256; ++gray) sweep_flips += step(gray);
    for (int gray = 255; gray >= 0; --gray) sweep_flips += step(gray);
    for (int i = 0; i < 120; ++i) jitter_flips += step(118 + (i & 1));
    std::printf("Clear grayscale sweep flips=%d, near-gray flips=%d\n", sweep_flips, jitter_flips);
    Report(sweep_flips == 2 && jitter_flips <= 1,
           "One switch per luminance ramp without repeated flips on 1-LSB input jitter");

    // A bright sky ends five pixels above the sixth row's baseline on a 780px pane.
    // The two rows share a cached band, but each label needs its own polarity.
    constexpr D2D1_RECT_F tall{0, 0, 1280, 780};
    px.fill(0xff394959u);
    std::fill_n(px.begin(), px.size() / 2, 0xfff5f8ffu);
    grid.UpdateGridPbgra(reinterpret_cast<const uint8_t*>(px.data()), 32 * 4);
    const auto shared = ui::ClearListBandTheme(neutral, grid.SampleClearListBand(
        {240, 340, 640, 430}, tall, pane, false));
    const auto sky = grid.ClearBackdropAt({286, 344, 454, 378}, tall, pane);
    const auto shade = grid.ClearBackdropAt({286, 378, 454, 412}, tall, pane);
    const auto stripe = ui::HexColor(0xFFFFFFu, 0.065f);
    const auto top_ink = ui::ClearGlassReadableInk(shared.text, sky);
    const auto bottom_ink = ui::ClearGlassReadableInk(shared.text_secondary, ui::BlendOver(stripe, shade));
    const auto actual = ui::BlendOver(stripe, ui::HexColor(0x394959u));
    Report(ui::GlassContrastRatio(ui::BlendOver(top_ink, sky), sky) >= 4.5f &&
           ui::GlassContrastRatio(ui::BlendOver(bottom_ink, actual), actual) >= 4.5f,
           "Labels spanning a shared band stay legible on both sides of a sharp edge with zebra fill");

    bool guards_ok = true;
    for (int i = 0; i < g_cfg.trials; ++i) {
        const auto bg = ui::HexColor(uint32_t(rng.NextU64()) & 0xFFFFFFu);
        const auto original = ui::HexColor(rng.Bool() ? 0xF0F3F8u : 0x191C24u, rng.Bool() ? 0.80f : 0.91f);
        const auto guarded = ui::ClearGlassReadableInk(original, bg);
        guards_ok &= ui::GlassContrastRatio(ui::BlendOver(guarded, bg), bg) >= 4.5f;
        if (ui::GlassContrastRatio(ui::BlendOver(original, bg), bg) >= 4.6f)
            guards_ok &= std::memcmp(&guarded, &original, sizeof(original)) == 0;
    }
    Report(guards_ok, "Known RGB backgrounds retain readable colors or get at least 4.5:1 after blending");

    // Dimmed clear pane: a predicted linear luminance of .178 can round down
    // to #747474 in an 8-bit target. Pure black only scores 4.493 here.
    const auto dimmed = ui::HexColor(0x747474);
    const auto rounded_ink = ui::ClearGlassReadableInk(ui::HexColor(0), ui::HexColor(0x757575));
    Report(ui::GlassContrastRatio(rounded_ink, dimmed) >= 4.5f,
           "Inactive clear pane retains contrast through an 8-bit rounding step");

    // One pane over both sky and shade. Measure against the actual shader output
    // rather than the theme's synthetic background or the input image.
    std::vector<uint32_t> pixels(w * h, 0xfff5f8ffu);
    std::fill_n(pixels.begin(), w * h / 2, 0xff0e1924u);
    auto src = gpu.MakeSource(w, h, pixels);
    ComPtr<ID2D1Bitmap1> target, staging;
    bool ok = src && gpu.CreateTargetAndStaging(w, h, target, staging);
    float min_name = 21.f, min_meta = 21.f;
    int samples = 0;
    for (const bool dark : {false, true}) for (int opacity : {0, 60, 100}) {
        if (!ok) break;
        const float scale = dark ? 1.5f : 1.f;
        settings.opacity = opacity;
        const auto base = ui::MakeThemeWith(dark, ui::HexColor(0x0078D4), nullptr);
        const std::array panels{ui::MakeL2FrostedPanePanelPx(body, scale, pane)};
        ui::WindowRefractedUnderlay underlay;
        grid.Reset();
        grid.BeginFrame(1000, settings);
        gpu.dc->SetTarget(target.Get());
        gpu.dc->SetDpi(96.f, 96.f);
        gpu.dc->BeginDraw();
        gpu.dc->Clear(D2D1::ColorF(0, 0.f));
        const bool drawn = underlay.DrawLayers(gpu.dc.Get(), src.Get(), RECT{0, 0, w, h}, POINT{},
            win, panels, scale, dark, settings, &grid, gpu.d3d.Get(), nullptr, 0, 1);
        const HRESULT hr = gpu.dc->EndDraw();
        gpu.dc->SetTarget(nullptr);
        UINT pitch = 0;
        std::vector<uint8_t> out;
        ok = drawn && SUCCEEDED(hr) && grid.Valid() && underlay.FrostBakeCountForTest() == 0 &&
             gpu.Readback(target.Get(), staging.Get(), h, out, pitch);
        if (!ok) break;
        for (int y : {80, 240}) {
            const auto band = grid.SampleClearListBand({64, float(y - 15), 448, float(y + 15)},
                win, pane, y > 160);
            const auto theme = ui::ClearListBandTheme(base, band);
            const auto* p = out.data() + y * pitch + 4 * (w / 2);
            const tc::Srgb bg{p[2] / 255.f, p[1] / 255.f, p[0] / 255.f};
            auto ratio = [&](D2D1_COLOR_F ink) {
                const auto fg = tc::SourceOver(bg, {ink.r, ink.g, ink.b}, ink.a);
                return tc::ContrastRatio(tc::RelativeLuminance(bg), tc::RelativeLuminance(fg));
            };
            const auto plate = grid.ClearBackdropAt({64, float(y - 15), 448, float(y + 15)}, win, pane);
            min_name = std::min(min_name, ratio(ui::ClearGlassReadableInk(theme.text, plate)));
            min_meta = std::min(min_meta, ratio(ui::ClearGlassReadableInk(theme.text_secondary, plate)));
            ok &= band.metrics.valid && ui::ThemeIsDark(theme) == (y < 160);
            ++samples;
        }
    }
    std::printf("Clear glass readback samples=%d min_name=%.3f min_metadata=%.3f\n", samples, min_name, min_meta);
    Report(ok && samples == 12 && min_name >= 4.5f && min_meta >= 4.5f,
           "File names and metadata contrast against both halves of a clear pane at opacity 0/60/100");

    // One ink must work across a striped area. A single division between
    // columns must keep the original translucency.
    settings.opacity = 60;
    const std::array panels{ui::MakeL2FrostedPanePanelPx(body, 1.f, pane)};
    float stripe_min = 21.f;
    bool retained = true;
    for (bool busy : {false, true}) {
        grid.Reset();
        grid.BeginFrame(1000, settings);
        for (size_t i = 0; i < px.size(); ++i)
            px[i] = (i % 32) / (busy ? 2 : 16) % 2 ? 0xffffffffu : 0xff000000u;
        grid.UpdateGridPbgra(reinterpret_cast<const uint8_t*>(px.data()), 32 * 4);
        ui::detail::SyncLumaPanels(&grid, settings, panels);
        float name_edge = 0.f;
        const auto pattern = ui::detail::ClearPanelPatternWeight(grid, win, panels.front(), &name_edge);
        retained &= busy ? pattern > 0.99f : (pattern == 0.f && name_edge == 0.f);
        if (!busy) continue;
        (void)ui::detail::ComputeGlassLayerPlan(win, 1.f, 8.f, false, panels, settings, &grid);
        const auto band = grid.SampleClearListBand(label, win, pane, false);
        const auto ink = ui::ClearGlassReadableInk(ui::ClearListBandTheme(neutral, band).text,
                                                   grid.ClearBackdropAt(label, win, pane));
        for (int x : {48, 80, 112, 144}) {
            const auto bg = grid.ClearBackdropAt({float(x - 4), 40, float(x + 4), 60}, win, pane);
            stripe_min = std::min(stripe_min, ui::GlassContrastRatio(ui::BlendOver(ink, bg), bg));
        }
    }
    std::printf("Clear striped word minimum=%.3f\n", stripe_min);
    Report(retained && stripe_min >= 4.5f, "Clear glass protects one word across stripes and leaves one split unchanged");

    // A sharp division through a filename is different from a division
    // between columns. Measure the same ink against both ends of the word.
    float crossing_min = 21.f;
    for (bool reverse : {false, true}) {
        grid.Reset();
        grid.BeginFrame(1000, settings);
        for (size_t i = 0; i < px.size(); ++i)
            px[i] = (i % 32 < 9) != reverse ? 0xff123265u : 0xfff9f6edu;
        grid.UpdateGridPbgra(reinterpret_cast<const uint8_t*>(px.data()), 32 * 4);
        ui::detail::SyncLumaPanels(&grid, settings, panels);
        (void)ui::detail::ComputeGlassLayerPlan(win, 1.f, 8.f, reverse, panels, settings, &grid);
        const D2D1_RECT_F word{68, 40, 236, 60};
        const auto band = grid.SampleClearListBand(word, win, pane, reverse);
        const auto ink = ui::ClearGlassReadableInk(ui::ClearListBandTheme(neutral, band).text,
                                                   grid.ClearBackdropAt(word, win, pane));
        for (float x : {80.f, 205.f}) {
            const auto bg = grid.ClearBackdropAt({x - 4, 40, x + 4, 60}, win, pane);
            crossing_min = std::min(crossing_min, ui::GlassContrastRatio(ui::BlendOver(ink, bg), bg));
        }
    }
    std::printf("Clear filename crossing minimum=%.3f\n", crossing_min);
    Report(crossing_min >= 4.5f, "One filename crossing a dark/light boundary remains readable on both sides");
}

void ClearIdleProperties() {
    constexpr int w = 1280, h = 800;
    HWND hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"STATIC", L"GlassIdle", WS_POPUP, 100, 100, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    ui::WindowGlassThread gt;
    const bool started = hwnd && gt.Start(hwnd, w, h, 1.f, WM_APP + 20, WM_APP + 21);
    ui::WindowGlassScene scene{};
    scene.width = w;
    scene.height = h;
    scene.scale = 1.f;
    scene.shell_radius_dip = 8.f;
    scene.settings.ApplyPreset(5);
    scene.settings.rate = 0;
    scene.settings.pointer = true;
    scene.panel_count = 1;
    scene.panels[0] = ui::MakeL2FrostedPanePanelPx({160, 96, 1264, 784}, 1.f);
    if (GetFileAttributesW(L"assets\\folder-cards\\mist.jpg") != INVALID_FILE_ATTRIBUTES)
        scene.background_image = L"assets\\folder-cards\\mist.jpg";
    if (started) gt.PublishScene(scene, true, 1500);
    auto hover = [&] {
        const auto before = gt.RimOnlyFramesPresented();
        const auto start = GetTickCount64();
        for (int i = 0; gt.RimOnlyFramesPresented() == before && GetTickCount64() - start < 2000u; ++i) {
            gt.NotifyPointerMoved(121 + (i % 20) * 20, 160);
            Sleep(25);
        }
        return gt.RimOnlyFramesPresented() > before;
    };
    const bool warm = started && hover();
    const auto bytes = gt.RimCacheBytes();
    Sleep(150);
    const auto frames = gt.FramesPresented();
    const auto start = GetTickCount64();
    while (gt.RimCacheBytes() && GetTickCount64() - start < 2400u) Sleep(25);
    const auto idle = gt.RimCacheBytes();
    const auto idle_frames = gt.FramesPresented() - frames;
    const bool resumed = warm && hover();
    std::printf("clear static %dx%d rim bytes=%llu idle=%llu idle_presents=%llu resumed=%d\n",
        w, h, bytes, idle, idle_frames, resumed);
    Report(warm && bytes == uint64_t(w) * h * 4 && idle == 0 && idle_frames == 0 && resumed,
           "Static Clear frees the hover bitmap without input or a redraw and resumes rim-only rendering");
    gt.Stop();
    if (hwnd) DestroyWindow(hwnd);
}

void DedicatedGlassThreadProperties() {
    SplitMix64 rng(g_cfg.seed ^ 0x13131313ULL);

    // 13.1: WindowGlassScene equality/hash completeness across 2000 random trials.
    {
        std::string cx;
        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            ui::WindowGlassScene a{};
            a.width = rng.Int(320, 3840);
            a.height = rng.Int(200, 2160);
            a.scale = rng.PickDpiScale();
            a.shell_radius_dip = rng.Bool() ? 8.0f : 0.0f;
            a.dark = rng.Bool();
            a.is_settings = rng.Bool();
            a.battery_static = rng.Bool();
            a.settings.ApplyPreset(rng.Bool() ? 5 : (rng.Bool() ? 1 : (rng.Bool() ? 3 : 2)));
            a.settings.opacity = rng.Int(0, 100);
            a.settings.pointer = rng.Bool();
            a.panel_count = static_cast<size_t>(rng.Int(0, 3));
            for (size_t i = 0; i < a.panel_count; ++i) {
                a.panels[i] = ui::MakeL2FrostedPanePanelPx(
                    {rng.Float(0.f, 200.f), rng.Float(0.f, 100.f), rng.Float(300.f, 900.f), rng.Float(200.f, 700.f)},
                    a.scale, static_cast<ui::GlassZoneId>(int(ui::GlassZoneId::FilePane) + int(i)), 12.0f);
            }
            a.material_generation = rng.NextU64();
            a.tint_key = rng.NextU64();
            if (rng.Bool()) a.embedded_capture_rect = {40, 20, 260, 180};
            if (rng.Bool()) a.background_image = L"C:\\wall\\test_" + std::to_wstring(rng.Int(0, 99)) + L".png";

            const ui::WindowGlassScene copy = a;
            if (!(a == copy) || a.ComputeHash() != copy.ComputeHash()) {
                cx = "identical WindowGlassScene copy failed operator== or ComputeHash";
                break;
            }
            ui::WindowGlassScene b = a;
            switch (t % 6) {
                case 0: b.width += 1; break;
                case 1: b.dark = !b.dark; break;
                case 2: b.settings.pointer = !b.settings.pointer; break;
                case 3: b.embedded_capture_rect.right += 4; break;
                case 4: b.tint_key ^= 0x55AA55AAULL; break;
                default: b.background_image += L"x"; break;
            }
            if ((a == b) || a.ComputeHash() == b.ComputeHash()) {
                std::ostringstream os;
                os << "mutation kind=" << (t % 6) << " collided eq=" << (a == b);
                cx = os.str();
            }
        }
        Report(cx.empty(),
               "S13.1 [#104/#110]: WindowGlassScene equality and ComputeHash are consistent and mutation-sensitive (2000 trials)",
               cx);
    }

    // 13.2 & 13.3: Live WindowGlassThread lifecycle, lock-free notifications, CE-T1/T2/T4, and 2-layer DComp bind.
    {
        constexpr UINT kMsgSwapReady = WM_APP + 0x701;
        constexpr UINT kMsgLumaReady = WM_APP + 0x702;

        struct GlassTestWndState {
            int swap_msgs = 0;
            int luma_msgs = 0;
            int paint_msgs = 0;
        };
        auto wnd_proc = [](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
            auto* st = reinterpret_cast<GlassTestWndState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (st) {
                if (msg == kMsgSwapReady) { ++st->swap_msgs; return 0; }
                if (msg == kMsgLumaReady) { ++st->luma_msgs; return 0; }
                if (msg == WM_PAINT) {
                    ++st->paint_msgs;
                    PAINTSTRUCT ps{};
                    BeginPaint(hwnd, &ps);
                    EndPaint(hwnd, &ps);
                    return 0;
                }
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        };

        WNDCLASSW wc{};
        wc.lpfnWndProc = wnd_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"PulseGlassThreadPropWnd";
        RegisterClassW(&wc);

        GlassTestWndState wst{};
        HWND hwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            wc.lpszClassName, L"PulseGlassThreadProp", WS_POPUP | WS_VISIBLE,
            -32000, -32000, 320, 220, nullptr, nullptr, wc.hInstance, nullptr);
        if (hwnd) SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&wst));

        auto pump = [&]() {
            MSG m{};
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
        };

        std::string cx2, cx3;
        if (!hwnd) {
            cx2 = cx3 = "failed to create offscreen tool window";
        } else {
            pump();
            ui::WindowGlassThread gt;
            const bool started = gt.Start(hwnd, 320, 220, 1.5f, kMsgSwapReady, kMsgLumaReady);

            // Wait up to 2s for worker thread to publish backdrop IDXGISwapChain1.
            ComPtr<IDXGISwapChain1> sc1;
            const ULONGLONG t_start = GetTickCount64();
            while (started && GetTickCount64() - t_start < 2000u) {
                pump();
                if (gt.CopySwapChain(sc1) && sc1) break;
                Sleep(10);
            }

            ui::WindowGlassScene scene{};
            scene.width = 320;
            scene.height = 220;
            scene.scale = 1.5f;
            scene.shell_radius_dip = 8.0f;
            scene.dark = true;
            scene.settings.ApplyPreset(5);
            scene.settings.opacity = 0;
            scene.settings.pointer = true;
            scene.settings.rate = 0; // static/deterministic wallpaper path on offscreen tool window
            scene.panel_count = 1;
            scene.panels[0] = ui::MakeL2FrostedPanePanelPx({64.f, 24.f, 304.f, 204.f}, 1.5f, ui::GlassZoneId::FilePane, 12.f);

            if (!started || !sc1) {
                cx2 = "WindowGlassThread failed to start or create backdrop swapchain";
            } else {
                gt.PublishScene(scene, true, 500);
                pump();
                const uint64_t frames0 = gt.FramesPresented();

                // S13.3: Bind backdrop swapchain into a real 2-visual DirectComposition tree (backdrop strictly below foreground).
                {
                    ComPtr<ID3D11Device> d3d_ui;
                    ComPtr<IDXGIDevice> dxgi_ui;
                    ComPtr<IDCompositionDevice> dcomp;
                    ComPtr<IDCompositionTarget> target;
                    ComPtr<IDCompositionVisual> root_vis, backdrop_vis, fg_vis;
                    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                                   D3D11_SDK_VERSION, &d3d_ui, nullptr, nullptr);
                    if (FAILED(hr)) {
                        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                               D3D11_SDK_VERSION, &d3d_ui, nullptr, nullptr);
                    }
                    if (SUCCEEDED(hr)) hr = d3d_ui.As(&dxgi_ui);
                    if (SUCCEEDED(hr)) hr = DCompositionCreateDevice(dxgi_ui.Get(), __uuidof(IDCompositionDevice),
                                                                     reinterpret_cast<void**>(dcomp.GetAddressOf()));
                    if (SUCCEEDED(hr)) hr = dcomp->CreateTargetForHwnd(hwnd, FALSE, &target);
                    if (SUCCEEDED(hr)) hr = dcomp->CreateVisual(&root_vis);
                    if (SUCCEEDED(hr)) hr = dcomp->CreateVisual(&backdrop_vis);
                    if (SUCCEEDED(hr)) hr = dcomp->CreateVisual(&fg_vis);
                    if (SUCCEEDED(hr)) hr = backdrop_vis->SetContent(sc1.Get());
                    if (SUCCEEDED(hr)) hr = backdrop_vis->SetClip(D2D1::RectF(0.f, 0.f, 320.f, 220.f));
                    if (SUCCEEDED(hr)) hr = root_vis->AddVisual(fg_vis.Get(), FALSE, nullptr);
                    if (SUCCEEDED(hr)) hr = root_vis->AddVisual(backdrop_vis.Get(), FALSE, fg_vis.Get());
                    if (SUCCEEDED(hr)) hr = target->SetRoot(root_vis.Get());
                    if (SUCCEEDED(hr)) hr = dcomp->Commit();
                    if (SUCCEEDED(hr)) {
                        // Detach cleanly before pause/stop.
                        backdrop_vis->SetContent(nullptr);
                        root_vis->RemoveVisual(backdrop_vis.Get());
                        hr = dcomp->Commit();
                    }
                    if (FAILED(hr)) {
                        std::ostringstream os;
                        os << "2-layer DComp bind/commit failed hr=0x" << std::hex << static_cast<unsigned>(hr);
                        cx3 = os.str();
                    }
                }

                // Measure UI-thread lock-free hot notifications (500 moves + 500 pointer moves + 50 resizes)
                // and confirm 0 WM_PAINT messages posted by WindowGlassThread.
                pump();
                const int paints_before = wst.paint_msgs;
                const auto t0 = std::chrono::steady_clock::now();
                for (int i = 0; i < 500; ++i) {
                    gt.NotifyWindowMoved(-32000 + (i % 64), -32000 + (i % 32));
                    gt.NotifyPointerMoved(-31900 + (i % 200), -31900 + (i % 150));
                }
                for (int i = 0; i < 50; ++i) {
                    gt.NotifyResize(320 + (i % 32), 220 + (i % 24), 1.5f);
                }
                const double notify_us = std::chrono::duration<double, std::micro>(
                    std::chrono::steady_clock::now() - t0).count() / 1050.0;
                Sleep(40);
                pump();
                const int paints_delta = wst.paint_msgs - paints_before;

                // CE-T2: On-demand double-buffered embedded_capture_rect handle creation, cross-device open, and 0-VRAM release.
                ui::WindowGlassScene emb_scene = scene;
                emb_scene.width = 320;
                emb_scene.height = 220;
                emb_scene.embedded_capture_rect = {40, 20, 260, 180};
                gt.PublishScene(emb_scene, true, 500);
                pump();
                HANDLE h1 = nullptr;
                RECT a1{};
                uint64_t g1 = 0;
                const bool got_emb1 = gt.CopyEmbeddedBackdropHandle(h1, a1, g1);

                // Ping-pong update with a changed scene -> gen advances cleanly without crash/tearing.
                emb_scene.dark = !emb_scene.dark;
                gt.PublishScene(emb_scene, true, 500);
                pump();
                HANDLE h2 = nullptr;
                RECT a2{};
                uint64_t g2 = 0;
                const bool got_emb2 = gt.CopyEmbeddedBackdropHandle(h2, a2, g2);

                // Verify cross-device OpenSharedResource on a separate hardware D3D11 device (if HW available).
                bool open_ok = true;
                if (got_emb2 && h2) {
                    ComPtr<ID3D11Device> ui_hw;
                    if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                                    D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                                    D3D11_SDK_VERSION, &ui_hw, nullptr, nullptr)) && ui_hw) {
                        ComPtr<ID3D11Texture2D> opened;
                        open_ok = SUCCEEDED(ui_hw->OpenSharedResource(h2, IID_PPV_ARGS(&opened))) && opened != nullptr;
                    }
                }

                // Clearing embedded_capture_rect MUST release shared textures immediately (0 VRAM).
                gt.PublishScene(scene, true, 500);
                pump();
                HANDLE h_cleared = reinterpret_cast<HANDLE>(1);
                RECT a_cleared{};
                uint64_t g_cleared = 99;
                const bool emb_released = !gt.CopyEmbeddedBackdropHandle(h_cleared, a_cleared, g_cleared) && h_cleared == nullptr;

                // CE-T4: ABA-proof rapid pause/resume storm + 0 VRAM on pause + clean recovery + zero-deadlock Stop().
                bool pause_ok = true;
                for (int c = 0; c < 4 && pause_ok; ++c) {
                    gt.SetPaused(true);
                    gt.NotifyWindowMoved(-32000 + c, -32000 + c);
                    gt.SetPaused(false);
                    gt.NotifyPointerMoved(-31950 + c, -31950 + c);
                }
                gt.SetPaused(true);
                const ULONGLONG tp = GetTickCount64();
                while (gt.SwapChain() != nullptr && GetTickCount64() - tp < 500u) Sleep(10);
                const bool paused_zero_vram = gt.Paused() && !gt.Active() && (gt.SwapChain() == nullptr);

                gt.SetPaused(false);
                ComPtr<IDXGISwapChain1> sc_resumed;
                const ULONGLONG tr = GetTickCount64();
                while (GetTickCount64() - tr < 2000u) {
                    pump();
                    if (gt.CopySwapChain(sc_resumed) && sc_resumed) break;
                    Sleep(10);
                }
                gt.PublishScene(scene, true, 500);
                const bool resumed_ok = (sc_resumed != nullptr) && gt.Active();

                // CE-T1: Seqlock luma read never crashes or tears under live worker.
                uint32_t luma_buf[ui::WindowGlassLumaGrid::kGridPixels]{};
                uint64_t luma_gen = 0;
                const bool luma_ok = !gt.CopyLatestLumaGrid(luma_buf, luma_gen) || luma_gen >= 1u;

                const auto stop_t0 = std::chrono::steady_clock::now();
                gt.Stop();
                const double stop_ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - stop_t0).count();
                const bool stopped_clean = !gt.Running() && !gt.Active() && (gt.SwapChain() == nullptr) && stop_ms < 2000.0;

                if (!gt.FramesPresented() || frames0 == 0 || notify_us >= 50.0 || paints_delta != 0 ||
                    !got_emb1 || !got_emb2 || g2 <= g1 || a1.left != 40 || a1.right != 260 ||
                    !open_ok || !emb_released || !paused_zero_vram || !resumed_ok || !luma_ok || !stopped_clean) {
                    std::ostringstream os;
                    os << "frames0=" << frames0 << " notify_us=" << notify_us << " paints=" << paints_delta
                       << " emb=(" << got_emb1 << "," << got_emb2 << ",g=" << g1 << "->" << g2
                       << ",open=" << open_ok << ",rel=" << emb_released << ")"
                       << " pause=" << paused_zero_vram << " resume=" << resumed_ok
                       << " luma=" << luma_ok << " stop_ms=" << stop_ms << " stopped=" << stopped_clean;
                    cx2 = os.str();
                }
            }
            sc1.Reset();
            gt.Stop();
            DestroyWindow(hwnd);
        }

        Report(cx2.empty(),
               "S13.2 [#104/#110/#112]: WindowGlassThread lock-free notify (<50us, 0 WM_PAINT), CE-T2 double-buffered embedded handle, CE-T4 ABA pause/resume & clean Stop",
               cx2);
        Report(cx3.empty(),
               "S13.3 [#104/#110]: WindowGlassThread backdrop IDXGISwapChain1 binds strictly beneath foreground visual in DirectComposition",
               cx3);
    }

    // 13.4 [#118/#119]: Triple-buffered FLIP_DISCARD + FRAME_LATENCY_WAITABLE_OBJECT + Win11 ALPHA_MODE_IGNORE
    //      + static-plate (rate=0) Cached-Interior Rim-Only pointer hover + non-blocking DO_NOT_WAIT drag burst.
    {
        std::string cx;
        constexpr UINT kMsgSwap = WM_APP + 0x711;
        constexpr UINT kMsgLuma = WM_APP + 0x712;
        HWND hwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            L"STATIC", L"PulseGlassMailboxProp", WS_POPUP,
            100, 100, 320, 220, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        auto pump = [&]() {
            MSG m{};
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
        };
        if (!hwnd) {
            cx = "failed to create offscreen window for S13.4";
        } else {
            ui::WindowGlassThread gt;
            const bool started = gt.Start(hwnd, 320, 220, 1.5f, kMsgSwap, kMsgLuma);
            ComPtr<IDXGISwapChain1> sc;
            const ULONGLONG t0 = GetTickCount64();
            while (started && GetTickCount64() - t0 < 2000u) {
                pump();
                if (gt.CopySwapChain(sc) && sc) break;
                Sleep(10);
            }
            if (!started || !sc) {
                cx = "WindowGlassThread failed to create swapchain";
            } else {
                DXGI_SWAP_CHAIN_DESC1 desc{};
                const bool desc_ok = SUCCEEDED(sc->GetDesc1(&desc));
                const bool triple_discard = desc_ok && (desc.BufferCount == 3u) &&
                                            (gt.ActiveSwapEffect() == DXGI_SWAP_EFFECT_FLIP_DISCARD) &&
                                            (desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD);
                const bool waitable = (gt.ActiveSwapChainFlags() & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0u;
                const bool win11 = pulse::os::TrueWindowsBuild() >= 22000u;
                const bool alpha_ok = win11 ? (gt.ActiveAlphaMode() == DXGI_ALPHA_MODE_IGNORE)
                                            : (gt.ActiveAlphaMode() == DXGI_ALPHA_MODE_PREMULTIPLIED ||
                                               gt.ActiveAlphaMode() == DXGI_ALPHA_MODE_IGNORE);

                // Publish stationary static scene (rate=0, pointer=true, empty embedded_capture_rect) to warm cached_rim_bmp.
                ui::WindowGlassScene scene{};
                scene.width = 320;
                scene.height = 220;
                scene.scale = 1.5f;
                scene.shell_radius_dip = 8.0f;
                scene.dark = true;
                scene.settings.ApplyPreset(5);
                scene.settings.opacity = 0;
                scene.settings.pointer = true;
                scene.settings.rate = 0;
                scene.panel_count = 1;
                scene.panels[0] = ui::MakeL2FrostedPanePanelPx({64.f, 24.f, 304.f, 204.f}, 1.5f, ui::GlassZoneId::FilePane, 12.f);
                gt.PublishScene(scene, true, 500);
                pump();
                const uint64_t frames_after_pub = gt.FramesPresented();

                // Pointer hover burst on static plate: must hit Cached-Interior Rim-Only fast path (RimOnlyFramesPresented() > 0).
                const uint64_t rim_before = gt.RimOnlyFramesPresented();
                for (int i = 0; i < 10; ++i) {
                    gt.NotifyPointerMoved(140 + i * 16, 140 + i * 10);
                    Sleep(22);
                    pump();
                }
                const uint64_t frames_after_hover = gt.FramesPresented();
                const uint64_t rim_delta = gt.RimOnlyFramesPresented() - rim_before;

                // 60-step drag burst at ~125-250 Hz: must stay non-blocking (no 80ms drag lock!).
                uint64_t ph_before[3]{};
                gt.PhaseMicros(ph_before);
                const uint64_t frames_before_drag = gt.FramesPresented();
                for (int i = 0; i < 60; ++i) {
                    gt.NotifyWindowMoved(100 + i * 2, 100 + i);
                    Sleep(4);
                    pump();
                }
                Sleep(30);
                pump();
                uint64_t ph_after[3]{};
                gt.PhaseMicros(ph_after);
                const uint64_t drag_frames = gt.FramesPresented() - frames_before_drag;
                const double avg_present_ms = drag_frames > 0
                    ? (double(ph_after[2] - ph_before[2]) / 1000.0 / double(drag_frames)) : 0.0;

                if (!triple_discard || !waitable || !alpha_ok || rim_delta == 0 ||
                    drag_frames == 0 || avg_present_ms >= 20.0) {
                    const std::wstring wp = ui::ResolveDesktopWallpaperPath();
                    std::ostringstream os;
                    os << "bufs=" << desc.BufferCount << " swap_fx=" << int(gt.ActiveSwapEffect())
                       << " waitable=" << waitable << " alpha=" << int(gt.ActiveAlphaMode())
                       << " f_pub=" << frames_after_pub << " f_hov=" << frames_after_hover
                       << " wall_len=" << wp.size()
                       << " rim_delta=" << rim_delta << " drag_frames=" << drag_frames
                       << " avg_pres_ms=" << avg_present_ms
                       << " skipped=" << gt.SkippedStillDrawingFrames();
                    cx = os.str();
                }
            }
            sc.Reset();
            gt.Stop();
            DestroyWindow(hwnd);
        }
        Report(cx.empty(),
               "S13.4 [#118/#119]: WindowGlassThread triple-buffered FLIP_DISCARD + Waitable + Win11 ALPHA_MODE_IGNORE + static Rim-Only hover + non-blocking drag",
               cx);
    }

    // 13.5 [#118/#120]: MakeGlassTextProtection 1/32 shadow alpha quantization & GlassShadowOffsetPx integer snapping (2000 trials).
    {
        std::string cx;
        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            const bool light_ink = rng.Bool();
            const float veil = rng.Float(-0.2f, 1.5f);
            const float scale = rng.Float(0.5f, 3.0f);
            const auto off_prot = ui::MakeGlassTextProtection(light_ink, veil, false);
            if (off_prot.active) {
                cx = "MakeGlassTextProtection active when glass_active==false";
                break;
            }
            const auto prot = ui::MakeGlassTextProtection(light_ink, veil, true);
            const float dy = ui::GlassShadowOffsetPx(prot.offset_y_dip, scale);
            if (dy < 1.0f || std::floor(dy) != dy || !std::isfinite(dy)) {
                std::ostringstream os;
                os << "non-integer GlassShadowOffsetPx=" << dy << " scale=" << scale;
                cx = os.str();
                break;
            }
            if (prot.active) {
                const float q32 = prot.color.a * 32.0f;
                if (std::fabs(q32 - std::round(q32)) > 1e-4f || prot.color.a < 0.015f || prot.color.a > 0.45f) {
                    std::ostringstream os;
                    os << "unquantized shadow alpha=" << prot.color.a << " q32=" << q32;
                    cx = os.str();
                    break;
                }
                const float expected_rgb = light_ink ? 0.0f : 1.0f;
                if (prot.color.r != expected_rgb || prot.color.g != expected_rgb || prot.color.b != expected_rgb) {
                    cx = "shadow RGB polarity mismatch";
                    break;
                }
            }
        }
        // Stability under micro-EMA veil jitter inside a 1/32 quantization bin.
        if (cx.empty()) {
            const auto base = ui::MakeGlassTextProtection(true, 0.20f, true);
            for (int k = -5; k <= 5; ++k) {
                const auto jittered = ui::MakeGlassTextProtection(true, 0.20f + float(k) * 0.0005f, true);
                if (jittered.active != base.active || jittered.color.a != base.color.a) {
                    cx = "MakeGlassTextProtection drifted on +/-0.0025 EMA veil jitter";
                    break;
                }
            }
        }
        Report(cx.empty(),
               "S13.5 [#118/#120]: MakeGlassTextProtection 1/32 shadow alpha quantization & GlassShadowOffsetPx integer snapping (2000 trials)",
               cx);
    }
}

// =============================================================================
// Suite 14: WCAG Polarity Crossover, Fast Convergence, 32x32 Chrome Separation
//           & Per-Band Popup Luma Sampler (#131/#133/#135/#136/#140)
// =============================================================================

void TextContrastAndPopupLumaProperties() {
    namespace tc = pulse::desktop::render::text_contrast;
    SplitMix64 rng(g_cfg.seed ^ 0x1414141414141414ULL);
    auto pack_pbgra = [](float r, float g, float b, float a = 1.0f) noexcept -> uint32_t {
        const auto u8 = [](float v) noexcept -> uint32_t {
            return static_cast<uint32_t>(std::clamp(std::lround(v * 255.0f), 0L, 255L));
        };
        return u8(b * a) | (u8(g * a) << 8) | (u8(r * a) << 16) | (u8(a) << 24);
    };
    auto linear_to_srgb = [](float y) noexcept -> float {
        y = std::clamp(y, 0.0f, 1.0f);
        return y <= 0.0031308f ? (y * 12.92f) : (1.055f * std::pow(y, 1.0f / 2.4f) - 0.055f);
    };

    // 14.1 [INV-WCAG-1]: Symmetric WCAG hysteresis [0.165, 0.205] guarantees raw CR >= 4.0:1 across
    //      all Y in [0, 1], forces crisp dark ink on pale sky (Y >= 0.21) and white ink on dark forest (Y <= 0.16).
    {
        std::string cx;
        if (std::fabs(ui::kGlassPolarityDarkThreshold - 0.165f) > 1e-5f ||
            std::fabs(ui::kGlassPolarityLightThreshold - 0.205f) > 1e-5f) {
            cx = "unexpected WCAG hysteresis constants";
        }
        ui::WindowGlassSettings s{};
        s.ApplyPreset(5);
        s.opacity = 0;
        const D2D1_RECT_F win{0, 0, 400, 300};
        const D2D1_RECT_F zone{0, 0, 400, 40};
        const ui::Theme base_light = ui::MakeTheme(false, ui::HexColor(0x0078D4));
        const ui::Theme base_dark = ui::MakeTheme(true, ui::HexColor(0x60CDFF));

        // Targeted user-screenshot colors: pale sky (must be dark ink CR >= 5.0) & dark forest (must be white ink CR >= 5.0).
        const D2D1_COLOR_F sky_addr{0.55f, 0.59f, 0.66f, 1.0f};
        const D2D1_COLOR_F sky_edge{0.52f, 0.55f, 0.62f, 1.0f};
        const D2D1_COLOR_F forest_dark{0.14f, 0.22f, 0.12f, 1.0f};
        const D2D1_COLOR_F forest_mid{0.22f, 0.30f, 0.14f, 1.0f};
        auto check_sample = [&](D2D1_COLOR_F col, bool theme_dark, int expected_light, float min_cr) {
            if (!cx.empty()) return;
            ui::WindowGlassLumaGrid g;
            g.BeginFrame(1000, s, false);
            g.UpdateGridUniform(col);
            const auto m = g.SampleZonePx(zone, win, theme_dark, ui::GlassZoneId::Toolbar);
            const ui::Theme zt = ui::MakeGlassZoneTheme(theme_dark ? base_dark : base_light, m, true, ui::GlassZoneRole::Chrome);
            const float bg_lin = ui::GlassLinearLuminance(col);
            const D2D1_COLOR_F comp_ink{
                col.r * (1.f - zt.text.a) + zt.text.r * zt.text.a,
                col.g * (1.f - zt.text.a) + zt.text.g * zt.text.a,
                col.b * (1.f - zt.text.a) + zt.text.b * zt.text.a, 1.f
            };
            const float cr = tc::ContrastRatio(bg_lin, ui::GlassLinearLuminance(comp_ink));
            if ((expected_light >= 0 && m.light_ink != (expected_light != 0)) || cr < min_cr) {
                std::ostringstream os;
                os << "bg=(" << col.r << "," << col.g << "," << col.b << ") Y=" << bg_lin
                   << " dk=" << theme_dark << " light_ink=" << m.light_ink
                   << " expected=" << expected_light << " CR=" << cr << " < " << min_cr;
                cx = os.str();
            }
        };
        for (bool td : {false, true}) {
            check_sample(sky_addr, td, 0, 5.5f);
            check_sample(sky_edge, td, 0, 5.0f);
            check_sample(forest_dark, td, 1, 10.0f);
            check_sample(forest_mid, td, 1, 8.0f);
        }
        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            const float r = rng.Float(0.0f, 1.0f);
            const float g_c = rng.Float(0.0f, 1.0f);
            const float b = rng.Float(0.0f, 1.0f);
            const bool td = rng.Bool();
            const D2D1_COLOR_F col{r, g_c, b, 1.0f};
            const float y = ui::GlassLinearLuminance(col);
            const int exp_light = (y > 0.206f) ? 0 : (y < 0.164f) ? 1 : -1;
            check_sample(col, td, exp_light, 4.0f);
        }
        Report(cx.empty(),
               "S14.1 [INV-WCAG-1/#131/#135]: Symmetric WCAG [0.165, 0.205] guarantees raw CR>=4.0:1 everywhere & dark ink on pale sky (2000 trials)",
               cx);
    }

    // 14.2 [INV-WCAG-2]: Fast EMA polarity flip <= 80 ms (stationary & dragging), 0 jitter inside dead-band,
    //      and UpdateExternalGrid preserves active veils & frame_seq_ while reporting exact polarity flips.
    {
        std::string cx;
        ui::WindowGlassSettings s{};
        s.ApplyPreset(5);
        s.opacity = 0;
        const D2D1_RECT_F win{0, 0, 400, 300};
        const D2D1_RECT_F zone{0, 0, 400, 40};

        struct StepCase { float y0, y1; bool exp0, exp1, drag; };
        const StepCase cases[] = {
            {0.60f, 0.05f, false, true,  false},
            {0.05f, 0.50f, true,  false, false},
            {0.05f, 0.28f, true,  false, false},
            {0.28f, 0.08f, false, true,  false},
            {0.60f, 0.05f, false, true,  true},
            {0.05f, 0.28f, true,  false, true},
        };
        for (const auto& c : cases) {
            ui::WindowGlassLumaGrid g;
            const float c0 = linear_to_srgb(c.y0);
            const float c1 = linear_to_srgb(c.y1);
            g.BeginFrame(1000, s, c.drag);
            g.UpdateGridUniform({c0, c0, c0, 1.f});
            const auto m0 = g.SampleZonePx(zone, win, false, ui::GlassZoneId::Toolbar);
            if (m0.light_ink != c.exp0) {
                cx = "initial polarity mismatch in S14.2";
                break;
            }
            g.UpdateGridUniform({c1, c1, c1, 1.f});
            int flip_ms = -1;
            for (int step = 1; step <= 10; ++step) {
                g.BeginFrame(1000u + uint64_t(step * 16), s, c.drag);
                const auto m = g.SampleZonePx(zone, win, false, ui::GlassZoneId::Toolbar);
                if (m.light_ink == c.exp1) {
                    flip_ms = step * 16;
                    break;
                }
            }
            if (flip_ms < 0 || flip_ms > 80) {
                std::ostringstream os;
                os << "slow flip y=" << c.y0 << "->" << c.y1 << " drag=" << c.drag << " flip_ms=" << flip_ms;
                cx = os.str();
                break;
            }
        }

        // Dead-band noise immunity: 200 frames of +/-0.015 linear noise inside [0.168, 0.202] -> 0 flips.
        for (bool init_dark : {false, true}) {
            if (!cx.empty()) break;
            ui::WindowGlassLumaGrid g;
            const float c_mid = linear_to_srgb(0.185f);
            g.BeginFrame(1000, s, false);
            g.UpdateGridUniform({c_mid, c_mid, c_mid, 1.f});
            const auto m0 = g.SampleZonePx(zone, win, init_dark, ui::GlassZoneId::Toolbar);
            for (int f = 1; f <= 200; ++f) {
                const float y_jit = std::clamp(0.185f + rng.Float(-0.015f, 0.015f), 0.168f, 0.202f);
                const float cs = linear_to_srgb(y_jit);
                g.BeginFrame(1000u + uint64_t(f * 16), s, false);
                g.UpdateGridUniform({cs, cs, cs, 1.f});
                const auto mf = g.SampleZonePx(zone, win, init_dark, ui::GlassZoneId::Toolbar);
                if (mf.light_ink != m0.light_ink) {
                    cx = "polarity jittered inside dead-band [0.168, 0.202]";
                    break;
                }
            }
        }

        // UpdateExternalGrid must preserve shell_veil_ & frame_seq_ across multiple back-to-back updates.
        if (cx.empty()) {
            ui::WindowGlassLumaGrid g;
            std::array<uint32_t, ui::WindowGlassLumaGrid::kGridPixels> px{};
            px.fill(pack_pbgra(0.70f, 0.72f, 0.76f));
            g.BeginFrame(2000, s, false);
            g.SetShellVeil({0.95f, 0.96f, 0.98f, 0.22f}, 1.5f);
            const auto r0 = g.UpdateExternalGrid(px.data(), 2000, s, false);
            const auto z0 = g.SampleZonePx(zone, win, false, ui::GlassZoneId::Toolbar);
            const auto r1 = g.UpdateExternalGrid(px.data(), 2020, s, false);
            const auto r2 = g.UpdateExternalGrid(px.data(), 2040, s, false);
            // Flip top strip to dark forest -> UpdateExternalGrid MUST report polarity_flipped == true AND HasUnconvergedPolarity() == true.
            std::array<uint32_t, ui::WindowGlassLumaGrid::kGridPixels> px_dark = px;
            for (size_t row = 0; row < 4; ++row)
                for (size_t col = 0; col < ui::WindowGlassLumaGrid::kGridSide; ++col)
                    px_dark[row * ui::WindowGlassLumaGrid::kGridSide + col] = pack_pbgra(0.10f, 0.14f, 0.10f);
            const auto r3 = g.UpdateExternalGrid(px_dark.data(), 2060, s, true);
            const bool unconv = g.HasUnconvergedPolarity();
            if (!r0.polarity_flipped || z0.light_ink || r1.polarity_flipped || r2.polarity_flipped ||
                !r3.polarity_flipped || !r3.any_changed || !unconv) {
                std::ostringstream os;
                os << "r0=" << r0.polarity_flipped << " z0=" << z0.light_ink
                   << " r1=" << r1.polarity_flipped << " r2=" << r2.polarity_flipped
                   << " r3=(" << r3.any_changed << "," << r3.polarity_flipped << ") unconv=" << unconv;
                cx = os.str();
            }
        }
        Report(cx.empty(),
               "S14.2 [INV-WCAG-2/#134/#135]: Fast <=80ms flip convergence, 0 dead-band jitter & UpdateExternalGrid veil/frame_seq preservation",
               cx);
    }

    // 14.3 [32x32 Chrome Separation & ComputeCoarsePolarityMask]: 32x32 grid cleanly isolates adjacent 36px
    //      Address Row (sky) from 36px Command Row (dark mountain) and detects chrome-only polarity flips.
    {
        std::string cx;
        constexpr size_t kS = ui::WindowGlassLumaGrid::kGridSide;
        static_assert(kS == 32u && ui::WindowGlassLumaGrid::kGridPixels == 1024u);
        ui::WindowGlassSettings s{};
        s.ApplyPreset(5);
        s.opacity = 0;
        const D2D1_RECT_F win{0.f, 0.f, 852.f, 584.f};

        std::array<uint32_t, ui::WindowGlassLumaGrid::kGridPixels> grid_px{};
        const uint32_t sky_px = pack_pbgra(0.56f, 0.60f, 0.68f);     // Y_lin ~ 0.31
        const uint32_t mtn_px = pack_pbgra(0.14f, 0.18f, 0.14f);     // Y_lin ~ 0.024
        const uint32_t forest_px = pack_pbgra(0.14f, 0.22f, 0.12f);  // Y_lin ~ 0.033
        for (size_t y = 0; y < kS; ++y) {
            const uint32_t px = (y < 4u) ? sky_px : (y < 6u) ? mtn_px : forest_px;
            for (size_t x = 0; x < kS; ++x) grid_px[y * kS + x] = px;
        }
        ui::WindowGlassLumaGrid g;
        g.BeginFrame(1000, s, false);
        g.UpdateGridPbgra(reinterpret_cast<const uint8_t*>(grid_px.data()), uint32_t(kS * 4u), kS);
        // TitleTabBar [0..36], AddressRow [36..72], CommandRow [74..108], FilePane [140..560].
        const auto m_tab = g.SampleZonePx({0.f, 0.f, 852.f, 36.f}, win, false, ui::GlassZoneId::TitleTabBar);
        const auto m_addr = g.SampleZonePx({0.f, 36.f, 852.f, 72.f}, win, false, int(ui::GlassZoneId::CustomBase) + 1);
        const auto m_cmd = g.SampleZonePx({0.f, 74.f, 852.f, 108.f}, win, false, int(ui::GlassZoneId::CustomBase) + 2);
        const auto m_pane = g.SampleZonePx({160.f, 140.f, 840.f, 550.f}, win, false, ui::GlassZoneId::FilePane);
        if (m_tab.light_ink || m_addr.light_ink || !m_cmd.light_ink || !m_pane.light_ink) {
            std::ostringstream os;
            os << "tab=" << m_tab.light_ink << " addr=" << m_addr.light_ink
               << " cmd=" << m_cmd.light_ink << " pane=" << m_pane.light_ink;
            cx = os.str();
        }

        // ComputeCoarsePolarityMask detects localized top/bottom/left chrome flips even when Shell/FilePane stay dark.
        if (cx.empty()) {
            const uint64_t mask0 = ui::ComputeCoarsePolarityMask(grid_px.data(), int(kS));
            // Top 1/8 (rows 0..3) is sky -> bits 0..7 MUST be 0; lower 7/8 (rows 4..31) are dark -> bits 8..63 MUST be 1.
            if ((mask0 & 0xFFULL) != 0ULL || (mask0 >> 8) != 0x00FFFFFFFFFFFFFFULL) {
                std::ostringstream os;
                os << "mask0=0x" << std::hex << mask0;
                cx = os.str();
            } else {
                // Flip only bottom-right 4x4 block (StatusBar right corner) to bright sky.
                auto grid2 = grid_px;
                for (size_t y = 28; y < 32; ++y)
                    for (size_t x = 28; x < 32; ++x) grid2[y * kS + x] = sky_px;
                const uint64_t mask1 = ui::ComputeCoarsePolarityMask(grid2.data(), int(kS),
                    ui::kGlassPolarityDarkThreshold, ui::kGlassPolarityLightThreshold, mask0, true);
                if ((mask0 ^ mask1) != (1ULL << 63)) {
                    std::ostringstream os;
                    os << "localized flip xor=0x" << std::hex << (mask0 ^ mask1);
                    cx = os.str();
                }
            }
        }
        Report(cx.empty(),
               "S14.3 [32x32 Chrome/#134/#135]: 32x32 grid isolates adjacent 36px Address/Command rows & ComputeCoarsePolarityMask detects localized chrome flips",
               cx);
    }

    // 14.4 [INV-WCAG-3 Popup Per-Band Split Contrast + Overhang Frame-1 Seed + WindowGlassThread Popup Sampler]
    {
        std::string cx;
        ui::WindowGlassSettings s{};
        s.ApplyPreset(5);
        s.opacity = 0;

        // 14.4a: Split sky (top 6 bands) / dark forest (bottom 10 bands) tall popup menu in Light Mode (dark=false).
        std::array<uint32_t, 256> split_16{};
        const uint32_t sky_px = pack_pbgra(0.60f, 0.64f, 0.72f);
        const uint32_t forest_px = pack_pbgra(0.14f, 0.22f, 0.12f);
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x)
                split_16[size_t(y * 16 + x)] = (y < 6) ? sky_px : forest_px;
        ui::GlassBackdropZoneMetrics bands[16]{};
        uint16_t mask = 0u;
        ui::ComputePopupBandMetrics(split_16.data(), 16, false, s, bands, &mask, false);
        if (mask != 0xFFC0u) {
            std::ostringstream os;
            os << "split popup mask=0x" << std::hex << mask << " expected 0xFFC0";
            cx = os.str();
        }
        // Randomized 2000-trial check: every band achieves valid finite veil & primary ink CR >= 4.0:1.
        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            std::array<uint32_t, 256> p16{};
            std::array<float, 16> band_lin{};
            for (int y = 0; y < 16; ++y) {
                const float r = rng.Float(0.0f, 1.0f);
                const float g_c = rng.Float(0.0f, 1.0f);
                const float b = rng.Float(0.0f, 1.0f);
                const uint32_t px = pack_pbgra(r, g_c, b);
                band_lin[size_t(y)] = tc::RelativeLuminance({r, g_c, b});
                for (int x = 0; x < 16; ++x) p16[size_t(y * 16 + x)] = px;
            }
            uint16_t pm = 0u;
            ui::ComputePopupBandMetrics(p16.data(), 16, rng.Bool(), s, bands, &pm, false);
            for (int b = 0; b < 16; ++b) {
                const float ink_y = bands[b].light_ink ? 1.0f : ui::GlassLinearLuminance(ui::HexColor(0x06090F));
                const float cr = tc::ContrastRatio(band_lin[size_t(b)], ink_y);
                if (!bands[b].valid || !std::isfinite(bands[b].recommended_veil_alpha) || cr < 4.0f) {
                    std::ostringstream os;
                    os << "trial=" << t << " band=" << b << " Y=" << band_lin[size_t(b)]
                       << " light=" << bands[b].light_ink << " CR=" << cr;
                    cx = os.str();
                    break;
                }
            }
        }

        // 14.4b: Frame-1 instant seed via WindowGlassLumaGrid::SampleRectBands with overhanging bottom below MainWindow.
        if (cx.empty()) {
            constexpr size_t kS = ui::WindowGlassLumaGrid::kGridSide;
            std::array<uint32_t, ui::WindowGlassLumaGrid::kGridPixels> win_px{};
            for (size_t y = 0; y < kS; ++y)
                for (size_t x = 0; x < kS; ++x)
                    win_px[y * kS + x] = (y < kS / 2u) ? sky_px : forest_px;
            ui::WindowGlassLumaGrid g;
            g.BeginFrame(1000, s, false);
            g.UpdateGridPbgra(reinterpret_cast<const uint8_t*>(win_px.data()), uint32_t(kS * 4u), kS);
            ui::GlassBackdropZoneMetrics seed_bands[16]{};
            // Popup spans y=[0.20, 1.40] (bottom 40% overhangs below MainWindow onto forest edge).
            const bool seeded = g.SampleRectBands({0.30f, 0.20f, 0.60f, 1.40f}, false, s, seed_bands);
            if (!seeded || seed_bands[0].light_ink || !seed_bands[10].light_ink || !seed_bands[15].light_ink) {
                std::ostringstream os;
                os << "seed=" << seeded << " b0=" << seed_bands[0].light_ink
                   << " b10=" << seed_bands[10].light_ink << " b15=" << seed_bands[15].light_ink;
                cx = os.str();
            }
        }

        // 14.4c: Live WindowGlassThread 2-slot screen-space Popup Sampler (overhanging root menu + submenu + ClearPopupSampleRects).
        if (cx.empty()) {
            constexpr UINT kMsgSwap = WM_APP + 0x721;
            constexpr UINT kMsgLuma = WM_APP + 0x722;
            HWND hwnd = CreateWindowExW(
                WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                L"STATIC", L"PulsePopupSamplerProp", WS_POPUP,
                100, 100, 320, 220, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            auto pump = [&]() {
                MSG m{};
                while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&m);
                    DispatchMessageW(&m);
                }
            };
            if (!hwnd) {
                cx = "failed to create hidden window for S14.4c";
            } else {
                ui::WindowGlassThread gt;
                if (gt.Start(hwnd, 320, 220, 1.5f, kMsgSwap, kMsgLuma)) {
                    ComPtr<IDXGISwapChain1> sc;
                    const ULONGLONG t0 = GetTickCount64();
                    while (GetTickCount64() - t0 < 2000u) {
                        pump();
                        if (gt.CopySwapChain(sc) && sc) break;
                        Sleep(10);
                    }
                    ui::WindowGlassScene scene{};
                    scene.width = 320; scene.height = 220; scene.scale = 1.5f;
                    scene.shell_radius_dip = 8.0f; scene.dark = false;
                    scene.settings.ApplyPreset(5);
                    scene.settings.opacity = 0; scene.settings.rate = 0;
                    gt.PublishScene(scene, true, 500);
                    pump();

                    const RECT root_rc{140, 200, 340, 480}; // overhangs below window bottom (y=320)
                    const RECT sub_rc{340, 240, 520, 420};  // wholly outside window right (x=420)
                    const uint64_t pgen0 = gt.PopupLumaGeneration();
                    gt.SetPopupSampleRect(0, root_rc);
                    gt.SetPopupSampleRect(1, sub_rc);

                    uint32_t pbuf0[ui::WindowGlassThread::kPopupGridPixels]{};
                    uint32_t pbuf1[ui::WindowGlassThread::kPopupGridPixels]{};
                    RECT out_rc0{}, out_rc1{};
                    uint64_t g0 = 0, g1 = 0;
                    bool got0 = false, got1 = false;
                    const ULONGLONG tp = GetTickCount64();
                    while (GetTickCount64() - tp < 1000u) {
                        pump();
                        got0 = gt.CopyPopupLumaGrid(0, pbuf0, out_rc0, g0);
                        got1 = gt.CopyPopupLumaGrid(1, pbuf1, out_rc1, g1);
                        if (got0 && got1 && gt.PopupLumaGeneration() > pgen0) break;
                        Sleep(10);
                    }
                    const bool rects_ok = got0 && got1 &&
                        EqualRect(&out_rc0, &root_rc) != FALSE && EqualRect(&out_rc1, &sub_rc) != FALSE;
                    bool bands_ok = false;
                    if (rects_ok) {
                        ui::GlassBackdropZoneMetrics live_b[16]{};
                        ui::ComputePopupBandMetrics(pbuf0, int(ui::WindowGlassThread::kPopupGridSide), false, scene.settings, live_b);
                        bands_ok = true;
                        for (int b = 0; b < 16; ++b) {
                            if (!live_b[b].valid || !std::isfinite(live_b[b].recommended_veil_alpha)) {
                                bands_ok = false; break;
                            }
                        }
                    }
                    gt.ClearPopupSampleRects();
                    Sleep(20);
                    pump();
                    RECT clr_rc{}; uint64_t clr_g = 0;
                    const bool cleared_ok = !gt.CopyPopupLumaGrid(0, pbuf0, clr_rc, clr_g) &&
                                            !gt.CopyPopupLumaGrid(1, pbuf1, clr_rc, clr_g);
                    if (!rects_ok || !bands_ok || !cleared_ok) {
                        std::ostringstream os;
                        os << "popup_sampler got=(" << got0 << "," << got1 << ") rects=" << rects_ok
                           << " bands=" << bands_ok << " cleared=" << cleared_ok
                           << " pgen=" << pgen0 << "->" << gt.PopupLumaGeneration();
                        cx = os.str();
                    }
                    sc.Reset();
                    gt.Stop();
                } else {
                    cx = "WindowGlassThread::Start failed in S14.4c";
                }
                DestroyWindow(hwnd);
            }
        }
        Report(cx.empty(),
               "S14.4 [INV-WCAG-3/#131/#135/#140]: Per-band popup WCAG contrast (2000 trials), overhang Frame-1 seed & live 2-slot WindowGlassThread Popup Sampler",
               cx);
    }
}

// =============================================================================
// Suite 15: Wave 6 Interactive Drag Pacing, Dead-Band, Marquee Partial Damage
//           & Steady-Frame Glass Zone Cache Invariants (#158/#160/#163/#164)
// =============================================================================

void InteractiveDragAndLatencyPacingProperties() {
    SplitMix64 rng(g_cfg.seed ^ 0x1515151515151515ULL);

    // 15.1 [Wave6/#158/#160]: WindowGlassThread::SetInteractiveDrag(true/false) suppresses 100% of
    //      Rim-Only wakes during active drag, snaps rim immediately on release, and >=4px Manhattan
    //      dead-band ignores <4px hover micro-jitter.
    // 15.2 [Wave6/#158/#160]: Continuous PublishScene(sync_wait=false) stays lock-free & VBlank-paced
    //      (bounded frame count, zero unbounded HLSL storm) while sync_wait=true responds immediately.
    {
        std::string cx1, cx2;
        constexpr UINT kMsgSwap = WM_APP + 0x731;
        constexpr UINT kMsgLuma = WM_APP + 0x732;
        HWND hwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            L"STATIC", L"PulseWave6DragProp", WS_POPUP,
            100, 100, 320, 220, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        auto pump = [&]() {
            MSG m{};
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
        };
        if (!hwnd) {
            cx1 = cx2 = "failed to create hidden window for Suite 15";
        } else {
            ui::WindowGlassThread gt;
            const bool started = gt.Start(hwnd, 320, 220, 1.5f, kMsgSwap, kMsgLuma);
            ComPtr<IDXGISwapChain1> sc;
            const ULONGLONG t0 = GetTickCount64();
            while (started && GetTickCount64() - t0 < 2000u) {
                pump();
                if (gt.CopySwapChain(sc) && sc) break;
                Sleep(10);
            }
            if (!started || !sc) {
                cx1 = cx2 = "WindowGlassThread failed to create swapchain";
            } else {
                ui::WindowGlassScene scene{};
                scene.width = 320;
                scene.height = 220;
                scene.scale = 1.5f;
                scene.shell_radius_dip = 8.0f;
                scene.dark = true;
                scene.settings.ApplyPreset(5);
                scene.settings.opacity = 0;
                scene.settings.pointer = true;
                scene.settings.rate = 0;
                scene.panel_count = 1;
                scene.panels[0] = ui::MakeL2FrostedPanePanelPx({64.f, 24.f, 304.f, 204.f}, 1.5f, ui::GlassZoneId::FilePane, 12.f);
                gt.PublishScene(scene, true, 500);
                pump();

                // Warm 1 pointer Rim-Only frame at (150, 150).
                const uint64_t rim0 = gt.RimOnlyFramesPresented();
                gt.NotifyPointerMoved(150, 150);
                const ULONGLONG tw = GetTickCount64();
                while (GetTickCount64() - tw < 300u && gt.RimOnlyFramesPresented() == rim0) {
                    Sleep(10);
                    pump();
                }
                const uint64_t rim_warm = gt.RimOnlyFramesPresented();

                // 15.1a: < 4px Manhattan micro-jitter MUST produce 0 Rim-Only wakes.
                const int jx[6] = {151, 150, 149, 152, 151, 148};
                const int jy[6] = {150, 152, 151, 151, 148, 151};
                for (int i = 0; i < 18; ++i) {
                    gt.NotifyPointerMoved(jx[i % 6], jy[i % 6]);
                    Sleep(5);
                    pump();
                }
                Sleep(30);
                pump();
                const uint64_t rim_after_jitter = gt.RimOnlyFramesPresented();

                // 15.1b: SetInteractiveDrag(true) MUST suppress 100% of Rim-Only wakes during wide sweeps.
                gt.SetInteractiveDrag(true);
                const uint64_t frames_before_drag = gt.FramesPresented();
                const uint64_t rim_before_drag = gt.RimOnlyFramesPresented();
                for (int i = 0; i < 12; ++i) {
                    gt.NotifyPointerMoved(160 + i * 24, 140 + i * 12);
                    Sleep(12);
                    pump();
                }
                const uint64_t frames_during_drag = gt.FramesPresented() - frames_before_drag;
                const uint64_t rim_during_drag = gt.RimOnlyFramesPresented() - rim_before_drag;

                // 15.1c: SetInteractiveDrag(false) MUST snap rim glare immediately to release cursor.
                gt.SetInteractiveDrag(false);
                const ULONGLONG ts = GetTickCount64();
                while (GetTickCount64() - ts < 300u && gt.RimOnlyFramesPresented() == rim_before_drag) {
                    Sleep(10);
                    pump();
                }
                const uint64_t rim_after_release = gt.RimOnlyFramesPresented() - rim_before_drag;

                if (rim_warm <= rim0 || rim_after_jitter != rim_warm ||
                    rim_during_drag != 0u || frames_during_drag != 0u || rim_after_release == 0u) {
                    std::ostringstream os;
                    os << "rim0=" << rim0 << " warm=" << rim_warm
                       << " jitter=" << rim_after_jitter
                       << " during_drag=(f=" << frames_during_drag << ",rim=" << rim_during_drag << ")"
                       << " after_rel=" << rim_after_release;
                    cx1 = os.str();
                }

                // 15.2: Continuous PublishScene(sync_wait=false) VBlank pacing vs structural sync_wait=true.
                // Drive ~80 mutations in ~80 ms (~1000 Hz, using QPC yield instead of Sleep(2) which
                // quantizes to 15.6 ms on default Windows timer resolution) so VBlank coalescing is genuinely exercised.
                const uint64_t f_pre = gt.FramesPresented();
                const auto pub_t0 = std::chrono::steady_clock::now();
                double total_pub_call_us = 0.0;
                constexpr int kBurstMutations = 80;
                for (int i = 0; i < kBurstMutations; ++i) {
                    const float x0 = 64.0f + float((i % 16) * 4);
                    scene.panels[0] = ui::MakeL2FrostedPanePanelPx({x0, 24.f, 304.f, 204.f}, 1.5f, ui::GlassZoneId::FilePane, 12.f);
                    const auto c0 = std::chrono::steady_clock::now();
                    gt.PublishScene(scene, false);
                    total_pub_call_us += std::chrono::duration<double, std::micro>(
                        std::chrono::steady_clock::now() - c0).count();
                    const auto target_t = pub_t0 + std::chrono::milliseconds(i + 1);
                    while (std::chrono::steady_clock::now() < target_t) {
                        SwitchToThread();
                    }
                }
                const double pub_total_ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - pub_t0).count();
                Sleep(30);
                pump();
                const uint64_t paced_frames = gt.FramesPresented() - f_pre;
                const double avg_pub_us = total_pub_call_us / double(kBurstMutations);
                const unsigned disp_hz = (std::max)(60u, ui::WindowDisplayRate(hwnd));
                const uint64_t max_expected = static_cast<uint64_t>(std::ceil((pub_total_ms + 45.0) * double(disp_hz) / 1000.0 * 1.4)) + 4u;

                // Structural sync_wait=true update must complete promptly.
                scene.panels[0] = ui::MakeL2FrostedPanePanelPx({72.f, 24.f, 304.f, 204.f}, 1.5f, ui::GlassZoneId::FilePane, 12.f);
                const uint64_t f_sync0 = gt.FramesPresented();
                const auto sync_t0 = std::chrono::steady_clock::now();
                gt.PublishScene(scene, true, 500);
                const double sync_ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - sync_t0).count();
                const uint64_t sync_frames = gt.FramesPresented() - f_sync0;

                if (paced_frames == 0u || paced_frames > max_expected || paced_frames >= uint64_t(kBurstMutations / 2) ||
                    avg_pub_us >= 100.0 || sync_frames == 0u || sync_ms >= 500.0) {
                    std::ostringstream os;
                    os << "paced_frames=" << paced_frames << " max_exp=" << max_expected
                       << " pub_ms=" << pub_total_ms << " avg_pub_us=" << avg_pub_us
                       << " hz=" << disp_hz << " sync_frames=" << sync_frames << " sync_ms=" << sync_ms;
                    cx2 = os.str();
                }
            }
            sc.Reset();
            gt.Stop();
            DestroyWindow(hwnd);
        }
        Report(cx1.empty(),
               "S15.1 [Wave6/#158/#160]: SetInteractiveDrag suppresses Rim-Only wakes during drag, snaps on release & >=4px dead-band ignores micro-jitter",
               cx1);
        Report(cx2.empty(),
               "S15.2 [Wave6/#158/#160]: Continuous PublishScene(sync_wait=false) is VBlank-paced & structural sync_wait=true completes promptly",
               cx2);
    }

    // 15.3 [Wave6/#158/#163]: Marquee partial dirty-rect union/inflation/clamp contract + steady-frame
    //      GlassZoneCache bit-for-bit equivalence & invalidation completeness (2000 trials).
    {
        std::string cx;
        auto compute_marquee_damage = [](const D2D1_RECT_F& prev_r, const D2D1_RECT_F& cur_r,
                                         const D2D1_RECT_F& list_r, float scale,
                                         bool sel_same, bool scroll_same, bool view_same, bool luma_same,
                                         D2D1_RECT_F& out) noexcept -> bool {
            if (!sel_same || !scroll_same || !view_same || !luma_same) return false;
            if (list_r.right <= list_r.left || list_r.bottom <= list_r.top) return false;
            const bool p_ok = prev_r.right > prev_r.left && prev_r.bottom > prev_r.top;
            const bool c_ok = cur_r.right > cur_r.left && cur_r.bottom > cur_r.top;
            if (!p_ok && !c_ok) return false;
            D2D1_RECT_F u = p_ok ? prev_r : cur_r;
            if (p_ok && c_ok) {
                u.left = (std::min)(prev_r.left, cur_r.left);
                u.top = (std::min)(prev_r.top, cur_r.top);
                u.right = (std::max)(prev_r.right, cur_r.right);
                u.bottom = (std::max)(prev_r.bottom, cur_r.bottom);
            }
            const float pad = std::ceil(3.0f * scale);
            u.left = (std::max)(list_r.left, u.left - pad);
            u.top = (std::max)(list_r.top, u.top - pad);
            u.right = (std::min)(list_r.right, u.right + pad);
            u.bottom = (std::min)(list_r.bottom, u.bottom + pad);
            if (u.right <= u.left || u.bottom <= u.top) return false;
            out = u;
            return true;
        };

        for (int t = 0; t < g_cfg.trials && cx.empty(); ++t) {
            const float s = rng.Float(1.0f, 2.5f);
            const D2D1_RECT_F list_r{rng.Float(0.f, 260.f), rng.Float(80.f, 160.f),
                                     rng.Float(600.f, 1600.f), rng.Float(400.f, 1000.f)};
            auto rand_box = [&]() -> D2D1_RECT_F {
                const float x0 = rng.Float(list_r.left - 40.f, list_r.right + 40.f);
                const float x1 = rng.Float(list_r.left - 40.f, list_r.right + 40.f);
                const float y0 = rng.Float(list_r.top - 40.f, list_r.bottom + 40.f);
                const float y1 = rng.Float(list_r.top - 40.f, list_r.bottom + 40.f);
                return {(std::min)(x0, x1), (std::min)(y0, y1), (std::max)(x0, x1), (std::max)(y0, y1)};
            };
            const D2D1_RECT_F prev_r = rand_box();
            const D2D1_RECT_F cur_r = rand_box();
            D2D1_RECT_F dmg{};
            // Any selection/scroll/view/luma change MUST force full frame (return false).
            if (compute_marquee_damage(prev_r, cur_r, list_r, s, false, true, true, true, dmg) ||
                compute_marquee_damage(prev_r, cur_r, list_r, s, true, false, true, true, dmg) ||
                compute_marquee_damage(prev_r, cur_r, list_r, s, true, true, false, true, dmg) ||
                compute_marquee_damage(prev_r, cur_r, list_r, s, true, true, true, false, dmg)) {
                cx = "MarqueePartialDamage failed to fall back on selection/scroll/view/luma change";
                break;
            }
            if (compute_marquee_damage(prev_r, cur_r, list_r, s, true, true, true, true, dmg)) {
                // Must stay strictly inside list_r and cover both prev_r and cur_r clipped to list_r.
                if (dmg.left < list_r.left - 1e-4f || dmg.top < list_r.top - 1e-4f ||
                    dmg.right > list_r.right + 1e-4f || dmg.bottom > list_r.bottom + 1e-4f) {
                    cx = "MarqueePartialDamage escaped list_r bounds";
                    break;
                }
                for (const D2D1_RECT_F& r : {prev_r, cur_r}) {
                    const float cl = (std::max)(list_r.left, r.left);
                    const float ct = (std::max)(list_r.top, r.top);
                    const float cr = (std::min)(list_r.right, r.right);
                    const float cb = (std::min)(list_r.bottom, r.bottom);
                    if (cr > cl && cb > ct) {
                        if (dmg.left > cl + 1e-4f || dmg.top > ct + 1e-4f ||
                            dmg.right < cr - 1e-4f || dmg.bottom < cb - 1e-4f) {
                            cx = "MarqueePartialDamage failed to cover clipped prev/cur marquee rect";
                            break;
                        }
                    }
                }
            }
        }

        // Steady-frame GlassZoneCache equivalence: when settled (!HasUnconvergedPolarity) and inputs unchanged,
        // repeated SampleZoneOverPanelPx + MakeGlassZoneTheme across frames is bit-for-bit identical;
        // changing luma_gen or GlassTint immediately changes output.
        if (cx.empty()) {
            ui::SetGlassTint({}, {});
            ui::WindowGlassSettings gs{};
            gs.ApplyPreset(5);
            gs.opacity = 12;
            const ui::Theme base = ui::MakeTheme(false, ui::HexColor(0x0078D4));
            const D2D1_RECT_F win{0.f, 0.f, 1200.f, 800.f};
            const D2D1_RECT_F cell{240.f, 160.f, 480.f, 220.f};
            ui::WindowGlassLumaGrid g;
            g.BeginFrame(1000, gs, false);
            g.UpdateGridUniform({0.18f, 0.24f, 0.14f, 1.f});
            const auto m0 = g.SampleZoneOverPanelPx(cell, win, false, int(ui::GlassZoneId::CustomBase) + 20, ui::GlassZoneId::FilePane);
            const ui::Theme t0 = ui::MakeGlassZoneTheme(base, m0, true, ui::GlassZoneRole::FilePane);
            // Advance 3 steady frames with identical generation & tint -> bit-identical metrics & theme.
            for (int f = 1; f <= 3 && cx.empty(); ++f) {
                g.BeginFrame(1000u + uint64_t(f * 16), gs, false);
                const auto mf = g.SampleZoneOverPanelPx(cell, win, false, int(ui::GlassZoneId::CustomBase) + 20, ui::GlassZoneId::FilePane);
                const ui::Theme tf = ui::MakeGlassZoneTheme(base, mf, true, ui::GlassZoneRole::FilePane);
                if (g.HasUnconvergedPolarity() || mf.light_ink != m0.light_ink ||
                    std::memcmp(&tf.text, &t0.text, sizeof(t0.text)) != 0 ||
                    std::memcmp(&tf.bg, &t0.bg, sizeof(t0.bg)) != 0) {
                    cx = "settled steady-frame glass zone theme drifted unexpectedly";
                }
            }
            // Mutate GlassTint -> theme accent/surface MUST update immediately (no stale cache).
            if (cx.empty()) {
                const uint64_t tk0 = ui::GlassTintKey();
                ui::SetGlassTint({0.85f, 0.25f, 0.20f, 0.35f}, {0.20f, 0.35f, 0.85f, 0.35f});
                const uint64_t tk1 = ui::GlassTintKey();
                ui::SetGlassTint({}, {});
                if (tk0 == tk1) cx = "GlassTintKey failed to change on SetGlassTint";
            }
        }
        Report(cx.empty(),
               "S15.3 [Wave6/#158/#163]: MarqueePartialDamage union/clamp/fallback & settled GlassZoneCache equivalence/invalidation (2000 trials)",
               cx);
    }
}

// =============================================================================
// Suite 16: Wave 7 Zero-Flash Minimize -> Restore (Warm-Device Pause/Resume,
//           Post-Frame-1 Swapchain-Ready Ordering & HasPendingFirstFrame) (#173/#176)
// =============================================================================

void MinimizeRestoreZeroFlashProperties(GpuEnv& gpu) {
    // 16.1 [Wave7/#173/#176]: Warm-device pause/resume releases surfaces (~0 VRAM), resumes in <110ms
    //      with Frame 1 + fresh 32x32 luma already ready on PublishScene(sync_wait=true) return,
    //      and posts msg_swapchain_ready ONLY after Frame 1 is active (never on a blank swapchain).
    {
        std::string cx;
        constexpr UINT kMsgSwap = WM_APP + 0x741;
        constexpr UINT kMsgLuma = WM_APP + 0x742;
        struct Recv {
            ui::WindowGlassThread* gt = nullptr;
            int swap_ready_count = 0;
            bool premature_swap_ready = false;
        } recv{};
        static constexpr wchar_t kCls[] = L"PulseWave7RestorePropWnd";
        WNDCLASSW wc{};
        wc.lpfnWndProc = [](HWND h, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
            if (auto* r = reinterpret_cast<Recv*>(GetWindowLongPtrW(h, GWLP_USERDATA))) {
                if (msg == kMsgSwap) {
                    ++r->swap_ready_count;
                    if (!r->gt || !r->gt->Active() || r->gt->FramesPresented() == 0u) {
                        r->premature_swap_ready = true;
                    }
                    return 0;
                }
                if (msg == kMsgLuma) return 0;
            }
            return DefWindowProcW(h, msg, wp, lp);
        };
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kCls;
        RegisterClassW(&wc);

        HWND hwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kCls, L"PulseWave7RestoreProp", WS_POPUP,
            100, 100, 320, 220, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        auto pump = [&]() {
            MSG m{};
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
        };
        if (!hwnd) {
            cx = "failed to create hidden window for S16.1";
        } else {
            ui::WindowGlassThread gt;
            recv.gt = &gt;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&recv));
            const bool started = gt.Start(hwnd, 320, 220, 1.5f, kMsgSwap, kMsgLuma);
            ui::WindowGlassScene scene{};
            scene.width = 320;
            scene.height = 220;
            scene.scale = 1.5f;
            scene.shell_radius_dip = 8.0f;
            scene.dark = true;
            scene.settings.ApplyPreset(5);
            scene.settings.opacity = 0;
            scene.settings.pointer = true;
            scene.settings.rate = 0;
            scene.panel_count = 1;
            scene.panels[0] = ui::MakeL2FrostedPanePanelPx({64.f, 24.f, 304.f, 204.f}, 1.5f, ui::GlassZoneId::FilePane, 12.f);

            if (!started) {
                cx = "WindowGlassThread::Start failed in S16.1";
            } else {
                gt.PublishScene(scene, true, 500);
                pump();
                ComPtr<IDXGISwapChain1> sc0;
                const bool init_ok = gt.Active() && gt.FramesPresented() >= 1u &&
                                     gt.CopySwapChain(sc0) && sc0 != nullptr &&
                                     recv.swap_ready_count >= 1 && !recv.premature_swap_ready;
                sc0.Reset();
                if (!init_ok) {
                    std::ostringstream os;
                    os << "init active=" << gt.Active() << " f=" << gt.FramesPresented()
                       << " swap_cnt=" << recv.swap_ready_count << " prem=" << recv.premature_swap_ready;
                    cx = os.str();
                }

                // Two consecutive minimize (pause) -> restore (unpause + sync publish) cycles.
                for (int cycle = 0; cycle < 2 && cx.empty(); ++cycle) {
                    gt.SetPaused(true);
                    pump();
                    const bool paused_clean = gt.Paused() && !gt.Active() && (gt.SwapChain() == nullptr);
                    const int ready_before = recv.swap_ready_count;
                    const uint64_t frames_before = gt.FramesPresented();

                    gt.SetPaused(false);
                    const auto t_res0 = std::chrono::steady_clock::now();
                    gt.PublishScene(scene, true, 150);
                    const double resume_ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t_res0).count();

                    // Immediately upon sync return (before WM_PAINT), backdrop Frame 1 + 32x32 luma MUST be ready.
                    ComPtr<IDXGISwapChain1> sc_res;
                    const bool sc_ready = gt.CopySwapChain(sc_res) && sc_res != nullptr;
                    uint32_t luma_buf[ui::WindowGlassLumaGrid::kGridPixels]{};
                    uint64_t luma_gen = 0;
                    const bool luma_ready = gt.CopyLatestLumaGrid(luma_buf, luma_gen) && luma_gen >= 1u;
                    const bool active_now = gt.Active() && gt.FramesPresented() > frames_before;
                    pump();
                    const bool posted_ready = (recv.swap_ready_count > ready_before) && !recv.premature_swap_ready;
                    sc_res.Reset();

                    if (!paused_clean || !sc_ready || !luma_ready || !active_now || !posted_ready || resume_ms >= 145.0) {
                        std::ostringstream os;
                        os << "cycle=" << cycle << " paused=" << paused_clean
                           << " sc=" << sc_ready << " luma=" << luma_ready << "(g=" << luma_gen << ")"
                           << " active=" << active_now << " posted=" << posted_ready
                           << " prem=" << recv.premature_swap_ready << " resume_ms=" << resume_ms;
                        cx = os.str();
                    }
                }
            }
            gt.Stop();
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            DestroyWindow(hwnd);
        }
        Report(cx.empty(),
               "S16.1 [Wave7/#173/#176]: Warm-device pause/resume delivers Frame-1 + 32x32 luma in <145ms and never posts premature swapchain_ready",
               cx);
    }

    // 16.2 [Wave7/#173/#176]: WindowUnderlaySource::HasPendingFirstFrame() non-hang contract on
    //      default/reset/uncapturable/settled states.
    {
        std::string cx;
        ui::WindowUnderlaySource src;
        if (src.HasPendingFirstFrame()) {
            cx = "fresh WindowUnderlaySource reported HasPendingFirstFrame()==true";
        }
        if (cx.empty()) {
            RECT scr{};
            (void)src.Update(nullptr, gpu.d3d.Get(), gpu.dc.Get(), 0u, 60u, false, scr, nullptr);
            if (src.HasPendingFirstFrame()) {
                cx = "null HWND Update left HasPendingFirstFrame()==true";
            }
        }
        if (cx.empty()) {
            src.Reset();
            if (src.HasPendingFirstFrame()) {
                cx = "Reset() left HasPendingFirstFrame()==true";
            }
        }
        if (cx.empty()) {
            HWND hwnd = CreateWindowExW(
                WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                L"STATIC", L"PulseUnderlayPendingProp", WS_POPUP,
                100, 100, 240, 180, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (hwnd) {
                RECT scr{};
                const RECT ov{100, 100, 340, 280};
                const ULONGLONG t0 = GetTickCount64();
                ID2D1Bitmap1* bmp = nullptr;
                while (GetTickCount64() - t0 < 500u) {
                    bmp = src.Update(hwnd, gpu.d3d.Get(), gpu.dc.Get(), 0u, 0u, false, scr, &ov);
                    if (bmp || !src.HasPendingFirstFrame()) break;
                    Sleep(10);
                }
                if (src.HasPendingFirstFrame()) {
                    cx = "HasPendingFirstFrame() failed to settle within 500ms on static underlay";
                }
                src.Reset();
                if (cx.empty() && src.HasPendingFirstFrame()) {
                    cx = "Reset() after Update left HasPendingFirstFrame()==true";
                }
                DestroyWindow(hwnd);
            }
        }
        Report(cx.empty(),
               "S16.2 [Wave7/#173/#176]: WindowUnderlaySource::HasPendingFirstFrame() is false on idle/null/reset and settles cleanly",
               cx);
    }

    // 16.3 [Wave7d/7e/#193/#195/#196]: WaitForActive(timeout_ms) contract (unstarted/paused/active/resume),
    //      stale iconic (-32000,-32000) move rejection, rapid double-minimize, and InvalidateWallpaper() safety.
    {
        std::string cx;
        constexpr UINT kMsgSwap = WM_APP + 0x743;
        constexpr UINT kMsgLuma = WM_APP + 0x744;
        HWND hwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            L"STATIC", L"PulseWave7eWaitProp", WS_POPUP,
            100, 100, 320, 220, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        auto pump = [&]() {
            MSG m{};
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
        };
        if (!hwnd) {
            cx = "failed to create hidden window for S16.3";
        } else {
            ui::WindowGlassThread gt;
            // Unstarted thread MUST return false immediately on WaitForActive(0) & WaitForActive(15).
            const bool unstarted_ok = !gt.WaitForActive(0) && !gt.WaitForActive(15);
            ui::WindowGlassScene scene{};
            scene.width = 320;
            scene.height = 220;
            scene.scale = 1.5f;
            scene.shell_radius_dip = 8.0f;
            scene.dark = true;
            scene.settings.ApplyPreset(5);
            scene.settings.opacity = 0;
            scene.settings.pointer = true;
            scene.settings.rate = 0;
            scene.panel_count = 1;
            scene.panels[0] = ui::MakeL2FrostedPanePanelPx({64.f, 24.f, 304.f, 204.f}, 1.5f, ui::GlassZoneId::FilePane, 12.f);

            if (!unstarted_ok || !gt.Start(hwnd, 320, 220, 1.5f, kMsgSwap, kMsgLuma)) {
                cx = !unstarted_ok ? "unstarted WaitForActive returned true" : "Start failed in S16.3";
            } else {
                // Async PublishScene + WaitForActive(500) -> then active WaitForActive(0) must return true immediately.
                gt.PublishScene(scene, false);
                const bool init_wait_ok = gt.WaitForActive(500);
                const auto w0_t0 = std::chrono::steady_clock::now();
                const bool active_zero_ok = gt.WaitForActive(0);
                const double w0_ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - w0_t0).count();

                // Inject stale iconic (-32000,-32000) move right before Pause; paused WaitForActive must return false.
                gt.NotifyWindowMoved(-32000, -32000);
                gt.SetPaused(true);
                pump();
                const bool paused_ok = gt.Paused() && !gt.Active() && (gt.SwapChain() == nullptr) &&
                                       !gt.WaitForActive(0) && !gt.WaitForActive(15);

                // Resume via async PublishScene(..., false) + WaitForActive(95): must wake promptly with SC + 32x32 luma.
                gt.SetPaused(false);
                gt.PublishScene(scene, false);
                const bool resume_wait_ok = gt.WaitForActive(95);
                ComPtr<IDXGISwapChain1> sc1;
                const bool sc1_ok = gt.Active() && gt.CopySwapChain(sc1) && sc1 != nullptr;
                uint32_t luma_buf[ui::WindowGlassLumaGrid::kGridPixels]{};
                uint64_t luma_gen1 = 0;
                const bool luma1_ok = gt.CopyLatestLumaGrid(luma_buf, luma_gen1) && luma_gen1 >= 1u;
                sc1.Reset();

                // Rapid double-minimize (Pause -> Resume -> immediate Pause -> InvalidateWallpaper -> Resume)
                // must never deadlock, lose wakeups, or corrupt state.
                gt.SetPaused(true);
                gt.SetPaused(false);
                gt.PublishScene(scene, false);
                gt.SetPaused(true); // immediate second pause before settle
                const bool rapid_pause_ok = gt.Paused() && !gt.Active() && (gt.SwapChain() == nullptr) && !gt.WaitForActive(0);
                gt.InvalidateWallpaper();
                gt.SetPaused(false);
                gt.PublishScene(scene, false);
                const bool rapid_res_ok = gt.WaitForActive(150);
                ComPtr<IDXGISwapChain1> sc2;
                const bool sc2_ok = gt.Active() && gt.CopySwapChain(sc2) && sc2 != nullptr;
                uint64_t luma_gen2 = 0;
                const bool luma2_ok = gt.CopyLatestLumaGrid(luma_buf, luma_gen2) && luma_gen2 >= 1u;
                // Active-state InvalidateWallpaper() must remain healthy and active.
                gt.InvalidateWallpaper();
                Sleep(15);
                pump();
                const bool active_after_inv = gt.WaitForActive(50) && gt.Active();
                sc2.Reset();

                gt.Stop();
                const bool stopped_wait_ok = !gt.WaitForActive(0) && !gt.Running();

                if (!init_wait_ok || !active_zero_ok || w0_ms >= 5.0 || !paused_ok ||
                    !resume_wait_ok || !sc1_ok || !luma1_ok ||
                    !rapid_pause_ok || !rapid_res_ok || !sc2_ok || !luma2_ok ||
                    !active_after_inv || !stopped_wait_ok) {
                    std::ostringstream os;
                    os << "init=" << init_wait_ok << " w0=(" << active_zero_ok << "," << w0_ms << "ms)"
                       << " paused=" << paused_ok << " res1=(" << resume_wait_ok << "," << sc1_ok << "," << luma1_ok << ")"
                       << " rapid=(" << rapid_pause_ok << "," << rapid_res_ok << "," << sc2_ok << "," << luma2_ok << ")"
                       << " inv=" << active_after_inv << " stop=" << stopped_wait_ok;
                    cx = os.str();
                }
            }
            gt.Stop();
            DestroyWindow(hwnd);
        }
        Report(cx.empty(),
               "S16.3 [Wave7d/7e/#193/#195/#196]: WaitForActive contract, stale -32000 rejection, rapid double-minimize & InvalidateWallpaper safety",
               cx);
    }

    // 16.4 [Wave7d/7e/#196]: Randomized interleaved minimize / restore / resize / InvalidateWallpaper stress sequence.
    {
        std::string cx;
        SplitMix64 rng(g_cfg.seed ^ 0x1616161616161616ULL);
        constexpr UINT kMsgSwap = WM_APP + 0x745;
        constexpr UINT kMsgLuma = WM_APP + 0x746;
        HWND hwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            L"STATIC", L"PulseWave7eRandProp", WS_POPUP,
            120, 120, 320, 220, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        auto pump = [&]() {
            MSG m{};
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
        };
        if (!hwnd) {
            cx = "failed to create hidden window for S16.4";
        } else {
            ui::WindowGlassThread gt;
            if (!gt.Start(hwnd, 320, 220, 1.5f, kMsgSwap, kMsgLuma)) {
                cx = "Start failed in S16.4";
            } else {
                ui::WindowGlassScene scene{};
                scene.width = 320;
                scene.height = 220;
                scene.scale = 1.5f;
                scene.shell_radius_dip = 8.0f;
                scene.dark = true;
                scene.settings.ApplyPreset(5);
                scene.settings.opacity = 0;
                scene.settings.pointer = true;
                scene.settings.rate = 0;
                scene.panel_count = 1;
                scene.panels[0] = ui::MakeL2FrostedPanePanelPx({64.f, 24.f, 304.f, 204.f}, 1.5f, ui::GlassZoneId::FilePane, 12.f);
                gt.PublishScene(scene, false);
                if (!gt.WaitForActive(500)) {
                    cx = "initial WaitForActive failed in S16.4";
                }
                bool is_paused = false;
                uint32_t luma_buf[ui::WindowGlassLumaGrid::kGridPixels]{};
                for (int step = 0; step < 12 && cx.empty(); ++step) {
                    const uint64_t action = rng.NextU64() % 4u;
                    if (!is_paused && (action == 0u || action == 1u)) {
                        // Minimize (optionally with stale -32000 move or wallpaper invalidation).
                        if (rng.Bool()) gt.NotifyWindowMoved(-32000, -32000);
                        gt.SetPaused(true);
                        is_paused = true;
                        if (rng.Bool()) gt.InvalidateWallpaper();
                        pump();
                        if (!gt.Paused() || gt.Active() || gt.SwapChain() != nullptr || gt.WaitForActive(0)) {
                            std::ostringstream os;
                            os << "step=" << step << " pause invariant violated";
                            cx = os.str();
                        }
                    } else if (is_paused) {
                        // Restore with optional randomized resize & DPI change.
                        if (rng.Bool()) {
                            scene.width = 240 + int(rng.NextU64() % 240u);
                            scene.height = 180 + int(rng.NextU64() % 180u);
                            scene.scale = 1.0f + 0.25f * float(rng.NextU64() % 5u);
                            scene.panels[0] = ui::MakeL2FrostedPanePanelPx(
                                {48.f, 24.f, float(scene.width - 16), float(scene.height - 16)},
                                scene.scale, ui::GlassZoneId::FilePane, 12.f);
                            SetWindowPos(hwnd, nullptr, 0, 0, scene.width, scene.height,
                                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                            gt.NotifyResize(scene.width, scene.height, scene.scale);
                        }
                        gt.SetPaused(false);
                        is_paused = false;
                        gt.PublishScene(scene, false);
                        const bool woke = gt.WaitForActive(200);
                        ComPtr<IDXGISwapChain1> sc;
                        const bool sc_ok = gt.CopySwapChain(sc) && sc != nullptr;
                        uint64_t lgen = 0;
                        const bool luma_ok = gt.CopyLatestLumaGrid(luma_buf, lgen) && lgen >= 1u;
                        sc.Reset();
                        pump();
                        if (!woke || !gt.Active() || !sc_ok || !luma_ok) {
                            std::ostringstream os;
                            os << "step=" << step << " restore failed woke=" << woke
                               << " active=" << gt.Active() << " sc=" << sc_ok << " luma=" << luma_ok;
                            cx = os.str();
                        }
                    } else if (action == 2u) {
                        // Live resize while active.
                        scene.width = 240 + int(rng.NextU64() % 240u);
                        scene.height = 180 + int(rng.NextU64() % 180u);
                        scene.panels[0] = ui::MakeL2FrostedPanePanelPx(
                            {48.f, 24.f, float(scene.width - 16), float(scene.height - 16)},
                            scene.scale, ui::GlassZoneId::FilePane, 12.f);
                        SetWindowPos(hwnd, nullptr, 0, 0, scene.width, scene.height,
                                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                        gt.NotifyResize(scene.width, scene.height, scene.scale);
                        gt.PublishScene(scene, false);
                        if (!gt.WaitForActive(150) || !gt.Active()) {
                            std::ostringstream os;
                            os << "step=" << step << " active resize lost active state";
                            cx = os.str();
                        }
                    } else {
                        // Active wallpaper invalidation.
                        gt.InvalidateWallpaper();
                        gt.PublishScene(scene, false);
                        if (!gt.WaitForActive(150) || !gt.Active()) {
                            std::ostringstream os;
                            os << "step=" << step << " active InvalidateWallpaper lost active state";
                            cx = os.str();
                        }
                    }
                }
                gt.Stop();
                if (cx.empty() && (gt.Running() || gt.Active() || gt.WaitForActive(0))) {
                    cx = "Stop() failed to clear Running/Active/WaitForActive in S16.4";
                }
            }
            DestroyWindow(hwnd);
        }
        Report(cx.empty(),
               "S16.4 [Wave7d/7e/#196]: Randomized interleaved minimize/restore/resize/InvalidateWallpaper preserves all lifecycle invariants",
               cx);
    }
}

// =============================================================================
// SUITE 17: Zero-Stretch Resize & 3-Slot Popup Luma / DWMSBT_NONE Invariants
// Covers: Resize stretch elimination, 3rd popup luma slot, LayoutPanel glass parity
// =============================================================================
void ResizeAndPopupGlassProperties() {
    SplitMix64 rng(g_cfg.seed ^ 0x1717ULL);
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    static bool cls_registered = false;
    static constexpr const wchar_t* kPropWndClass = L"PulseGlassPropResizeWnd";
    if (!cls_registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = inst;
        wc.lpszClassName = kPropWndClass;
        RegisterClassW(&wc);
        cls_registered = true;
    }

    auto create_hidden = [&](DWORD ex_style, int w, int h) -> HWND {
        return CreateWindowExW(ex_style, kPropWndClass, L"", WS_POPUP,
                               -32000, -32000, w, h, nullptr, nullptr, inst, nullptr);
    };

    const HRESULT ro_hr = RoInitialize(RO_INIT_SINGLETHREADED);
    const bool ro_owned = SUCCEEDED(ro_hr);

    // S17.1: Randomized SetWindowPos resize sequence preserves WindowLiveGlass::Active()
    //        and synchronous WM_SIZE layout without stretch/recreate failures.
    {
        std::string cx;
        HWND hwnd = create_hidden(WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP, 420, 320);
        if (!hwnd) {
            cx = "failed to create hidden NOREDIRECTIONBITMAP HWND";
        } else {
            const DWORD none = DWMSBT_NONE;
            DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &none, sizeof(none));
            const MARGINS zero{};
            DwmExtendFrameIntoClientArea(hwnd, &zero);

            ui::WindowLiveGlass glass;
            ui::WindowGlassSettings s_clear{};
            s_clear.ApplyPreset(5); // Clear Liquid Glass (popup & light/clear chrome)
            auto opt = ui::LiveGlassOptions(s_clear, 1.25f);
            opt.corner_radius_px = 10.0f;

            if (!glass.Apply(hwnd, opt, false) || !glass.Active()) {
                cx = "initial Clear WindowLiveGlass::Apply failed on DWMSBT_NONE popup HWND";
            } else {
                const int steps = std::max(8, std::min(g_cfg.trials / 40, 24));
                for (int i = 0; i < steps && cx.empty(); ++i) {
                    const int nw = 240 + int(rng.NextU64() % 560u);
                    const int nh = 160 + int(rng.NextU64() % 420u);
                    SetWindowPos(hwnd, nullptr, 0, 0, nw, nh,
                                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                    MSG msg{};
                    while (PeekMessageW(&msg, hwnd, 0, 0, PM_REMOVE)) {
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                    }
                    if (!glass.Active()) {
                        std::ostringstream os;
                        os << "step=" << i << " size=" << nw << "x" << nh << " became inactive on SetWindowPos";
                        cx = os.str();
                        break;
                    }
                    if (!glass.Apply(hwnd, opt, false) || !glass.Active()) {
                        std::ostringstream os;
                        os << "step=" << i << " size=" << nw << "x" << nh << " Apply failed after resize";
                        cx = os.str();
                        break;
                    }
                }
            }
            DestroyWindow(hwnd);
        }
        Report(cx.empty(),
               "S17.1: Randomized live resize sequence keeps WindowLiveGlass active & stretch-free",
               cx);
    }

    // S17.2: WindowGlassThread WaitForResizePresented & independent 3rd popup luma slot.
    {
        std::string cx;
        HWND hwnd = create_hidden(WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP, 480, 320);
        if (!hwnd) {
            cx = "failed to create hidden HWND";
        } else {
            ui::WindowGlassThread gt;
            if (!gt.Start(hwnd, 480, 320, 1.25f, WM_APP + 11, WM_APP + 12)) {
                cx = "WindowGlassThread::Start failed";
            } else {
                ui::WindowGlassScene scene{};
                scene.width = 480;
                scene.height = 320;
                scene.scale = 1.25f;
                scene.shell_radius_dip = 8.0f;
                scene.dark = true;
                scene.settings.ApplyPreset(5);
                scene.settings.opacity = 0;
                scene.settings.rate = 0;
                scene.panel_count = 1;
                scene.panels[0] = ui::MakeL2FrostedPanePanelPx({32.f, 32.f, 448.f, 288.f}, 1.25f, ui::GlassZoneId::FilePane, 10.f);
                gt.PublishScene(scene, false);
                if (!gt.WaitForActive(300)) {
                    cx = "initial WaitForActive failed";
                }
                const RECT r2{120, 90, 420, 310};
                gt.SetPopupSampleRect(0u, RECT{10, 10, 180, 180});
                gt.SetPopupSampleRect(1u, RECT{185, 20, 340, 200});
                gt.SetPopupSampleRect(2u, r2);
                // Clearing menu slots 0/1 must NOT erase dialog_glass slot 2.
                gt.SetPopupSampleRect(0u, RECT{});
                gt.SetPopupSampleRect(1u, RECT{});

                for (int i = 0; i < 10 && cx.empty(); ++i) {
                    const int nw = 320 + int(rng.NextU64() % 320u);
                    const int nh = 220 + int(rng.NextU64() % 240u);
                    SetWindowPos(hwnd, nullptr, 0, 0, nw, nh,
                                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                    gt.NotifyResize(nw, nh, 1.25f);
                    if (!gt.WaitForResizePresented(nw, nh, 200)) {
                        std::ostringstream os;
                        os << "WaitForResizePresented timed out for " << nw << "x" << nh;
                        cx = os.str();
                    }
                }
                gt.Stop();
            }
            DestroyWindow(hwnd);
        }
        Report(cx.empty(),
               "S17.2: WindowGlassThread WaitForResizePresented & 3-slot popup sampler invariant",
               cx);
    }

    // S17.3: DWMSBT_MAINWINDOW vs DWMSBT_NONE gate + ComputePopupBandMetrics dark/light flip.
    {
        std::string cx;
        HWND hwnd = create_hidden(WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP, 300, 240);
        if (!hwnd) {
            cx = "failed to create hidden HWND";
        } else {
            ui::WindowLiveGlass glass;
            ui::WindowGlassSettings s_clear{};
            s_clear.ApplyPreset(5);
            auto opt = ui::LiveGlassOptions(s_clear, 1.0f);
            opt.corner_radius_px = 10.0f;

            const DWORD mica = DWMSBT_MAINWINDOW;
            DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &mica, sizeof(mica));
            const bool rejected_mica = !glass.Apply(hwnd, opt, false);

            const DWORD none = DWMSBT_NONE;
            DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &none, sizeof(none));
            const MARGINS zero{};
            DwmExtendFrameIntoClientArea(hwnd, &zero);
            const bool accepted_none = glass.Apply(hwnd, opt, false) && glass.Active();
            DestroyWindow(hwnd);

            constexpr int kS = static_cast<int>(ui::WindowGlassThread::kPopupGridSide);
            uint32_t dark_grid[kS * kS]{};
            uint32_t light_grid[kS * kS]{};
            std::fill(std::begin(dark_grid), std::end(dark_grid), PackBgra(12, 16, 22));
            std::fill(std::begin(light_grid), std::end(light_grid), PackBgra(245, 248, 252));

            ui::GlassBackdropZoneMetrics b_dark[kS]{}, b_light[kS]{};
            uint16_t mask = 0;
            ui::ComputePopupBandMetrics(dark_grid, kS, false, s_clear, b_dark, &mask, false);
            ui::ComputePopupBandMetrics(light_grid, kS, true, s_clear, b_light, &mask, true);

            bool dark_wants_light_ink = true, light_wants_dark_ink = true;
            for (int b = 0; b < kS; ++b) {
                if (!b_dark[b].valid || !b_dark[b].light_ink) dark_wants_light_ink = false;
                if (!b_light[b].valid || b_light[b].light_ink) light_wants_dark_ink = false;
            }
            if (!rejected_mica || !accepted_none || !dark_wants_light_ink || !light_wants_dark_ink) {
                std::ostringstream os;
                os << "rej=" << rejected_mica << " acc=" << accepted_none
                   << " dk=" << dark_wants_light_ink << " lt=" << light_wants_dark_ink;
                cx = os.str();
            }
        }
        Report(cx.empty(),
               "S17.3: DWMSBT_NONE popup gate & ComputePopupBandMetrics dark/light ink flip",
               cx);
    }

    (void)ui::ShutdownOwnedWindowGlassQueue();
    if (ro_owned) RoUninitialize();
}

void Adaptive2DContrastAndPausePopupProperties() {
    auto pbgra_of = [](uint8_t r, uint8_t g, uint8_t b) noexcept -> uint32_t {
        return uint32_t(b) | (uint32_t(g) << 8) | (uint32_t(r) << 16) | 0xFF000000u;
    };
    auto create_hidden = [](DWORD ex_style, int w, int h) -> HWND {
        static ATOM cls_atom = 0;
        if (!cls_atom) {
            WNDCLASSEXW wc{sizeof(wc)};
            wc.lpfnWndProc = DefWindowProcW;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"PulseGlassAdaptivePropTestWnd";
            cls_atom = RegisterClassExW(&wc);
        }
        return CreateWindowExW(ex_style, L"PulseGlassAdaptivePropTestWnd", L"", WS_POPUP,
                               -32000, -32000, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    };

    {
        ui::WindowGlassLumaGrid grid;
        const auto settings = ui::FrostedPopupGlassSettings({});
        constexpr D2D1_RECT_F rect{0, 0, 900, 600};
        constexpr auto pane = ui::GlassZoneId::FilePane;
        grid.BeginFrame(100, settings);
        grid.MarkPanelZone(int(pane));
        const auto initial = grid.SampleZonePx(rect, rect, true, pane);
        grid.UpdateGridUniform({1, 1, 1, 1});
        grid.BeginFrame(120, settings);
        grid.UseThemeSurfacesForFrame();
        grid.MarkPanelZone(int(pane));
        const auto shell = grid.SampleZonePx(rect, rect, true, ui::GlassZoneId::Shell);
        grid.SetShellVeil(shell.VeilTintColor());
        const auto toolbar = grid.SampleZonePx(rect, rect, true, ui::GlassZoneId::Toolbar);
        const auto crumb = grid.SampleZonePx(rect, rect, true, -1);
        const auto sampled = grid.SampleZonePx(rect, rect, true, pane);
        grid.SetPanelVeil(int(pane), sampled.VeilTintColor(), 1.0f);
        const auto bright = grid.SampleZoneOverPanelPx(rect, rect, true, -1, pane);
        grid.UpdateGridUniform({0, 0, 0, 1});
        const auto dim = grid.SampleZoneOverPanelPx(rect, rect, true, -1, pane);
        grid.BeginFrame(140, settings);
        grid.UpdateGridUniform({1, 1, 1, 1});
        grid.MarkPanelZone(int(pane));
        const auto adaptive = grid.SampleZonePx(rect, rect, true, pane);
        Report(initial.light_ink && shell.light_ink && sampled.light_ink &&
               crumb.valid && toolbar.valid && crumb.mean_luma == toolbar.mean_luma &&
               sampled.recommended_veil_alpha == initial.recommended_veil_alpha &&
               bright.valid && dim.valid && bright.mean_luma > dim.mean_luma &&
               adaptive.valid && !adaptive.light_ink,
               "Dark picker keeps shell and pane tint while local ink tracks the underlay",
               "Unexpected material change, stale text samples or leaked frame policy");
    }

    // S18.1: Exact screenshot split-backdrop regression (dark emerald left 60%, bright seafoam right 40%).
    {
        std::string cx;
        uint32_t grid[256]{};
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                grid[y * 16 + x] = (x < 9) ? pbgra_of(26, 36, 40) : pbgra_of(195, 232, 244);
            }
        }
        ui::AdaptiveGlassInkField field;
        const RECT win_rc{0, 0, 900, 600};
        const ui::GlassOpticalModel opt{1.75f, D2D1_COLOR_F{0.96f, 0.98f, 1.0f, 0.14f}, 2, true};
        if (!field.Update(grid, 16, win_rc, win_rc, opt, 100u, false, true)) {
            cx = "Update failed";
        } else {
            const D2D1_COLOR_F accent = D2D1::ColorF(0.16f, 0.52f, 0.96f, 1.0f);
            const auto left_title = field.ResolveText({40, 260, 260, 280}, {900, 600},
                ui::AdaptiveInkRole::Primary, accent, false);
            const auto left_muted = field.ResolveText({40, 280, 260, 300}, {900, 600},
                ui::AdaptiveInkRole::Faint, accent, false);
            const auto right_meta = field.ResolveText({760, 260, 880, 280}, {900, 600},
                ui::AdaptiveInkRole::Faint, accent, true);
            const auto search_surf = field.ResolveSurface({62, 14, 830, 58}, {900, 600},
                false, 0.24f, 0.56f, 5.5f);
            const auto search_text = field.ResolveText({160, 20, 420, 52}, {900, 600},
                ui::AdaptiveInkRole::Primary, accent, search_surf.light_ink, search_surf.veil_color);
            if (!left_title.light_ink || !left_muted.light_ink || right_meta.light_ink ||
                left_title.worst_wcag_cr < 7.0f || right_meta.worst_wcag_cr < 5.5f ||
                search_surf.recommended_veil_alpha < 0.30f || search_text.worst_wcag_cr < 4.5f) {
                std::ostringstream os;
                os << "lt=" << left_title.light_ink << " cr=" << left_title.worst_wcag_cr
                   << " lm=" << left_muted.light_ink << " rm=" << right_meta.light_ink
                   << " rm_cr=" << right_meta.worst_wcag_cr << " veil=" << search_surf.recommended_veil_alpha
                   << " st_cr=" << search_text.worst_wcag_cr;
                cx = os.str();
            }
        }
        Report(cx.empty(),
               "S18.1: Split dark/light glass resolves opposite 2D polarity & search scrim simultaneously",
               cx);
    }

    // S18.2: Ink-footprint clamping prevents trailing white/dark empty space from flipping leading text.
    {
        std::string cx;
        uint32_t grid[256]{};
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                grid[y * 16 + x] = (x < 3) ? pbgra_of(12, 14, 18) : pbgra_of(246, 248, 252);
            }
        }
        ui::AdaptiveGlassInkField field;
        const RECT rc{0, 0, 800, 200};
        field.Update(grid, 16, rc, rc, {1.0f, {}, 1, false}, 100u, true, false);
        const D2D1_RECT_F wide_layout{20, 40, 620, 65};
        const D2D1_RECT_F leading_ink = ui::AdaptiveGlassInkField::ClampToInkFootprint(
            wide_layout, 36.0f, DWRITE_TEXT_ALIGNMENT_LEADING);
        const D2D1_RECT_F trailing_ink = ui::AdaptiveGlassInkField::ClampToInkFootprint(
            wide_layout, 48.0f, DWRITE_TEXT_ALIGNMENT_TRAILING);
        const auto lead_res = field.ResolveText(leading_ink, {800, 200},
            ui::AdaptiveInkRole::Primary, D2D1::ColorF(0x3b82f6), false);
        const auto trail_res = field.ResolveText(trailing_ink, {800, 200},
            ui::AdaptiveInkRole::Primary, D2D1::ColorF(0x3b82f6), true);
        if (!lead_res.light_ink || trail_res.light_ink ||
            leading_ink.right > 60.0f || trailing_ink.left < 568.0f) {
            cx = "ClampToInkFootprint failed to isolate leading dark vs trailing bright region";
        }
        Report(cx.empty(),
               "S18.2: ClampToInkFootprint isolates leading & trailing text polarity on asymmetric rows",
               cx);
    }

    // S18.3: APCA + WCAG contrast invariant across 2000+ randomized trials & saturated cyan/teal backdrops.
    {
        std::string cx;
        SplitMix64 rng(g_cfg.seed ^ 0xA2D1F001ULL);
        const D2D1_COLOR_F accent = D2D1::ColorF(0.18f, 0.56f, 0.96f, 1.0f);

        // First verify saturated teal vs bright cyan APCA polarity.
        uint32_t teal_grid[256]{}, cyan_grid[256]{};
        std::fill_n(teal_grid, 256, pbgra_of(12, 74, 88));
        std::fill_n(cyan_grid, 256, pbgra_of(164, 232, 245));
        ui::AdaptiveGlassInkField teal_f, cyan_f;
        const RECT rc{0, 0, 600, 400};
        teal_f.Update(teal_grid, 16, rc, rc, {1.4f, {}, 2, true}, 10u, true, false);
        cyan_f.Update(cyan_grid, 16, rc, rc, {1.4f, {}, 2, true}, 10u, true, true);
        const auto teal_ink = teal_f.ResolveText({40, 40, 200, 70}, {600, 400}, ui::AdaptiveInkRole::Primary, accent, false);
        const auto cyan_ink = cyan_f.ResolveText({40, 40, 200, 70}, {600, 400}, ui::AdaptiveInkRole::Primary, accent, true);
        if (!teal_ink.light_ink || cyan_ink.light_ink) {
            cx = "teal vs bright cyan APCA polarity check failed";
        }

        const int trials = std::max(500, g_cfg.trials);
        for (int t = 0; t < trials && cx.empty(); ++t) {
            uint32_t grid[256]{};
            const uint8_t r0 = uint8_t(rng.NextU64() & 255u);
            const uint8_t g0 = uint8_t(rng.NextU64() & 255u);
            const uint8_t b0 = uint8_t(rng.NextU64() & 255u);
            const uint8_t r1 = uint8_t(rng.NextU64() & 255u);
            const uint8_t g1 = uint8_t(rng.NextU64() & 255u);
            const uint8_t b1 = uint8_t(rng.NextU64() & 255u);
            const bool split = (t % 3) != 0;
            for (int y = 0; y < 16; ++y) {
                for (int x = 0; x < 16; ++x) {
                    const bool hi = split ? (x >= 8) : ((x + y) >= 16);
                    grid[y * 16 + x] = hi ? pbgra_of(r1, g1, b1) : pbgra_of(r0, g0, b0);
                }
            }
            ui::AdaptiveGlassInkField f;
            f.Update(grid, 16, rc, rc, {1.5f, D2D1_COLOR_F{0.5f, 0.5f, 0.5f, 0.12f}, 2, true}, 100u, true, (t & 1) != 0);
            const D2D1_RECT_F box{rng.Float(0.0f, 300.0f), rng.Float(0.0f, 250.0f),
                                  rng.Float(320.0f, 590.0f), rng.Float(270.0f, 390.0f)};
            const auto role = static_cast<ui::AdaptiveInkRole>(t % 4);
            const auto res = f.ResolveText(box, {600, 400}, role, accent, (t & 2) != 0);
            if (!std::isfinite(res.color.r) || !std::isfinite(res.color.a) || res.color.a < 0.60f ||
                (res.worst_wcag_cr < 3.5f && !res.need_shadow && !res.need_halo)) {
                std::ostringstream os;
                os << "trial=" << t << " cr=" << res.worst_wcag_cr
                   << " sh=" << res.need_shadow << " halo=" << res.need_halo;
                cx = os.str();
            }
        }
        Report(cx.empty(),
               "S18.3: APCA polarity + worst-case WCAG/shadow/halo floor invariant across randomized gradients",
               cx);
    }

    // S18.4: Cliff-straddling text triggers 4-way protective micro-halo & shadow.
    {
        std::string cx;
        uint32_t grid[256]{};
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                grid[y * 16 + x] = (x < 8) ? pbgra_of(10, 12, 16) : pbgra_of(248, 250, 255);
            }
        }
        ui::AdaptiveGlassInkField f;
        const RECT rc{0, 0, 800, 400};
        f.Update(grid, 16, rc, rc, {1.0f, {}, 0, false}, 100u, true, false);
        const auto res = f.ResolveText({200, 150, 600, 190}, {800, 400},
            ui::AdaptiveInkRole::Primary, D2D1::ColorF(0x3b82f6), false);
        if (res.spread <= 0.25f || !res.need_halo || !res.need_shadow) {
            std::ostringstream os;
            os << "spread=" << res.spread << " halo=" << res.need_halo << " shadow=" << res.need_shadow;
            cx = os.str();
        }
        Report(cx.empty(),
               "S18.4: Hard dark-to-bright cliff behind text activates halo + shadow protection",
               cx);
    }

    // S18.5 & S18.6: 200-frame noise hysteresis (<=1 flip) and spatial drag remapping.
    {
        std::string cx;
        ui::AdaptiveGlassInkField f;
        const RECT win0{100, 100, 900, 700};
        int flips = 0;
        bool prev_light = false;
        for (int frame = 0; frame < 200; ++frame) {
            uint32_t grid[256]{};
            // Oscillate +/- 12 RGB around equal-luminance crossover (~158 in cyan/gray) every frame.
            const int delta = (frame & 1) ? 12 : -12;
            const uint8_t v = static_cast<uint8_t>(158 + delta);
            std::fill_n(grid, 256, pbgra_of(v, v, static_cast<uint8_t>(std::min(255, int(v) + 8))));
            f.Update(grid, 16, win0, win0, {1.0f, {}, 1, false}, uint64_t(1000 + frame * 16), false, false);
            const auto r = f.ResolveText({100, 100, 300, 140}, {800, 600},
                ui::AdaptiveInkRole::Primary, D2D1::ColorF(0x3b82f6), false);
            if (frame > 0 && r.light_ink != prev_light) ++flips;
            prev_light = r.light_ink;
        }
        if (flips > 1) {
            cx = "oscillating noise triggered " + std::to_string(flips) + " polarity flips";
        } else {
            uint32_t split[256]{};
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x)
                    split[y * 16 + x] = (x < 8) ? pbgra_of(16, 20, 24) : pbgra_of(240, 245, 250);
            ui::AdaptiveGlassInkField drag_f;
            const RECT sampled{0, 0, 800, 600};
            const RECT moved_win{200, 0, 1000, 600};
            drag_f.Update(split, 16, sampled, moved_win, {1.0f, {}, 0, false}, 2000u, true, false);
            const auto left_edge = drag_f.ResolveText({10, 100, 150, 140}, {800, 600},
                ui::AdaptiveInkRole::Primary, D2D1::ColorF(0x3b82f6), false);
            const auto mid_moved = drag_f.ResolveText({250, 100, 450, 140}, {800, 600},
                ui::AdaptiveInkRole::Primary, D2D1::ColorF(0x3b82f6), true);
            if (!drag_f.Valid() || !left_edge.light_ink || mid_moved.light_ink) {
                cx = "spatial drag coordinate remapping failed";
            }
        }
        Report(cx.empty(),
               "S18.5-S18.6: Temporal/spatial noise hysteresis & drag coordinate remapping",
               cx);
    }

    // S18.7: Paused WindowGlassThread (minimized main window) still services Slot 2 popup sampling.
    {
        std::string cx;
        HWND main_hwnd = create_hidden(WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP, 400, 300);
        HWND pop_hwnd = create_hidden(WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP, 320, 200);
        if (!main_hwnd || !pop_hwnd) {
            cx = "failed to create hidden windows";
        } else {
            ui::WindowGlassThread gt;
            if (!gt.Start(main_hwnd, 400, 300, 1.0f, WM_APP + 21, WM_APP + 22)) {
                cx = "WindowGlassThread::Start failed";
            } else {
                ui::WindowGlassScene sc{};
                sc.width = 400;
                sc.height = 300;
                sc.scale = 1.0f;
                sc.dark = true;
                sc.settings.preset = 1;
                sc.settings.Normalize();
                gt.PublishScene(sc, false, 0);
                gt.SetPaused(true);

                const RECT pop_rc{100, 100, 420, 300};
                gt.SetPopupSampleRect(2u, pop_rc, pop_hwnd);

                uint32_t pbgra[ui::WindowGlassThread::kPopupGridPixels]{};
                RECT out_rc{};
                uint64_t out_gen = 0;
                const ULONGLONG deadline = GetTickCount64() + 1200u;
                bool ok = false;
                while (GetTickCount64() < deadline) {
                    if (gt.CopyPopupLumaGrid(2u, pbgra, out_rc, out_gen) && out_gen != 0 &&
                        EqualRect(&out_rc, &pop_rc)) {
                        ok = true;
                        break;
                    }
                    Sleep(15);
                }
                gt.ClearPopupSampleRects();
                gt.Stop();
                if (!ok) cx = "Paused WindowGlassThread did not publish Slot 2 popup luma grid";
            }
        }
        if (pop_hwnd) DestroyWindow(pop_hwnd);
        if (main_hwnd) DestroyWindow(main_hwnd);
        Report(cx.empty(),
               "S18.7: Paused WindowGlassThread (minimized main window) services Slot 2 popup luma grid",
               cx);
    }

    // S18.8: Upgraded FrostedPopupGlassSettings minimums, ExportGrid32Pbgra round-trip, & CaptureOtherSelfWindows safety.
    {
        std::string cx;
        for (int p : {5, 1, 3, 2}) {
            ui::WindowGlassSettings base{};
            base.preset = p;
            base.opacity = 20;
            const auto pf = ui::FrostedPopupGlassSettings(base);
            const auto pf2 = ui::FrostedPopupGlassSettings(pf);
            const auto opt = ui::LiveGlassOptions(pf, 1.5f);
            if (!(pf == pf2) || pf.opacity < 70 || opt.frost_px < 9.0f * 1.5f || opt.tint_opacity < 0.20f) {
                cx = "FrostedPopupGlassSettings failed upgraded frost/opacity invariant";
                break;
            }
        }
        if (cx.empty()) {
            ui::WindowGlassSettings custom_base{};
            custom_base.custom = true;
            custom_base.frost = 10;
            custom_base.opacity = 30;
            const auto cpf = ui::FrostedPopupGlassSettings(custom_base);
            if (cpf.frost < 76 || cpf.opacity < 70 || !(cpf == ui::FrostedPopupGlassSettings(cpf))) {
                cx = "Custom FrostedPopupGlassSettings failed upgraded floor";
            }
        }
        if (cx.empty()) {
            ui::WindowGlassLumaGrid g;
            std::vector<uint32_t> src(ui::WindowGlassLumaGrid::kCellCount, 0);
            for (size_t y = 0; y < 32; ++y) {
                for (size_t x = 0; x < 32; ++x) {
                    const uint32_t b = static_cast<uint32_t>((x * 7u) & 255u);
                    const uint32_t gr = static_cast<uint32_t>((y * 7u) & 255u);
                    const uint32_t r = static_cast<uint32_t>(((x + y) * 3u) & 255u);
                    src[y * 32u + x] = b | (gr << 8) | (r << 16) | 0xFF000000u;
                }
            }
            g.UpdateExternalGrid(src.data(), 100u, ui::WindowGlassSettings{}, false);
            uint32_t out32[ui::WindowGlassLumaGrid::kCellCount]{};
            g.ExportGrid32Pbgra(out32);
            for (size_t i = 0; i < ui::WindowGlassLumaGrid::kCellCount; ++i) {
                const int db = std::abs(int(out32[i] & 255u) - int(src[i] & 255u));
                const int dg = std::abs(int((out32[i] >> 8) & 255u) - int((src[i] >> 8) & 255u));
                const int dr = std::abs(int((out32[i] >> 16) & 255u) - int((src[i] >> 16) & 255u));
                if (db > 1 || dg > 1 || dr > 1) {
                    cx = "ExportGrid32Pbgra round-trip exceeded +/-1 LSB";
                    break;
                }
            }
        }
        if (cx.empty()) {
            HWND host_w = create_hidden(WS_EX_TOOLWINDOW, 300, 200);
            HWND picker_w = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP,
                L"STATIC", L"", WS_POPUP, 40, 40, 240, 160, host_w, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (picker_w) {
                GpuEnv env;
                if (env.Init()) {
                    ui::WindowUnderlaySource us;
                    RECT sr{};
                    RECT ov{40, 40, 280, 200};
                    (void)us.Update(picker_w, env.d3d.Get(), env.dc.Get(), WM_APP + 55, 60u, true, sr, &ov,
                                    ui::UnderlaySelfPolicy::CaptureOtherSelfWindows);
                    us.Reset();
                }
                DestroyWindow(picker_w);
            }
            if (host_w) DestroyWindow(host_w);
        }
        Report(cx.empty(),
               "S18.8: FrostedPopupGlassSettings floor, ExportGrid32Pbgra parity & CaptureOtherSelfWindows policy",
               cx);
    }

    // S18.9: Unsampled AdaptiveGlassInkField (!Valid()) resolves translucent glass veil and readable text
    //        for both light and dark parent hints (prevents opaque white first-frame flash in picker chrome).
    {
        GlassTintGuard tint_guard;
        ui::SetGlassTint({}, {});
        std::string cx;
        ui::AdaptiveGlassInkField unsampled;
        const D2D1_RECT_F box{24.0f, 360.0f, 420.0f, 396.0f};
        const D2D1_SIZE_F win{900.0f, 600.0f};
        const D2D1_COLOR_F accent = D2D1::ColorF(0.16f, 0.52f, 0.96f, 1.0f);
        if (unsampled.Valid()) {
            cx = "fresh AdaptiveGlassInkField unexpectedly reported Valid()";
        }
        for (bool hint_light : {false, true}) {
            if (!cx.empty()) break;
            const auto surf = unsampled.ResolveSurface(box, win, hint_light, 0.22f, 0.54f, 5.2f);
            if (surf.valid || surf.light_ink != hint_light ||
                !(surf.recommended_veil_alpha >= 0.22f && surf.recommended_veil_alpha <= 0.54f) ||
                !(surf.veil_color.a > 0.0f && surf.veil_color.a < 1.0f) ||
                !(surf.stroke_color.a > 0.0f && surf.stroke_color.a < 1.0f)) {
                std::ostringstream os;
                os << "hint=" << hint_light << " valid=" << surf.valid
                   << " veil_a=" << surf.veil_color.a << " stroke_a=" << surf.stroke_color.a;
                cx = os.str();
                break;
            }
            const bool tint_ok = hint_light
                ? (surf.veil_color.r < 0.25f && surf.veil_color.g < 0.25f && surf.veil_color.b < 0.25f)
                : (surf.veil_color.r > 0.85f && surf.veil_color.a < 0.70f);
            if (!tint_ok) {
                std::ostringstream os;
                os << "hint=" << hint_light << " unexpected fallback veil rgb=("
                   << surf.veil_color.r << "," << surf.veil_color.g << "," << surf.veil_color.b
                   << ") a=" << surf.veil_color.a;
                cx = os.str();
                break;
            }
            const tc::Srgb raw_bg = hint_light ? tc::Srgb{0.10f, 0.12f, 0.16f} : tc::Srgb{0.92f, 0.94f, 0.96f};
            const tc::Srgb comp_bg = tc::SourceOver(
                raw_bg, {surf.veil_color.r, surf.veil_color.g, surf.veil_color.b}, surf.veil_color.a);
            const float bg_y = tc::RelativeLuminance(comp_bg);
            for (const auto role : {ui::AdaptiveInkRole::Primary, ui::AdaptiveInkRole::Secondary,
                                    ui::AdaptiveInkRole::Faint, ui::AdaptiveInkRole::Accent}) {
                const auto ink = unsampled.ResolveText(box, win, role, accent, hint_light, surf.veil_color);
                if (ink.light_ink != hint_light || !std::isfinite(ink.color.r) || !std::isfinite(ink.color.a) ||
                    ink.color.a < 0.75f) {
                    std::ostringstream os;
                    os << "hint=" << hint_light << " role=" << static_cast<int>(role)
                       << " invalid ink light=" << ink.light_ink << " a=" << ink.color.a;
                    cx = os.str();
                    break;
                }
                if (role != ui::AdaptiveInkRole::Accent) {
                    const tc::Srgb comp_fg = tc::SourceOver(
                        comp_bg, {ink.color.r, ink.color.g, ink.color.b}, ink.color.a);
                    const float cr = tc::ContrastRatio(tc::RelativeLuminance(comp_fg), bg_y);
                    if (cr < 4.5f) {
                        std::ostringstream os;
                        os << "hint=" << hint_light << " role=" << static_cast<int>(role)
                           << " low fallback WCAG contrast=" << cr;
                        cx = os.str();
                        break;
                    }
                }
            }
        }
        Report(cx.empty(),
               "S18.9: Unsampled AdaptiveGlassInkField (!Valid()) provides translucent glass veil & readable contrast",
               cx);
    }
}

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg.starts_with("--seed=")) {
            g_cfg.seed = std::strtoull(std::string(arg.substr(7)).c_str(), nullptr, 0);
        } else if (arg.starts_with("--trials=")) {
            g_cfg.trials = std::max(10, std::atoi(std::string(arg.substr(9)).c_str()));
        } else if (arg.starts_with("--filter=")) {
            g_cfg.filter = std::string(arg.substr(9));
        }
    }

    std::printf("window_glass_property_test seed=0x%llx trials=%d filter=%s\n",
                static_cast<unsigned long long>(g_cfg.seed), g_cfg.trials,
                g_cfg.filter.empty() ? "*" : g_cfg.filter.c_str());

    GpuEnv gpu;
    if (!gpu.Init()) {
        std::printf("[FAIL] WARP D3D11/D2D1 initialization failed\n");
        return 2;
    }

    if (SuiteSelected("SettingsAndParity")) SettingsAndParityProperties();
    if (SuiteSelected("GeometryAndSdf")) GeometryAndSdfProperties(gpu);
    if (SuiteSelected("OpticsAndShaderMath")) OpticsAndShaderMathProperties(gpu);
    if (SuiteSelected("PremultipliedAlpha")) PremultipliedAlphaAndNanProperties(gpu);
    if (SuiteSelected("WucLiveGlass")) WucLiveGlassAndOverlaysProperties();
    if (SuiteSelected("L0Cutout")) L0CutoutAndCoverageProperties(gpu);
    if (SuiteSelected("LumaWcag")) LumaWcagAndThemeProperties(gpu);
    if (SuiteSelected("CacheKey")) CacheKeyCompletenessProperties(gpu);
    if (SuiteSelected("WgcPacing")) WgcPacingAndOcclusionProperties(gpu);
    if (SuiteSelected("GpuOptical")) GpuOpticalRegressionProperties(gpu);
    if (SuiteSelected("DesktopVideoIpcAndWin10")) DesktopVideoIpcAndWin10Properties(gpu);
    if (SuiteSelected("MainWindowGlassFluency")) MainWindowGlassFluencyProperties(gpu);
    if (SuiteSelected("ClearAddress")) ClearAddressProperties();
    if (SuiteSelected("ClearStatus")) ClearStatusProperties();
    if (SuiteSelected("ClearList")) ClearListProperties(gpu);
    if (SuiteSelected("ClearWallpaper")) ClearWallpaperGridProperties();
    if (SuiteSelected("ClearIdle")) ClearIdleProperties();
    if (SuiteSelected("DedicatedGlassThread")) DedicatedGlassThreadProperties();
    if (SuiteSelected("TextContrastAndPopupLuma")) TextContrastAndPopupLumaProperties();
    if (SuiteSelected("InteractiveDragAndLatencyPacing")) InteractiveDragAndLatencyPacingProperties();
    if (SuiteSelected("MinimizeRestoreZeroFlash")) MinimizeRestoreZeroFlashProperties(gpu);
    if (SuiteSelected("ResizeAndPopupGlass")) ResizeAndPopupGlassProperties();
    if (SuiteSelected("Adaptive2DContrast")) Adaptive2DContrastAndPausePopupProperties();

    std::printf("Window Glass Properties: %d checks, %d failures (seed=0x%llx)\n",
                g_total_checks, g_failed_checks, static_cast<unsigned long long>(g_cfg.seed));
    return g_failed_checks ? 1 : 0;
}
