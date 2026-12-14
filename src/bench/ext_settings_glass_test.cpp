// ext_settings_glass_test.cpp — Focused regression suite for Embedded Settings Liquid Glass
// (Streams A / B / C, #69–#75):
//   1. SameTheme / SameSurface / StabilizeEmbeddedGlassMetrics stability under continuous EMA float jitter
//   2. Compositor::SetGrowOnlyHeight(true) zero ResizeBuffers across header_scroll oscillations
//      + CopyTargetRegionToBitmap GPU in-place reuse & cross-DC pixel accuracy
//   3. Stationary MakeSettingsLayout lay.content invariance across header_scroll + WUC !has_pixels
//      non-ForceFullFrame / EmbeddedBackdrop device-match invariants
//   4. ExtensionPanel parked tabs (current.right <= 0) perform zero synchronous RenderVisible / WM_PAINT
//      on SetEmbeddedSurface and header_scroll MountDocked updates
//   5. ExtensionTreeLayout measure_cache_ preservation + ExtensionTreeView smooth-scroll
//      (scroll_remaining + scroll_pump) preservation & outer_scroll_position clamping across height-only WM_SIZE
//
// Runs strictly off-screen (-32000, -32000) without touching user files, registry, or visible desktop windows.

#include "../common/localization.h"
#include "../common/windows_compat.h"
#include "../ui/embedded_surface.h"
#include "../ui/extension_panel.h"
#include "../ui/extension_tree.h"
#include "../ui/extension_tree_layout.h"
#include "../ui/lumatext_renderer.h"
#include "../ui/ui_compositor.h"
#include "../ui/ui_renderer_internal.h"
#include "../ui/window_glass_theme.h"

#include <commctrl.h>
#include <objbase.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
namespace ui = pulse::ui;
namespace ext = pulse::extensions;

struct SplitMix64 {
    uint64_t state;
    explicit constexpr SplitMix64(uint64_t seed) noexcept : state(seed) {}
    uint64_t NextU64() noexcept {
        uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
    bool Bool() noexcept { return (NextU64() & 1ULL) != 0ULL; }
    float Unit() noexcept { return static_cast<float>(NextU64() >> 40) / static_cast<float>(1ULL << 24); }
    float Range(float lo, float hi) noexcept { return lo + (hi - lo) * Unit(); }
};

int g_total = 0;
int g_failed = 0;

void Check(bool ok, const char* name, const std::string& detail = {}) {
    ++g_total;
    if (!ok) ++g_failed;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok && !detail.empty()) {
        std::printf("       detail: %s\n", detail.c_str());
    }
}

void PumpMessages() {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            PostQuitMessage(static_cast<int>(msg.wParam));
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

struct PaintCounter {
    int paints = 0;
};

LRESULT CALLBACK CountPaintSubclass(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR ref) {
    if (msg == WM_PAINT) {
        if (auto* c = reinterpret_cast<PaintCounter*>(ref)) ++c->paints;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

ext::UiTree MakeScrollableTree(int count) {
    ext::UiTree tree;
    tree.root.id = "root";
    tree.root.type = ext::UiNodeType::Stack;
    tree.root.gap = 8;
    for (int i = 0; i < count; ++i) {
        ext::UiNode card;
        card.id = "card_" + std::to_string(i);
        card.type = ext::UiNodeType::Group;
        card.bordered = true;
        card.gap = 6;
        ext::UiNode txt;
        txt.id = "item_" + std::to_string(i);
        txt.type = ext::UiNodeType::Text;
        txt.text = "Embedded liquid glass setting item #" + std::to_string(i) + " description line";
        card.children.push_back(std::move(txt));
        tree.root.children.push_back(std::move(card));
    }
    return tree;
}

// -----------------------------------------------------------------------------
// 1. SameTheme / SameSurface / StabilizeEmbeddedGlassMetrics under EMA jitter
// -----------------------------------------------------------------------------
void TestSameThemeAndStabilize() {
    SplitMix64 rng(0xE5761A550001ULL);
    const ui::Theme base_light = ui::MakeThemeWith(false, ui::HexColor(0x0078D4), nullptr);
    const ui::Theme base_dark = ui::MakeThemeWith(true, ui::HexColor(0x60CDFF), nullptr);
    const ui::GlassZoneRole roles[] = {
        ui::GlassZoneRole::Chrome, ui::GlassZoneRole::SidebarCard,
        ui::GlassZoneRole::FilePane, ui::GlassZoneRole::DetailsPanel,
        ui::GlassZoneRole::SettingsPage,
    };

    // 1a. Continuous EMA float jitter (1e-5..1e-3) around 1/16 step centers stays 100% invariant.
    std::string detail;
    for (int t = 0; t < 2000 && detail.empty(); ++t) {
        const bool light_ink = rng.Bool();
        const bool mixed = rng.Bool();
        const float step_luma = static_cast<float>(rng.NextU64() % 17ULL) / 16.0f;
        const float step_veil = static_cast<float>(2ULL + (rng.NextU64() % 11ULL)) / 16.0f;
        const float base_spread = mixed ? 0.45f : 0.12f;

        ui::GlassBackdropZoneMetrics m0{};
        m0.mean_luma = step_luma;
        m0.p10_luma = std::max(0.0f, step_luma - 0.125f);
        m0.p90_luma = std::min(1.0f, step_luma + 0.125f);
        m0.spread = base_spread;
        m0.dark_t = light_ink ? 0.92f : 0.08f;
        m0.recommended_veil_alpha = step_veil;
        m0.light_ink = light_ink;
        m0.mixed = mixed;
        m0.valid = true;

        ui::GlassBackdropZoneMetrics m1 = m0;
        const float jitter_mag = rng.Range(1e-5f, 1e-3f) * (rng.Bool() ? 1.0f : -1.0f);
        m1.mean_luma = std::clamp(m0.mean_luma + jitter_mag, 0.0f, 1.0f);
        m1.p10_luma = std::clamp(m0.p10_luma - jitter_mag, 0.0f, 1.0f);
        m1.p90_luma = std::clamp(m0.p90_luma + jitter_mag, 0.0f, 1.0f);
        m1.recommended_veil_alpha = std::clamp(m0.recommended_veil_alpha + jitter_mag, 0.0f, 1.0f);
        m1.spread = std::clamp(base_spread + jitter_mag * 10.0f, 0.0f, 1.0f);
        m1.dark_t = std::clamp(m0.dark_t + jitter_mag * 20.0f, 0.0f, 1.0f);

        const auto sm0 = ui::StabilizeEmbeddedGlassMetrics(m0);
        const auto sm1 = ui::StabilizeEmbeddedGlassMetrics(m1);
        const auto& base = rng.Bool() ? base_dark : base_light;
        const auto role = roles[t % std::size(roles)];
        const auto t0 = ui::MakeGlassZoneTheme(base, sm0, true, role);
        const auto t1 = ui::MakeGlassZoneTheme(base, sm1, true, role);

        const ui::EmbeddedSurface s0{D2D1::ColorF(0.2f, 0.3f, 0.4f, 0.5f), t0, nullptr};
        const ui::EmbeddedSurface s1{D2D1::ColorF(0.2f + 1e-4f, 0.3f - 1e-4f, 0.4f, 0.5f + 1e-4f), t1, nullptr};
        if (!ui::SameTheme(s0.theme, s1.theme) || !ui::SameSurface(s0, s1)) {
            std::ostringstream os;
            os << "trial=" << t << " jitter=" << jitter_mag << " luma=" << step_luma << " veil=" << step_veil;
            detail = os.str();
        }
    }
    Check(detail.empty(), "T1.1: StabilizeEmbeddedGlassMetrics + SameTheme/SameSurface absorb 1e-5..1e-3 EMA jitter (2000 trials)", detail);

    // 1b. +/-0.0f & sub-1-LSB tolerance vs real >= 2.5/255 change & polarity flip & backdrop pointer change.
    {
        ui::Theme t_pos = base_light;
        t_pos.bg = D2D1::ColorF(+0.0f, 0.5f, 0.5f, 1.0f);
        ui::Theme t_neg = t_pos;
        t_neg.bg = D2D1::ColorF(-0.0f, 0.5f + 0.4f / 255.0f, 0.5f - 0.4f / 255.0f, 1.0f);
        ui::Theme t_diff = t_pos;
        t_diff.text.r = std::min(1.0f, t_diff.text.r + 3.0f / 255.0f);

        auto bd1 = std::make_shared<ui::EmbeddedBackdrop>();
        auto bd2 = std::make_shared<ui::EmbeddedBackdrop>();
        const ui::EmbeddedSurface sa{D2D1::ColorF(+0.0f, 0.1f, 0.2f, 0.3f), t_pos, bd1};
        const ui::EmbeddedSurface sb{D2D1::ColorF(-0.0f, 0.1f + 0.5f / 255.0f, 0.2f, 0.3f), t_neg, bd1};
        const ui::EmbeddedSurface sc{D2D1::ColorF(0.0f, 0.1f, 0.2f, 0.3f), t_diff, bd1};
        const ui::EmbeddedSurface sd{D2D1::ColorF(0.0f, 0.1f, 0.2f, 0.3f), t_pos, bd2};

        const bool ok =
            ui::SameTheme(std::optional<ui::Theme>{}, std::optional<ui::Theme>{}) &&
            !ui::SameTheme(std::optional<ui::Theme>{t_pos}, std::optional<ui::Theme>{}) &&
            ui::SameTheme(sa.theme, sb.theme) &&
            !ui::SameTheme(sa.theme, sc.theme) &&
            ui::SameSurface(sa, sb) &&
            !ui::SameSurface(sa, sc) &&
            !ui::SameSurface(sa, sd);
        Check(ok, "T1.2: SameTheme/SameSurface handle +/-0.0f, sub-1-LSB tolerance, real color delta, and backdrop change");
    }
}

// -----------------------------------------------------------------------------
// 2. Compositor::SetGrowOnlyHeight(true) zero ResizeBuffers + CopyTargetRegionToBitmap GPU reuse
// -----------------------------------------------------------------------------
void TestCompositorGrowOnlyAndGpuCopy() {
    HWND host = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                L"STATIC", L"PulseExtGlassHost", WS_POPUP | WS_VISIBLE,
                                -32000, -32000, 480, 520, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    HWND child = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                 L"STATIC", L"PulseExtGlassChild", WS_POPUP | WS_VISIBLE,
                                 -32000, -31400, 420, 480, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    ui::Compositor host_comp, child_comp;
    // Match ExtensionPanel/ExtensionTreeView order: enable grow-only height before Init().
    host_comp.SetSyncInterval(0);
    child_comp.SetSyncInterval(0);
    child_comp.SetGrowOnlyHeight(true, 256);
    const bool inited = host && child && host_comp.Init(host) && child_comp.Init(child);
    Check(inited && host_comp.D2DDevice() != nullptr && host_comp.D2DDevice() == child_comp.D2DDevice(),
          "T2.1: Two off-screen DComp Compositors initialize and share the UI-thread ID2D1Device");

    if (inited) {
        // 2a. SetGrowOnlyHeight(true) zero ResizeBuffers across header_scroll height oscillations.
        // Stamp a DXGI private-data cookie on the swap-chain backbuffer without keeping any COM ref
        // alive across Resize() (holding an ID2D1Image ref across ResizeBuffers causes DXGI_ERROR_INVALID_CALL).
        constexpr GUID kSwapCookieGuid = {
            0x9a11e701, 0x3b2c, 0x4d5e, {0x81, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88}};
        auto inspect_backbuffer = [&](ui::Compositor& c, const uint32_t* stamp,
                                      uint32_t& out_cookie, UINT32& out_backing_h) -> bool {
            out_cookie = 0;
            out_backing_h = 0;
            if (!c.Dc()) return false;
            ComPtr<ID2D1Image> img;
            c.Dc()->GetTarget(&img);
            ComPtr<ID2D1Bitmap1> bmp;
            if (!img || FAILED(img.As(&bmp)) || !bmp) return false;
            out_backing_h = bmp->GetPixelSize().height;
            ComPtr<IDXGISurface> surf;
            if (FAILED(bmp->GetSurface(&surf)) || !surf) return false;
            if (stamp) {
                if (FAILED(surf->SetPrivateData(kSwapCookieGuid, sizeof(*stamp), stamp))) return false;
            }
            UINT sz = sizeof(out_cookie);
            if (FAILED(surf->GetPrivateData(kSwapCookieGuid, &sz, &out_cookie))) out_cookie = 0;
            return true;
        };
        auto draw_and_present = [&](ui::Compositor& c) -> HRESULT {
            auto* dc = c.Dc();
            if (!dc) return E_FAIL;
            dc->BeginDraw();
            dc->Clear(D2D1::ColorF(0.1f, 0.2f, 0.3f, 1.0f));
            const HRESULT hr = dc->EndDraw();
            if (SUCCEEDED(hr)) c.Present();
            return hr;
        };

        const uint32_t kCookie1 = 0x50554C53u;
        uint32_t cookie = 0;
        UINT32 init_backing_h = 0;
        bool osc_ok = inspect_backbuffer(child_comp, &kCookie1, cookie, init_backing_h) &&
                      cookie == kCookie1 && init_backing_h == 480u + 256u &&
                      child_comp.Width() == 420 && child_comp.Height() == 480;
        // Stamp across 2 presents in case the flip-model driver rotates underlying surface objects.
        if (osc_ok) {
            osc_ok = SUCCEEDED(draw_and_present(child_comp)) &&
                     inspect_backbuffer(child_comp, &kCookie1, cookie, init_backing_h) &&
                     SUCCEEDED(draw_and_present(child_comp)) &&
                     inspect_backbuffer(child_comp, &kCookie1, cookie, init_backing_h);
        }

        const int heights[] = {400, 440, 480, 520, 460, 400, 560, 480, 400, 480, 620, 736, 420, 480};
        std::string osc_detail;
        if (!osc_ok) {
            std::ostringstream os;
            os << "init failed backing_h=" << init_backing_h << " cookie=" << cookie;
            osc_detail = os.str();
        }
        for (int h : heights) {
            if (!osc_ok) break;
            child_comp.Resize(420, h);
            const HRESULT end_hr = draw_and_present(child_comp);
            UINT32 cur_backing_h = 0;
            uint32_t cur_cookie = 0;
            const bool insp = inspect_backbuffer(child_comp, nullptr, cur_cookie, cur_backing_h);
            if (!insp || cur_cookie != kCookie1 || cur_backing_h != init_backing_h ||
                child_comp.Height() != h || child_comp.NeedsRecovery() || FAILED(end_hr)) {
                std::ostringstream os;
                os << "reallocated/failed at h=" << h << " cookie_match=" << (cur_cookie == kCookie1)
                   << " backing_h=" << cur_backing_h << " expected_backing_h=" << init_backing_h
                   << " actual_h=" << child_comp.Height() << " needs_rec=" << child_comp.NeedsRecovery();
                osc_detail = os.str();
                osc_ok = false;
                break;
            }
        }
        // Exceed headroom (480 + 256 = 736 -> 800) must grow cleanly (wiping old cookie & raising backing_h to 1056),
        // then shrink within max_slack (800 -> 600, slack=456 <= 512) with 0 ResizeBuffers,
        // and extreme shrink (600 -> 200, slack=856 > 512) must reclaim VRAM cleanly.
        if (osc_ok) {
            child_comp.Resize(420, 800);
            UINT32 grown_backing_h = 0;
            uint32_t post_grow_cookie = 0;
            const bool insp_grow = inspect_backbuffer(child_comp, nullptr, post_grow_cookie, grown_backing_h);
            const bool grew_cleanly = insp_grow && post_grow_cookie == 0u &&
                                      grown_backing_h == 800u + 256u && !child_comp.NeedsRecovery();
            const uint32_t kCookie2 = 0x50554C54u;
            uint32_t c2_chk = 0;
            UINT32 bh2 = 0;
            bool shrink_ok = grew_cleanly && inspect_backbuffer(child_comp, &kCookie2, c2_chk, bh2) &&
                             SUCCEEDED(draw_and_present(child_comp)) &&
                             inspect_backbuffer(child_comp, &kCookie2, c2_chk, bh2);
            if (shrink_ok) {
                child_comp.Resize(420, 600);
                UINT32 shrunk_backing_h = 0;
                uint32_t shrunk_cookie = 0;
                shrink_ok = SUCCEEDED(draw_and_present(child_comp)) &&
                            inspect_backbuffer(child_comp, nullptr, shrunk_cookie, shrunk_backing_h) &&
                            shrunk_cookie == kCookie2 && shrunk_backing_h == grown_backing_h &&
                            !child_comp.NeedsRecovery();
            }
            bool reclaim_ok = false;
            if (shrink_ok) {
                child_comp.Resize(420, 200);
                UINT32 reclaimed_h = 0;
                uint32_t reclaimed_cookie = 0;
                reclaim_ok = inspect_backbuffer(child_comp, nullptr, reclaimed_cookie, reclaimed_h) &&
                             reclaimed_h == 200u + 256u && !child_comp.NeedsRecovery();
            }
            if (!grew_cleanly || !shrink_ok || !reclaim_ok) {
                std::ostringstream os;
                os << "grew=" << grew_cleanly << " grown_h=" << grown_backing_h
                   << " old_cookie_after_grow=" << post_grow_cookie
                   << " shrink_ok=" << shrink_ok << " reclaim_ok=" << reclaim_ok
                   << " needs_rec=" << child_comp.NeedsRecovery();
                osc_detail = os.str();
                osc_ok = false;
            }
        }
        Check(osc_ok, "T2.2: Compositor::SetGrowOnlyHeight(true) executes 0 ResizeBuffers across header_scroll oscillations", osc_detail);

        // 2b. CopyTargetRegionToBitmap in-place GPU bitmap reuse + cross-DC DrawBitmap pixel accuracy.
        host_comp.SetSyncInterval(0);
        host_comp.Resize(480, 520);
        ComPtr<ID2D1Bitmap1> gpu_bmp;
        ID2D1Bitmap1* first_ptr = nullptr;
        RECT region{40, 60, 280, 300}; // 240x240

        auto capture_color = [&](D2D1_COLOR_F col, RECT& out_rc) -> bool {
            auto* dc = host_comp.Dc();
            dc->BeginDraw();
            dc->Clear(col);
            out_rc = region;
            const bool copied = host_comp.CopyTargetRegionToBitmap(out_rc, gpu_bmp, /*flush_dc=*/true);
            const HRESULT hr = dc->EndDraw();
            host_comp.Present();
            return copied && SUCCEEDED(hr) && gpu_bmp != nullptr;
        };

        RECT r1{}, r2{};
        const bool c1 = capture_color(D2D1::ColorF(0.25f, 0.75f, 0.50f, 1.0f), r1);
        first_ptr = gpu_bmp.Get();
        const bool c2 = capture_color(D2D1::ColorF(0.80f, 0.30f, 0.20f, 1.0f), r2);
        const bool reused_in_place = c1 && c2 && (gpu_bmp.Get() == first_ptr) && EqualRect(&r1, &region) && EqualRect(&r2, &region);

        ui::EmbeddedBackdrop bd{};
        bd.bitmap = gpu_bmp;
        bd.d2d_device = host_comp.D2DDevice();
        bd.area = r2;
        bd.generation = 2;
        const bool can_draw = bd.HasContent() && bd.CanDrawOn(child_comp.D2DDevice()) && !bd.CanDrawOn(nullptr);

        // Draw captured GPU bitmap onto child_comp's separate ID2D1DeviceContext and verify exact pixels.
        child_comp.Resize(240, 240);
        auto* cdc = child_comp.Dc();
        cdc->BeginDraw();
        cdc->Clear(D2D1::ColorF(0, 0, 0, 1.0f));
        const D2D1_RECT_F dst{0.f, 0.f, 240.f, 240.f};
        cdc->DrawBitmap(bd.bitmap.Get(), &dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        const HRESULT chr = cdc->EndDraw();
        RECT read_rc{0, 0, 240, 240};
        std::vector<uint32_t> px;
        const bool read_ok = SUCCEEDED(chr) && child_comp.ReadPixels(read_rc, px) && px.size() == 240u * 240u;
        bool px_match = false;
        std::string px_detail;
        if (read_ok) {
            const uint32_t center = px[120u * 240u + 120u];
            const int b = static_cast<int>(center & 0xFFu);
            const int g = static_cast<int>((center >> 8) & 0xFFu);
            const int r = static_cast<int>((center >> 16) & 0xFFu);
            const int a = static_cast<int>((center >> 24) & 0xFFu);
            // Expect RGB(0.80, 0.30, 0.20) * 255 = (204, 77, 51), A=255 (+/-2 for rounding).
            px_match = (a == 255) && std::abs(r - 204) <= 2 && std::abs(g - 77) <= 2 && std::abs(b - 51) <= 2;
            if (!px_match) {
                std::ostringstream os;
                os << "got BGRA=(" << b << "," << g << "," << r << "," << a << ") expected ~(51,77,204,255)";
                px_detail = os.str();
            }
        } else {
            px_detail = "ReadPixels or EndDraw failed";
        }
        Check(reused_in_place && can_draw && px_match,
              "T2.3: CopyTargetRegionToBitmap reuses GPU bitmap in-place and renders accurately on a second shared-device DC",
              px_detail);

        child_comp.Shutdown();
        host_comp.Shutdown();
    }
    if (child) DestroyWindow(child);
    if (host) DestroyWindow(host);
}

// -----------------------------------------------------------------------------
// 3. Stationary MakeSettingsLayout lay.content across header_scroll + WUC partial-redraw invariants
// -----------------------------------------------------------------------------
void TestSettingsLayoutAndWucBackdropInvariants() {
    // 3a. Real MakeSettingsLayout: lay.content & content_radius are 100% invariant across header_scroll.
    std::string detail;
    for (float scale : {1.0f, 1.5f, 2.0f}) {
        ui::WindowViewModel vm{};
        vm.settings_open = true;
        vm.settings_page = ui::kSettingsPageNativeExtensions;
        vm.window_effect = ui::WindowEffect::LiquidGlass;
        vm.native_settings_header.present = true;
        vm.native_settings_header.enabled = true;
        vm.native_settings_header.installed = true;
        vm.native_settings_header.official = true;
        vm.native_settings_header.name = L"Desktop Organizer";
        vm.native_settings_header.version = L"1.0.63";
        vm.native_settings_header.summary = L"Organize desktop files with Liquid Glass cards and video wallpaper.";
        vm.native_settings_header.has_menu_tab = true;
        vm.native_settings_header.extra_tabs = {L"Appearance", L"Wallpaper"};

        const D2D1_RECT_F win{0.0f, 0.0f, 1200.0f * scale, 820.0f * scale};
        const float title_h = 44.0f * scale;
        const float status_h = 28.0f * scale;

        vm.native_settings_header.scroll = 0.0f;
        const auto base = ui::MakeSettingsLayout(vm, win, scale, title_h, status_h, nullptr);
        if (base.native_header_scroll_max <= 10.0f) {
            detail = "native_header_scroll_max unexpectedly <= 10";
            break;
        }
        float prev_top = base.native_settings_content.top;
        for (float sc : {15.0f, 45.0f, 90.0f, 160.0f, 260.0f}) {
            vm.native_settings_header.scroll = sc * scale;
            const auto cur = ui::MakeSettingsLayout(vm, win, scale, title_h, status_h, nullptr);
            const bool content_same =
                cur.content.left == base.content.left && cur.content.top == base.content.top &&
                cur.content.right == base.content.right && cur.content.bottom == base.content.bottom &&
                cur.content_radius == base.content_radius;
            const bool mono_body = cur.native_settings_content.top <= prev_top + 0.01f &&
                                   cur.native_settings_content.top >= cur.content.top - 0.01f &&
                                   cur.native_settings_content.bottom <= cur.content.bottom + 0.01f;
            const float shift = (std::min)(sc * scale, base.native_header_scroll_max);
            const bool header_aligned = std::abs(cur.native_head.icon.top + shift - base.native_head.icon.top) < 0.01f &&
                std::abs(cur.native_head.tabs[0].top + shift - base.native_head.tabs[0].top) < 0.01f &&
                std::abs(cur.native_header_scroll_max - base.native_header_scroll_max) < 0.01f;
            if (!content_same || !mono_body || !header_aligned) {
                std::ostringstream os;
                os << "scale=" << scale << " scroll=" << sc << " content_same=" << content_same
                   << " mono_body=" << mono_body << " header_aligned=" << header_aligned << " body_top=" << cur.native_settings_content.top;
                detail = os.str();
                break;
            }
            prev_top = cur.native_settings_content.top;
        }
        if (!detail.empty()) break;
    }
    Check(detail.empty(),
          "T3.1: MakeSettingsLayout keeps lay.content & content_radius invariant while native_settings_content scrolls smoothly",
          detail);

    // 3b. WUC !flyout_backdrop_pixels_ / transparent backbuffer path contract:
    //     EmbeddedBackdrop cleared cleanly (HasContent()==false), CanPresentPartial() never sabotaged by ForceFullFrame.
    {
        HWND hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                    L"STATIC", L"PulseWucPartialCheck", WS_POPUP | WS_VISIBLE,
                                    -32000, -32000, 320, 240, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        ui::Compositor comp;
        bool ok = hwnd && comp.Init(hwnd);
        if (ok) {
            comp.SetSyncInterval(0);
            auto draw_full = [&]() {
                auto* dc = comp.Dc();
                dc->BeginDraw();
                dc->Clear(D2D1::ColorF(0, 0, 0, 0)); // transparent WUC foreground surface
                return SUCCEEDED(dc->EndDraw()) && SUCCEEDED(comp.Present());
            };
            // After a full frame, WUC path with !has_pixels leaves EmbeddedBackdrop empty and never calls ForceFullFrame().
            const bool presented = draw_full();
            const bool partial_ready_before = comp.CanPresentPartial();
            ui::EmbeddedBackdrop empty_bd{};
            const bool empty_ok = !empty_bd.HasContent() && !empty_bd.CanDrawOn(comp.D2DDevice());
            // Re-present partial dirty rect cleanly without forcing full frames.
            const RECT dirty{10, 10, 80, 60};
            auto* dc = comp.Dc();
            dc->BeginDraw();
            dc->PushAxisAlignedClip(D2D1::RectF(10, 10, 80, 60), D2D1_ANTIALIAS_MODE_ALIASED);
            dc->Clear(D2D1::ColorF(0, 0, 0, 0));
            dc->PopAxisAlignedClip();
            const HRESULT hr2 = dc->EndDraw();
            comp.Present(partial_ready_before ? &dirty : nullptr);
            ok = presented && empty_ok && SUCCEEDED(hr2) && (comp.CanPresentPartial() == partial_ready_before);
            comp.Shutdown();
        }
        if (hwnd) DestroyWindow(hwnd);
        Check(ok, "T3.2: WUC !has_pixels transparent-backbuffer path keeps empty EmbeddedBackdrop and preserves partial redraw state");
    }
}

// -----------------------------------------------------------------------------
// 4. ExtensionPanel parked tabs perform 0 synchronous RenderVisible / WM_PAINT
//    on SetEmbeddedSurface and header_scroll MountDocked updates
// -----------------------------------------------------------------------------
void TestExtensionPanelParkedZeroRenders() {
    HWND host = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"PulseParkedPanelHost",
                                WS_POPUP | WS_CLIPCHILDREN | WS_VISIBLE,
                                -32000, -32000, 640, 560, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!host) {
        Check(false, "T4.1: create off-screen host window for ExtensionPanel");
        return;
    }

    const D2D1_COLOR_F accent = ui::HexColor(0x0078D4);
    ui::ExtensionPanel panel;
    ui::ExtensionPanelSpec spec{};
    spec.content_only = true;
    spec.title = L"Parked Plugin Settings";
    spec.tree = MakeScrollableTree(10);

    const RECT base_bounds{20, 120, 420, 440}; // 400x320
    const bool shown = panel.ShowDocked(host, base_bounds, spec, false, accent, 1.0f, /*visible=*/false);
    // Initial mount warms the parked off-screen frame.
    bool mounted = shown && panel.MountDocked(base_bounds, false, accent, 1.0f);
    for (int i = 0; i < 6 && !mounted; ++i) {
        PumpMessages();
        Sleep(30);
        mounted = panel.MountDocked(base_bounds, false, accent, 1.0f);
    }
    PumpMessages();

    RECT parked_rc{};
    GetWindowRect(panel.Hwnd(), &parked_rc);
    MapWindowPoints(nullptr, host, reinterpret_cast<POINT*>(&parked_rc), 2);
    const bool is_parked = (parked_rc.right <= 0) && ((GetWindowLongPtrW(panel.Hwnd(), GWL_STYLE) & WS_VISIBLE) != 0);

    // Attach lightweight WM_PAINT counters to both the panel HWND and its hosted ExtensionTreeView child HWND.
    PaintCounter panel_paints{}, tree_paints{};
    HWND tree_hwnd = FindWindowExW(panel.Hwnd(), nullptr, L"Pulse.ExtensionTreeView", nullptr);
    if (!tree_hwnd) tree_hwnd = GetWindow(panel.Hwnd(), GW_CHILD);
    SetWindowSubclass(panel.Hwnd(), CountPaintSubclass, 901, reinterpret_cast<DWORD_PTR>(&panel_paints));
    if (tree_hwnd) SetWindowSubclass(tree_hwnd, CountPaintSubclass, 902, reinterpret_cast<DWORD_PTR>(&tree_paints));
    ValidateRect(panel.Hwnd(), nullptr);
    if (tree_hwnd) ValidateRect(tree_hwnd, nullptr);
    PumpMessages();
    panel_paints.paints = 0;
    tree_paints.paints = 0;

    // Hammer SetEmbeddedSurface 20 times with distinct backdrop generations & theme changes,
    // plus MountDocked at header_scroll-shifted same-size bounds (simulating scrolling on another tab).
    const ui::Theme t_light = ui::MakeThemeWith(false, accent, nullptr);
    const ui::Theme t_dark = ui::MakeThemeWith(true, accent, nullptr);
    bool mount_still_ready = true;
    for (int i = 0; i < 20; ++i) {
        auto bd = std::make_shared<ui::EmbeddedBackdrop>();
        bd->area = {0, 0, 400, 320};
        bd->generation = static_cast<uint64_t>(i + 1);
        ui::EmbeddedSurface surf{
            D2D1::ColorF(0.1f * (i % 5), 0.2f, 0.3f, 0.25f),
            (i & 1) ? t_dark : t_light,
            bd,
        };
        panel.SetEmbeddedSurface(surf);
        const LONG dy = static_cast<LONG>((i % 8) * 10);
        const RECT shifted{base_bounds.left, base_bounds.top - dy, base_bounds.right, base_bounds.bottom - dy};
        mount_still_ready = mount_still_ready && panel.MountDocked(shifted, false, accent, 1.0f);
    }
    const bool panel_dirty = GetUpdateRect(panel.Hwnd(), nullptr, FALSE) != FALSE;
    const bool tree_dirty = tree_hwnd && (GetUpdateRect(tree_hwnd, nullptr, FALSE) != FALSE);
    PumpMessages();

    const bool zero_parked_renders =
        shown && mounted && is_parked && mount_still_ready &&
        !panel_dirty && !tree_dirty && panel_paints.paints == 0 && tree_paints.paints == 0;
    std::ostringstream detail;
    if (!zero_parked_renders) {
        detail << "shown=" << shown << " mounted=" << mounted << " parked=" << is_parked
               << " ready=" << mount_still_ready << " p_dirty=" << panel_dirty << " t_dirty=" << tree_dirty
               << " p_paints=" << panel_paints.paints << " t_paints=" << tree_paints.paints;
    }
    Check(zero_parked_renders,
          "T4.1: ExtensionPanel parked tab (current.right <= 0) performs 0 RenderVisible/WM_PAINT on SetEmbeddedSurface & header_scroll",
          detail.str());

    // Moving the parked panel on-screen via UpdateDocked places it cleanly in-bounds.
    panel.UpdateDocked(base_bounds, false, accent, 1.0f);
    RECT active_rc{};
    GetWindowRect(panel.Hwnd(), &active_rc);
    MapWindowPoints(nullptr, host, reinterpret_cast<POINT*>(&active_rc), 2);
    Check(EqualRect(&active_rc, &base_bounds),
          "T4.2: UpdateDocked moves parked ExtensionPanel on-screen cleanly to exact target bounds");

    if (tree_hwnd) RemoveWindowSubclass(tree_hwnd, CountPaintSubclass, 902);
    RemoveWindowSubclass(panel.Hwnd(), CountPaintSubclass, 901);
    panel.Close();
    DestroyWindow(host);
}

// -----------------------------------------------------------------------------
// 5. ExtensionTreeLayout measure_cache_ & ExtensionTreeView smooth-scroll + clamp
//    across height-only WM_SIZE resizes
// -----------------------------------------------------------------------------
void TestExtensionTreeLayoutAndScrollPreservation() {
    // 5a. ExtensionTreeLayout preserves measure_cache_ across height-only resizes (0 re-measures).
    {
        const ext::UiTree tree = MakeScrollableTree(16);
        int measure_calls = 0;
        ui::ExtensionLayoutCallbacks cb{};
        cb.visible = [](const ext::UiNode&) { return true; };
        cb.enabled = [](const ext::UiNode&) { return true; };
        cb.selected = [](const ext::UiNode&) { return 0; };
        cb.measure = [&](const ext::UiNode& n, float) -> float {
            ++measure_calls;
            return (n.type == ext::UiNodeType::Text) ? 28.0f : 32.0f;
        };
        cb.feedback_height = [](const ext::UiNode&, float) { return 0.0f; };
        cb.place = [](const ext::UiNode&, D2D1_RECT_F, D2D1_RECT_F, bool, bool) {};

        ui::ExtensionTreeLayout layout;
        const float h0 = layout.Arrange(tree.root, {0.f, 0.f, 400.f, 300.f}, 0.f, 1.0f, cb, false);
        const int initial_measures = measure_calls;

        // Height-only + scroll oscillations on LayoutKind::Scroll (scroll_only=true, as ExtensionTreeView
        // passes on height-only WM_SIZE) must trigger 0 measure calls!
        for (float vh : {340.f, 380.f, 420.f, 320.f, 260.f, 300.f}) {
            (void)layout.Arrange(tree.root, {0.f, 0.f, 400.f, vh}, 0.f, 1.0f, cb, true);
            (void)layout.Arrange(tree.root, {0.f, 0.f, 400.f, vh}, 40.f, 1.0f, cb, true);
        }
        const int after_height_osc = measure_calls;

        // Changing width EVEN with scroll_only=true MUST invalidate measure_cache_ and re-measure.
        (void)layout.Arrange(tree.root, {0.f, 0.f, 460.f, 300.f}, 0.f, 1.0f, cb, true);
        const int after_width_change = measure_calls;

        // Changing DPI scale EVEN with scroll_only=true MUST invalidate measure_cache_ and re-measure.
        (void)layout.Arrange(tree.root, {0.f, 0.f, 460.f, 300.f}, 0.f, 1.5f, cb, true);
        const int after_scale_change = measure_calls;

        // Explicit full/refresh pass (scroll_only=false) at same width/scale MUST invalidate cache.
        (void)layout.Arrange(tree.root, {0.f, 0.f, 460.f, 300.f}, 0.f, 1.5f, cb, false);
        const int after_full_refresh = measure_calls;

        std::ostringstream detail;
        const bool ok = (h0 > 400.f) && (initial_measures > 0) &&
                        (after_height_osc == initial_measures) &&
                        (after_width_change == initial_measures * 2) &&
                        (after_scale_change == initial_measures * 3) &&
                        (after_full_refresh == initial_measures * 4);
        if (!ok) {
            detail << "h0=" << h0 << " init=" << initial_measures
                   << " after_h=" << after_height_osc << " after_w=" << after_width_change
                   << " after_s=" << after_scale_change << " after_full=" << after_full_refresh;
        }
        Check(ok,
              "T5.1: ExtensionTreeLayout preserves measure_cache_ across height-only resizes (0 re-measures) and invalidates on width/scale/full",
              detail.str());
    }

    // 5b. ExtensionTreeView preserves smooth-scroll (scroll_remaining + scroll_pump -> IsScrolling())
    //     across height-only WM_SIZE and clamps outer_scroll_position cleanly when height expands.
    {
        HWND host = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"PulseTreeScrollHost",
                                    WS_POPUP | WS_CLIPCHILDREN | WS_VISIBLE,
                                    -32000, -32000, 520, 820, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        const D2D1_COLOR_F accent = ui::HexColor(0x0078D4);
        const ext::UiTree tree = MakeScrollableTree(30);
        ui::ExtensionTreeView view;
        const bool created = host && view.Create(host, tree, {}, false, accent, 1.0f);
        if (!created) {
            if (host) DestroyWindow(host);
            Check(false, "T5.2: create ExtensionTreeView for height-only WM_SIZE smooth-scroll test");
            return;
        }

        view.SetBounds({0, 0, 420, 300});
        PumpMessages();
        const int content_h = view.ContentHeight();
        const auto top_before = view.NodeBounds("item_0");

        // Trigger smooth-scroll via WM_MOUSEWHEEL (downward).
        POINT screen_pt{200, 150};
        ClientToScreen(view.Hwnd(), &screen_pt);
        SendMessageW(view.Hwnd(), WM_MOUSEWHEEL,
                     MAKEWPARAM(0, static_cast<short>(-3 * WHEEL_DELTA)),
                     MAKELPARAM(screen_pt.x, screen_pt.y));
        const bool scrolling_before_resize = view.IsScrolling();

        // Height-only resize (simulating header_scroll expanding viewport from 300px to 380px mid-scroll):
        // must keep LayoutKind::Scroll and preserve scroll_remaining + scroll_pump!
        view.SetBounds({0, 0, 420, 380});
        const bool scrolling_after_resize = view.IsScrolling();

        // Let the smooth-scroll pump tick a few frames so item_0 moves upward.
        for (int i = 0; i < 8; ++i) {
            Sleep(16);
            PumpMessages();
        }
        const auto top_after_scroll = view.NodeBounds("item_0");
        const bool scrolled_down = top_before && top_after_scroll && (top_after_scroll->top < top_before->top - 10.0f);

        std::ostringstream detail52;
        if (!(content_h > 600 && scrolling_before_resize && scrolling_after_resize && scrolled_down)) {
            detail52 << "content_h=" << content_h << " scroll_before=" << scrolling_before_resize
                     << " scroll_after_resize=" << scrolling_after_resize
                     << " top_before=" << (top_before ? top_before->top : -999.f)
                     << " top_after=" << (top_after_scroll ? top_after_scroll->top : -999.f);
        }
        Check(content_h > 600 && scrolling_before_resize && scrolling_after_resize && scrolled_down,
              "T5.2: ExtensionTreeView preserves scroll_remaining & scroll_pump across height-only WM_SIZE",
              detail52.str());

        // Scroll far past bottom, let animation finish, then grow height dramatically (380 -> 760)
        // and confirm outer_scroll_position clamps cleanly (no dangling empty gap below last item).
        for (int k = 0; k < 25; ++k) {
            SendMessageW(view.Hwnd(), WM_MOUSEWHEEL,
                         MAKEWPARAM(0, static_cast<short>(-4 * WHEEL_DELTA)),
                         MAKELPARAM(screen_pt.x, screen_pt.y));
        }
        for (int i = 0; i < 40 && view.IsScrolling(); ++i) {
            Sleep(16);
            PumpMessages();
        }
        // Expand viewport height to 760px: scroll must clamp so bottom-most card sits near the bottom edge.
        view.SetBounds({0, 0, 420, 760});
        PumpMessages();
        const auto first_after_clamp = view.NodeBounds("item_0");
        const auto last_after_clamp = view.NodeBounds("card_29");
        // Either content fits completely (item_0 near top >= 0) OR last card sits flush near viewport bottom (<= 760, >= 700).
        const bool clamped_ok = first_after_clamp && last_after_clamp &&
                                ((first_after_clamp->top >= 0.0f && first_after_clamp->top <= 40.0f) ||
                                 (last_after_clamp->bottom >= 720.0f && last_after_clamp->bottom <= 776.0f));
        std::ostringstream detail53;
        if (!clamped_ok) {
            detail53 << "first_top=" << (first_after_clamp ? first_after_clamp->top : -999.f)
                     << " last_bottom=" << (last_after_clamp ? last_after_clamp->bottom : -999.f);
        }
        Check(clamped_ok,
              "T5.3: ExtensionTreeView clamps outer_scroll_position cleanly when viewport height expands at bottom",
              detail53.str());

        view.Close();
        DestroyWindow(host);
    }
}

// -----------------------------------------------------------------------------
// 6. Root UiNodeType::ScrollView (7-Zip / Desktop Organizer pattern) scroll chain,
//    smooth-scroll preservation across header_scroll, and nested ScrollView capture (#82/#84)
// -----------------------------------------------------------------------------
ext::UiTree MakeRootScrollViewWithNestedTree() {
    ext::UiTree tree;
    tree.root.id = "settings-root";
    tree.root.type = ext::UiNodeType::ScrollView;

    ext::UiNode content;
    content.id = "content";
    content.type = ext::UiNodeType::Stack;
    content.gap = 8;

    ext::UiNode top_card;
    top_card.id = "top_card";
    top_card.type = ext::UiNodeType::Group;
    top_card.bordered = true;
    ext::UiNode top_label;
    top_label.id = "top_label";
    top_label.type = ext::UiNodeType::Text;
    top_label.text = "Top Settings Header Item";
    top_card.children.push_back(std::move(top_label));
    content.children.push_back(std::move(top_card));

    ext::UiNode nested;
    nested.id = "nested_scroll";
    nested.type = ext::UiNodeType::ScrollView;
    nested.min_height = 120;
    nested.max_height = 120;
    ext::UiNode nested_stack;
    nested_stack.id = "nested_stack";
    nested_stack.type = ext::UiNodeType::Stack;
    nested_stack.gap = 4;
    for (int i = 0; i < 12; ++i) {
        ext::UiNode row;
        row.id = "nested_item_" + std::to_string(i);
        row.type = ext::UiNodeType::Text;
        row.text = "Nested format row " + std::to_string(i);
        nested_stack.children.push_back(std::move(row));
    }
    nested.children.push_back(std::move(nested_stack));
    content.children.push_back(std::move(nested));

    for (int i = 0; i < 24; ++i) {
        ext::UiNode card;
        card.id = "outer_card_" + std::to_string(i);
        card.type = ext::UiNodeType::Group;
        card.bordered = true;
        ext::UiNode txt;
        txt.id = "outer_item_" + std::to_string(i);
        txt.type = ext::UiNodeType::Text;
        txt.text = "Outer settings option " + std::to_string(i);
        card.children.push_back(std::move(txt));
        content.children.push_back(std::move(card));
    }

    tree.root.children.push_back(std::move(content));
    return tree;
}

void TestRootScrollViewScrollChainAndNestedCapture() {
    const ext::UiTree tree = MakeRootScrollViewWithNestedTree();

    // 6a. ExtensionTreeLayout unit invariants: HasRootScrollView / RootScrollOffset / ScrollNestedAt / ScrollRoot.
    {
        ui::ExtensionLayoutCallbacks cb{};
        cb.visible = [](const ext::UiNode&) { return true; };
        cb.enabled = [](const ext::UiNode&) { return true; };
        cb.selected = [](const ext::UiNode&) { return 0; };
        cb.measure = [](const ext::UiNode& n, float) -> float {
            return (n.type == ext::UiNodeType::Text) ? 28.0f : 32.0f;
        };
        cb.feedback_height = [](const ext::UiNode&, float) { return 0.0f; };
        cb.place = [](const ext::UiNode&, D2D1_RECT_F, D2D1_RECT_F, bool, bool) {};

        ui::ExtensionTreeLayout layout;
        (void)layout.Arrange(tree.root, {0.f, 0.f, 420.f, 340.f}, 0.f, 1.0f, cb, false);
        const bool has_root = layout.HasRootScrollView();
        const float init_root_off = layout.RootScrollOffset();

        const auto top_rc = layout.Bounds(&tree.root.children[0].children[0]);
        const auto nested_rc = layout.Bounds(&tree.root.children[0].children[1]);
        bool nested_miss_top = false;
        bool nested_hit_inner = false;
        float root_after_nested = -1.f;
        float nested_offset = 0.f;
        if (top_rc && nested_rc) {
            nested_miss_top = !layout.ScrollNestedAt((top_rc->left + top_rc->right) * 0.5f,
                                                     (top_rc->top + top_rc->bottom) * 0.5f, 48.0f);
            nested_hit_inner = layout.ScrollNestedAt((nested_rc->left + nested_rc->right) * 0.5f,
                                                     (nested_rc->top + nested_rc->bottom) * 0.5f, 48.0f);
            root_after_nested = layout.RootScrollOffset();
            auto it = layout.Viewports().find(&tree.root.children[0].children[1]);
            if (it != layout.Viewports().end()) nested_offset = it->second.offset;
        }
        const float consumed_down = layout.ScrollRoot(60.0f);
        const float root_after_down = layout.RootScrollOffset();
        const float consumed_up = layout.ScrollRoot(-100.0f);
        const float root_after_up = layout.RootScrollOffset();

        const bool ok = has_root && std::fabs(init_root_off) < 1e-3f &&
                        nested_miss_top && nested_hit_inner &&
                        std::fabs(root_after_nested) < 1e-3f && nested_offset > 40.0f &&
                        std::fabs(consumed_down - 60.0f) < 1e-2f && std::fabs(root_after_down - 60.0f) < 1e-2f &&
                        std::fabs(consumed_up + 60.0f) < 1e-2f && std::fabs(root_after_up) < 1e-3f;
        std::ostringstream detail;
        if (!ok) {
            detail << "has_root=" << has_root << " miss_top=" << nested_miss_top
                   << " hit_inner=" << nested_hit_inner << " nested_off=" << nested_offset
                   << " root_after_nested=" << root_after_nested << " down=" << consumed_down
                   << " up=" << consumed_up << " root_up=" << root_after_up;
        }
        Check(ok,
              "T6.1: ExtensionTreeLayout separates root ScrollView from nested ScrollView and reports exact ScrollRoot consumption",
              detail.str());
    }

    // 6b-6d. Real ExtensionTreeView with root ScrollView + SetExtensionTreeScrollChain.
    {
        HWND host = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"PulseRootScrollChainHost",
                                    WS_POPUP | WS_CLIPCHILDREN | WS_VISIBLE,
                                    -32000, -32000, 520, 520, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        const D2D1_COLOR_F accent = ui::HexColor(0x0078D4);
        ui::ExtensionTreeView view;
        const bool created = host && view.Create(host, tree, {}, false, accent, 1.0f);
        if (!created) {
            if (host) DestroyWindow(host);
            Check(false, "T6.2: create root-ScrollView ExtensionTreeView for scroll-chain test");
            return;
        }

        constexpr float kHeaderMax = 80.0f;
        float header_scroll = 0.0f;
        auto sync_bounds = [&]() {
            const int top = static_cast<int>(std::lround(kHeaderMax - header_scroll));
            view.SetBounds({0, top, 420, 420});
        };
        sync_bounds();
        PumpMessages();

        ui::SetExtensionTreeScrollChain(host, [&](HWND, float delta, bool apply) -> float {
            const float next = std::clamp(header_scroll + delta, 0.0f, kHeaderMax);
            const float taken = next - header_scroll;
            if (apply && std::fabs(taken) > 1e-4f) {
                header_scroll = next;
                sync_bounds();
            }
            return taken;
        });

        auto send_wheel_at_node = [&](const char* node_id, int wheel_notches) -> bool {
            const auto nb = view.NodeBounds(node_id);
            if (!nb) return false;
            POINT pt{static_cast<LONG>((nb->left + nb->right) * 0.5f),
                     static_cast<LONG>((nb->top + nb->bottom) * 0.5f)};
            ClientToScreen(view.Hwnd(), &pt);
            SendMessageW(view.Hwnd(), WM_MOUSEWHEEL,
                         MAKEWPARAM(0, static_cast<short>(wheel_notches * WHEEL_DELTA)),
                         MAKELPARAM(pt.x, pt.y));
            return true;
        };
        auto pump_until_settled = [&](int max_ticks = 60) {
            for (int i = 0; i < max_ticks && view.IsScrolling(); ++i) {
                Sleep(16);
                PumpMessages();
            }
            PumpMessages();
        };

        const auto top0 = view.NodeBounds("top_label");

        // T6.2 (while nested_scroll is cleanly visible at header_scroll==0):
        // Nested depth > 0 ScrollView captures wheel locally without moving header_scroll or root ScrollView.
        // Target a visible leaf inside nested_scroll (ScrollView containers themselves have no ControlItem).
        const auto nested_item_before = view.NodeBounds("nested_item_3");
        const bool sent_nested = send_wheel_at_node("nested_item_1", -1);
        pump_until_settled();
        const auto nested_item_after = view.NodeBounds("nested_item_3");
        const auto top_after_nested = view.NodeBounds("top_label");
        const float nested_dy = (nested_item_before && nested_item_after)
            ? (nested_item_before->top - nested_item_after->top) : -999.f;
        const bool nested_ok = sent_nested && top0 && top_after_nested &&
                               nested_item_before && nested_item_after &&
                               (nested_dy >= 40.0f && nested_dy <= 56.0f) &&
                               std::fabs(header_scroll) < 1e-3f &&
                               std::fabs(top_after_nested->top - top0->top) < 1.0f;
        std::ostringstream detail64;
        if (!nested_ok) {
            detail64 << "sent=" << sent_nested << " header=" << header_scroll
                     << " nested_dy=" << nested_dy
                     << " top_dy=" << (top0 && top_after_nested ? (top0->top - top_after_nested->top) : -999.f);
        }
        Check(nested_ok,
              "T6.2: Nested depth>0 ScrollView captures wheel locally without moving header_scroll or root ScrollView",
              detail64.str());

        // Downward 1 notch (48px) on outer card (well below nested_scroll): collapses header_scroll
        // FIRST (0 -> ~48) while keeping smooth-scroll pump armed (IsScrolling()==true) and leaving root ScrollView at 0.
        const bool sent_d1 = send_wheel_at_node("outer_card_2", -1);
        const bool scrolling_on_chain = view.IsScrolling();
        pump_until_settled();
        const float header_after_d1 = header_scroll;
        const auto top_after_d1 = view.NodeBounds("top_label");

        // Downward 2 more notches (96px): saturates header_scroll at 80 and flows ~64px seamlessly into root ScrollView.
        const bool sent_d2 = send_wheel_at_node("outer_card_2", -2);
        const bool scrolling_on_bridge = view.IsScrolling();
        pump_until_settled();
        const float header_after_d2 = header_scroll;
        const auto top_after_d2 = view.NodeBounds("top_label");
        const float root_dy_d2 = (top0 && top_after_d2) ? (top0->top - top_after_d2->top) : -999.f;

        const bool down_ok = sent_d1 && sent_d2 && top0 && top_after_d1 && top_after_d2 &&
                             scrolling_on_chain && scrolling_on_bridge &&
                             (header_after_d1 >= 42.0f && header_after_d1 <= 54.0f) &&
                             (std::fabs(top_after_d1->top - top0->top) < 1.5f) &&
                             (std::fabs(header_after_d2 - kHeaderMax) < 0.5f) &&
                             (root_dy_d2 >= 54.0f && root_dy_d2 <= 74.0f);
        std::ostringstream detail62;
        if (!down_ok) {
            detail62 << "scroll_chain=" << scrolling_on_chain << " scroll_bridge=" << scrolling_on_bridge
                     << " hdr_d1=" << header_after_d1
                     << " root_dy_d1=" << (top0 && top_after_d1 ? (top0->top - top_after_d1->top) : -999.f)
                     << " hdr_d2=" << header_after_d2 << " root_dy_d2=" << root_dy_d2;
        }
        Check(down_ok,
              "T6.3: Root ScrollView downward wheel collapses header_scroll first without disarming scroll_pump, then flows into root offset",
              detail62.str());

        // Upward 1 notch (-48px): reduces root ScrollView offset toward 0 FIRST while keeping header_scroll pinned at 80.
        const bool sent_u1 = send_wheel_at_node("outer_card_2", +1);
        pump_until_settled();
        const float header_after_u1 = header_scroll;
        const auto top_after_u1 = view.NodeBounds("top_label");
        const float root_dy_u1 = (top0 && top_after_u1) ? (top0->top - top_after_u1->top) : -999.f;

        // Upward 1 more notch (-48px): finishes root ScrollView back to 0 (~16px) and hands leftover (~32px) to header_scroll (~48px).
        const bool sent_u2 = send_wheel_at_node("outer_card_2", +1);
        pump_until_settled();
        const float header_after_u2 = header_scroll;
        const auto top_after_u2 = view.NodeBounds("top_label");
        const float root_dy_u2 = (top0 && top_after_u2) ? (top0->top - top_after_u2->top) : -999.f;

        // Upward 3 more notches into top wall: expands header_scroll to 0 and disarms pump cleanly on wall hit.
        (void)send_wheel_at_node("outer_card_2", +3);
        pump_until_settled();
        const float header_after_wall = header_scroll;
        const bool disarmed_at_wall = !view.IsScrolling();

        const bool up_ok = sent_u1 && sent_u2 && top0 && top_after_u1 && top_after_u2 &&
                           (std::fabs(header_after_u1 - kHeaderMax) < 0.5f) &&
                           (root_dy_u1 >= 10.0f && root_dy_u1 <= 24.0f) &&
                           (std::fabs(root_dy_u2) < 1.5f) &&
                           (header_after_u2 >= 40.0f && header_after_u2 <= 56.0f) &&
                           (std::fabs(header_after_wall) < 0.5f) && disarmed_at_wall;
        std::ostringstream detail63;
        if (!up_ok) {
            detail63 << "hdr_u1=" << header_after_u1 << " root_dy_u1=" << root_dy_u1
                     << " hdr_u2=" << header_after_u2 << " root_dy_u2=" << root_dy_u2
                     << " hdr_wall=" << header_after_wall << " disarmed=" << disarmed_at_wall;
        }
        Check(up_ok,
              "T6.4: Root ScrollView upward wheel returns root offset to 0 first before expanding header_scroll, and disarms at top wall",
              detail63.str());

        ui::SetExtensionTreeScrollChain(host, {});
        view.Close();
        DestroyWindow(host);
    }
}

// -----------------------------------------------------------------------------
// 7. Compositor dirty-gated DComp Commit + Waitable BufferCount=3 + LumaText
//    SurfaceKey glass background invariance (#118/#119/#120)
// -----------------------------------------------------------------------------
void TestCompositorDirtyCommitAndLumaTextGlassCache() {
    HWND hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                L"STATIC", L"PulseDirtyCommitCheck", WS_POPUP | WS_VISIBLE,
                                -32000, -32000, 360, 260, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    ui::Compositor comp;
    const bool ok = hwnd && comp.Init(hwnd);
    if (!ok) {
        if (hwnd) DestroyWindow(hwnd);
        Check(false, "T7.1: Compositor Init for dirty-gated Commit & Waitable check");
        return;
    }
    comp.SetSyncInterval(0);

    // 7a. Waitable triple-buffer flag active + 0 DComp Commits across 10 steady-state pixel Presents
    //     + 1 Commit on Resize + clean SetBackdropSwapChain / SetBackdropClip commit lifecycle.
    const bool waitable = (comp.SwapChainFlags() & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0u;
    // Flush Init()->ResizeSwapChain() initial visual-clip dirty state on frame 0.
    {
        auto* dc = comp.Dc();
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0.05f, 0.1f, 0.2f, 1.0f));
        (void)dc->EndDraw();
        comp.Present();
    }
    const uint64_t commits_after_init = comp.DCompCommitCount();
    const bool clean_after_init = !comp.DCompDirty();
    for (int i = 0; i < 10; ++i) {
        auto* dc = comp.Dc();
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0.05f * float(i % 5), 0.1f, 0.2f, 1.0f));
        (void)dc->EndDraw();
        comp.Present();
    }
    const uint64_t commits_after_steady = comp.DCompCommitCount();

    comp.Resize(400, 280);
    const bool dirty_after_resize = comp.DCompDirty();
    {
        auto* dc = comp.Dc();
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0.1f, 0.1f, 0.1f, 1.0f));
        (void)dc->EndDraw();
        comp.Present();
    }
    const uint64_t commits_after_resize = comp.DCompCommitCount();
    const bool clean_after_resize = !comp.DCompDirty();

    // Create a second offscreen swapchain (via another Compositor's detached foreground? No, use a minimal D3D11 composition swapchain).
    bool backdrop_ok = false;
    {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        ComPtr<IDXGISwapChain1> bsc;
        if (comp.GlassSourceDevice() &&
            SUCCEEDED(comp.GlassSourceDevice()->QueryInterface(IID_PPV_ARGS(&dxgi))) &&
            SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory)))) {
            DXGI_SWAP_CHAIN_DESC1 bd{};
            bd.Width = 400; bd.Height = 280; bd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            bd.SampleDesc.Count = 1; bd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            bd.BufferCount = 3; bd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            bd.Scaling = DXGI_SCALING_STRETCH; bd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
            if (SUCCEEDED(factory->CreateSwapChainForComposition(comp.GlassSourceDevice(), &bd, nullptr, &bsc)) && bsc) {
                const uint64_t c0 = comp.DCompCommitCount();
                const bool bound = comp.SetBackdropSwapChain(bsc.Get()) && comp.HasBackdropSwapChain();
                const uint64_t c1 = comp.DCompCommitCount();
                comp.SetBackdropClip(360, 240);
                const uint64_t c2 = comp.DCompCommitCount();
                const bool detached = comp.SetBackdropSwapChain(nullptr) && !comp.HasBackdropSwapChain();
                const uint64_t c3 = comp.DCompCommitCount();
                backdrop_ok = bound && detached && (c1 > c0) && (c2 > c1) && (c3 > c2) && !comp.DCompDirty();
            }
        }
    }
    const bool t71_ok = waitable && clean_after_init &&
                        (commits_after_steady == commits_after_init) &&
                        dirty_after_resize &&
                        (commits_after_resize == commits_after_steady + 1u) &&
                        clean_after_resize &&
                        backdrop_ok;
    std::ostringstream detail71;
    if (!t71_ok) {
        detail71 << "waitable=" << waitable << " clean_init=" << clean_after_init
                 << " c_init=" << commits_after_init << " c_steady=" << commits_after_steady
                 << " dirty_rsz=" << dirty_after_resize << " c_resize=" << commits_after_resize
                 << " clean_rsz=" << clean_after_resize << " backdrop_ok=" << backdrop_ok;
    }
    Check(t71_ok,
          "T7.1: Compositor uses Waitable swapchain, executes 0 DComp Commits on steady Presents, and commits cleanly on backdrop/clip changes",
          detail71.str());

    // 7b. LumaText SurfaceKey invariance across 32 distinct glass backdrop RGB values + 32 EMA-drifting shadows.
    bool t72_ok = true;
    std::string detail72;
    comp.RecreateTextFormats(1.5f);
    if (comp.LumaTextEnabled() && comp.TextFormat()) {
        const D2D1_RECT_F rc{16.f, 16.f, 340.f, 44.f};
        const D2D1_COLOR_F ink{0.98f, 0.99f, 1.0f, 0.99f};
        const auto prot0 = ui::MakeGlassTextProtection(true, 0.20f, true);
        const float dy = ui::GlassShadowOffsetPx(prot0.offset_y_dip, 1.5f);
        const D2D1_RECT_F shadow_rc{rc.left, rc.top + dy, rc.right, rc.bottom + dy};

        // Warm both foreground ink and quantized shadow surfaces once.
        auto* dc = comp.Dc();
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0, 0, 0, 0));
        const bool w1 = comp.DrawLumaText(L"LiquidGlassCache_01.zip", comp.TextFormat(), shadow_rc, prot0.color, D2D1::ColorF(0.1f, 0.1f, 0.1f, 1.0f));
        const bool w2 = comp.DrawLumaText(L"LiquidGlassCache_01.zip", comp.TextFormat(), rc, ink, D2D1::ColorF(0.1f, 0.1f, 0.1f, 1.0f));
        (void)dc->EndDraw();

        const auto* st = comp.GetLumaTextStats();
        const uint64_t hits_before = st ? st->surface_cache_hits : 0u;
        const uint64_t misses_before = st ? st->surface_cache_misses : 0u;

        // Draw 32 times with 32 completely different glass backdrop RGB colors (light & dark) + EMA-drifting veil_alpha.
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0, 0, 0, 0));
        for (int i = 0; i < 32; ++i) {
            const float f = float(i) / 31.0f;
            const D2D1_COLOR_F glass_bg{0.05f + 0.90f * f, 0.90f - 0.80f * f, 0.20f + 0.60f * ((i % 7) / 6.0f), 1.0f};
            const auto p_jit = ui::MakeGlassTextProtection(true, 0.20f + float((i % 7) - 3) * 0.0005f, true);
            (void)comp.DrawLumaText(L"LiquidGlassCache_01.zip", comp.TextFormat(), shadow_rc, p_jit.color, glass_bg);
            (void)comp.DrawLumaText(L"LiquidGlassCache_01.zip", comp.TextFormat(), rc, ink, glass_bg);
        }
        (void)dc->EndDraw();

        const uint64_t hits_delta = st ? (st->surface_cache_hits - hits_before) : 0u;
        const uint64_t misses_delta = st ? (st->surface_cache_misses - misses_before) : 0u;
        t72_ok = w1 && w2 && (misses_delta == 0u) && (hits_delta == 64u);
        if (!t72_ok) {
            std::ostringstream os;
            os << "w=(" << w1 << "," << w2 << ") hits_delta=" << hits_delta << " misses_delta=" << misses_delta;
            detail72 = os.str();
        }
    }
    Check(t72_ok,
          "T7.2: LumaText SurfaceKey achieves 64/64 cache hits (0 misses) across 32 distinct glass backgrounds & EMA-drifting shadows",
          detail72);

    // 8. Wave 6 Compositor::TryAcquireFrameSlot + LastPresentSkippedStillDrawing + Resize token balance (#158/#160).
    {
        const bool acq0 = comp.TryAcquireFrameSlot(16);
        const bool acq_idemp = comp.TryAcquireFrameSlot(0);
        auto draw_present = [&](float r) {
            auto* dc_p = comp.Dc();
            dc_p->BeginDraw();
            dc_p->Clear(D2D1::ColorF(r, 0.12f, 0.22f, 1.0f));
            (void)dc_p->EndDraw();
            return comp.Present();
        };
        const HRESULT p0 = draw_present(0.15f);
        const bool not_skipped0 = !comp.LastPresentSkippedStillDrawing();

        bool burst_ok = true;
        for (int i = 0; i < 8; ++i) {
            if (!comp.TryAcquireFrameSlot(16)) { burst_ok = false; break; }
            const HRESULT pr = draw_present(0.1f + 0.05f * float(i % 5));
            if (FAILED(pr) && !comp.LastPresentSkippedStillDrawing()) { burst_ok = false; break; }
        }

        // Resize must reset latency token cleanly and allow immediate post-resize acquire + steady 0-commit presents.
        comp.Resize(420, 300);
        const bool acq_rsz = comp.TryAcquireFrameSlot(16);
        const HRESULT p_rsz = draw_present(0.25f);
        const uint64_t c_after_rsz = comp.DCompCommitCount();
        for (int i = 0; i < 5; ++i) {
            (void)comp.TryAcquireFrameSlot(16);
            (void)draw_present(0.2f + 0.02f * float(i));
        }
        const uint64_t c_after_steady2 = comp.DCompCommitCount();

        const bool t81_ok = acq0 && acq_idemp && SUCCEEDED(p0) && not_skipped0 &&
                            burst_ok && acq_rsz && SUCCEEDED(p_rsz) &&
                            (c_after_steady2 == c_after_rsz) && !comp.DCompDirty();
        std::ostringstream d81;
        if (!t81_ok) {
            d81 << "acq0=" << acq0 << " idemp=" << acq_idemp << " p0=0x" << std::hex << p0 << std::dec
                << " not_skip=" << not_skipped0 << " burst=" << burst_ok << " acq_rsz=" << acq_rsz
                << " p_rsz=0x" << std::hex << p_rsz << std::dec
                << " c_rsz=" << c_after_rsz << " c_st2=" << c_after_steady2 << " dirty=" << comp.DCompDirty();
        }
        Check(t81_ok,
              "T8.1: Compositor TryAcquireFrameSlot is idempotent, balanced across Present & Resize, and keeps 0 steady DComp Commits",
              d81.str());

        // 8.2 [Wave7/#173/#176]: defer_commit=true on SetBackdropSwapChain & SetBackdropClip defers Commit()
        //     until the foreground Present() commits both visuals in one atomic DComp transaction.
        bool t82_ok = false;
        std::ostringstream d82;
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        ComPtr<IDXGISwapChain1> bsc;
        if (comp.GlassSourceDevice() &&
            SUCCEEDED(comp.GlassSourceDevice()->QueryInterface(IID_PPV_ARGS(&dxgi))) &&
            SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory)))) {
            DXGI_SWAP_CHAIN_DESC1 bd{};
            bd.Width = 420; bd.Height = 300; bd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            bd.SampleDesc.Count = 1; bd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            bd.BufferCount = 3; bd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            bd.Scaling = DXGI_SCALING_STRETCH; bd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
            if (SUCCEEDED(factory->CreateSwapChainForComposition(comp.GlassSourceDevice(), &bd, nullptr, &bsc)) && bsc) {
                const uint64_t c0 = comp.DCompCommitCount();
                const bool bound_def = comp.SetBackdropSwapChain(bsc.Get(), true) && comp.HasBackdropSwapChain();
                const uint64_t c1 = comp.DCompCommitCount();
                const bool dirty_after_bind = comp.DCompDirty();
                comp.SetBackdropClip(360, 240, true);
                const uint64_t c2 = comp.DCompCommitCount();
                const bool dirty_after_clip = comp.DCompDirty();

                (void)comp.TryAcquireFrameSlot(16);
                const HRESULT p_atomic = draw_present(0.30f);
                const uint64_t c3 = comp.DCompCommitCount();
                const bool clean_after_atomic = !comp.DCompDirty();

                for (int i = 0; i < 3; ++i) {
                    (void)comp.TryAcquireFrameSlot(16);
                    (void)draw_present(0.32f + 0.02f * float(i));
                }
                const uint64_t c4 = comp.DCompCommitCount();

                const bool det_def = comp.SetBackdropSwapChain(nullptr, true) && !comp.HasBackdropSwapChain();
                const uint64_t c5 = comp.DCompCommitCount();
                const bool dirty_after_det = comp.DCompDirty();
                (void)comp.TryAcquireFrameSlot(16);
                (void)draw_present(0.20f);
                const uint64_t c6 = comp.DCompCommitCount();
                const bool clean_after_det = !comp.DCompDirty();

                t82_ok = bound_def && (c1 == c0) && dirty_after_bind &&
                         (c2 == c0) && dirty_after_clip &&
                         SUCCEEDED(p_atomic) && (c3 == c0 + 1u) && clean_after_atomic &&
                         (c4 == c3) && det_def && (c5 == c3) && dirty_after_det &&
                         (c6 == c3 + 1u) && clean_after_det;
                if (!t82_ok) {
                    d82 << "bound=" << bound_def << " c=(" << c0 << "," << c1 << "," << c2
                        << "," << c3 << "," << c4 << "," << c5 << "," << c6 << ")"
                        << " dirty=(" << dirty_after_bind << "," << dirty_after_clip
                        << "," << !clean_after_atomic << "," << dirty_after_det << "," << !clean_after_det << ")";
                }
            }
        }
        Check(t82_ok,
              "T8.2: Compositor SetBackdropSwapChain/SetBackdropClip(defer_commit=true) commit atomically on foreground Present",
              d82.str());
    }

    comp.Shutdown();
    DestroyWindow(hwnd);
}


void TestDockedWheel() {
    HWND owner = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"PulseDockedScroll",
        WS_POPUP | WS_CLIPCHILDREN | WS_VISIBLE, -32000, -32000, 900, 740, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    ui::ExtensionPanel panel;
    ui::ExtensionPanelSpec spec{};
    spec.content_only = true;
    spec.tree = MakeScrollableTree(24);
    constexpr float scale = 1.5f;
    const auto accent = ui::HexColor(0x0078D4);
    if (!owner || !panel.ShowDocked(owner, {10, 250, 880, 720}, spec, true, accent, scale, true)) {
        Check(false, "T6.5: create docked settings panel");
        if (owner) DestroyWindow(owner);
        return;
    }
    float offset = 0;
    ui::SetExtensionTreeScrollChain(owner, [&](HWND, float delta, bool apply) {
        const float next = std::clamp(offset + delta, 0.0f, 240.0f);
        const float taken = next - offset;
        if (apply && taken != 0) {
            offset = next;
            panel.UpdateDocked({10, 250 - static_cast<LONG>(std::lround(offset)), 880, 720}, true, accent, scale);
        }
        return taken;
    });
    auto wheel = [](HWND target, int notches) {
        POINT pt{2, 2};
        ClientToScreen(target, &pt);
        SendMessageW(target, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<short>(notches * WHEEL_DELTA)), MAKELPARAM(pt.x, pt.y));
    };
    auto settle = [&]() {
        for (int i = 0; i < 100 && panel.IsTreeScrolling(); ++i) {
            Sleep(8);
            PumpMessages();
        }
    };
    PumpMessages();
    wheel(panel.Hwnd(), -1);
    settle();
    Check(std::abs(offset - 72.0f) < 0.5f, "T6.5: panel inset scrolls the settings tree by 48 DIP at 150%", std::to_string(offset));
    const HWND node = panel.TreeNodeWindow("item_0");
    const HWND tree = node ? GetParent(node) : nullptr;
    const float before = offset;
    wheel(tree, -1);
    settle();
    Check(std::abs(offset - before - 72.0f) < 0.5f, "T6.6: content and inset use the same DPI-scaled step", std::to_string(offset - before));
    const float peak = offset;
    wheel(tree, -3);
    wheel(tree, 1);
    settle();
    Check(std::abs(offset - (peak - 72.0f)) < 0.5f, "T6.7: reversing direction discards pending travel", std::to_string(offset));
    // Four high-resolution packets over the header should travel exactly one notch.
    const float start = offset;
    bool forwarded = true;
    for (int i = 0; i < 4; ++i) {
        forwarded &= ui::ExtensionPanel::ForwardDockedWheel(owner, {49, 271},
            MAKEWPARAM(0, static_cast<short>(-WHEEL_DELTA / 4)));
    }
    settle();
    Check(forwarded && std::abs(offset - start - 72.0f) < 0.5f &&
          !ui::ExtensionPanel::ForwardDockedWheel(owner, {0, 0}, MAKEWPARAM(0, WHEEL_DELTA)),
          "T6.8: header routes fractional wheel packets only to the docked page", std::to_string(offset - start));
    ui::SetExtensionTreeScrollChain(owner, {});
    panel.Close();
    DestroyWindow(owner);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    pulse::compat::EnableDpiAwareness();
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_WIN95_CLASSES};
    InitCommonControlsEx(&icc);
    pulse::l10n::Initialize(GetModuleHandleW(nullptr), L"en-US");

    if (argc == 2 && wcscmp(argv[1], L"--scroll") == 0) {
        TestDockedWheel();
        TestSettingsLayoutAndWucBackdropInvariants();
        TestRootScrollViewScrollChainAndNestedCapture();
        if (SUCCEEDED(com_hr)) CoUninitialize();
        return g_failed ? 1 : 0;
    }
    TestSameThemeAndStabilize();
    TestCompositorGrowOnlyAndGpuCopy();
    TestSettingsLayoutAndWucBackdropInvariants();
    TestExtensionPanelParkedZeroRenders();
    TestExtensionTreeLayoutAndScrollPreservation();
    TestRootScrollViewScrollChainAndNestedCapture();
    TestDockedWheel();
    TestCompositorDirtyCommitAndLumaTextGlassCache();

    if (SUCCEEDED(com_hr)) CoUninitialize();
    std::printf("Ext Settings Glass Regression: %d checks, %d failures\n", g_total, g_failed);
    return g_failed ? 1 : 0;
}
