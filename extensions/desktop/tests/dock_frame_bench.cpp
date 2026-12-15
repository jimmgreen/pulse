// Dock CPU cost per hover frame / pointer move / window event, measured on the production code:
//   geometry  LiquidDockBarState::ComputeGeometry with the magnification wave moving across the bar
//   draw      DrawLiquidDockBarContents into a software D2D target (CPU raster: an upper bound for the
//             GPU path, whose D2D command recording is a subset of this work)
//   hit       HitTestItem + HitTestSysSlot at a moving pointer
//   refresh   RefreshSystemItems on this machine's real windows (EnumWindows, icons, grouping)
// Prints p50 / p95 per call in microseconds. Same binary, same machine, same inputs for before/after.
#include "host/render/liquid_dock_bar.h"

#include <d2d1_1.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <functional>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace render = pulse::desktop::render;
namespace model = pulse::desktop::model;

namespace {
struct Stat {
    double p50 = 0.0, p95 = 0.0;
};

Stat Measure(int iters, const std::function<void(int)>& fn) {
    for (int i = 0; i < std::min(iters / 10 + 1, 50); ++i) fn(i); // warm caches
    std::vector<double> us;
    us.reserve(static_cast<size_t>(iters));
    for (int i = 0; i < iters; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        fn(i);
        const auto t1 = std::chrono::steady_clock::now();
        us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    std::sort(us.begin(), us.end());
    return {us[us.size() / 2], us[std::min(us.size() - 1, us.size() * 95 / 100)]};
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    const bool with_refresh = !(argc > 1 && wcscmp(argv[1], L"--no-refresh") == 0);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    render::LiquidDockBarState dock;
    dock.BuildDemoItems(true);
    dock.BuildDemoSystemSnapshot(true);
    model::BeautifySettings settings;
    settings.dock_enabled = true;
    settings.dock_system_area = true;
    settings.dock_magnification = true;
    const model::RectI wa{0, 0, 1920, 1040};
    dock.ComputeGeometry(wa, settings, -1.0f, 0.0f, 0.0);
    const float left = dock.pill_rect.left, right = dock.pill_rect.right;
    const float y = (dock.pill_rect.top + dock.pill_rect.bottom) * 0.5f;
    auto cursor_at = [&](int i) { return left + (right - left) * static_cast<float>(i % 200) / 200.0f; };

    const Stat geo = Measure(4000, [&](int i) {
        dock.ComputeGeometry(wa, settings, cursor_at(i), 1.0f, 1000.0 + i * 16.0, nullptr, 0.016f, 1.0f);
    });
    const Stat hit = Measure(20000, [&](int i) {
        volatile int a = dock.HitTestItem(cursor_at(i), y);
        volatile const void* b = dock.HitTestSysSlot(cursor_at(i), y);
        (void)a;
        (void)b;
    });

    // Software D2D target the size of the Dock band.
    Stat draw{};
    ComPtr<ID2D1Factory1> d2d;
    if (SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr,
                                    reinterpret_cast<void**>(d2d.GetAddressOf())))) {
        const int w = 1920, h = 200;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HDC mem = CreateCompatibleDC(nullptr);
        HBITMAP dib = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = SelectObject(mem, dib);
        const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        ComPtr<ID2D1DCRenderTarget> rt;
        ComPtr<ID2D1DeviceContext> dc;
        RECT rc{0, 0, w, h};
        if (SUCCEEDED(d2d->CreateDCRenderTarget(&props, &rt)) && SUCCEEDED(rt->BindDC(mem, &rc)) && SUCCEEDED(rt.As(&dc))) {
            render::DockBarIconCache icons;
            // Dock band drawn at y offset so the bar sits inside the 200 px target.
            render::LiquidDockBarState band = dock;
            band.ComputeGeometry(model::RectI{0, 0, w, h}, settings, (left + right) * 0.5f, 1.0f, 2000.0);
            draw = Measure(400, [&](int i) {
                band.ComputeGeometry(model::RectI{0, 0, w, h}, settings, cursor_at(i), 1.0f, 2000.0 + i * 16.0);
                dc->BeginDraw();
                dc->Clear(D2D1::ColorF(0.8f, 0.85f, 0.95f, 1.0f));
                render::DrawLiquidDockBarContents(d2d.Get(), dc.Get(), icons, band, -1, -1, 0.0f, 0, true,
                                                  static_cast<float>(w), {}, {}, nullptr, 2000.0 + i * 16.0,
                                                  static_cast<float>(h));
                dc->EndDraw();
            });
        }
        SelectObject(mem, old);
        DeleteObject(dib);
        DeleteDC(mem);
    }

    Stat refresh{};
    size_t real_items = 0;
    if (with_refresh) {
        render::LiquidDockBarState live;
        std::vector<std::wstring> pinned;
        live.RefreshSystemItems(pinned, GetCurrentProcessId(), 0, 0.0);
        refresh = Measure(60, [&](int i) { live.RefreshSystemItems(pinned, GetCurrentProcessId(), 0, 1000.0 + i); });
        real_items = live.items.size();
    }

    std::printf("dock_frame_bench items=%zu sys_slots=%zu\n", dock.items.size(), dock.sys_slots.size());
    std::printf("geometry  p50_us=%.2f p95_us=%.2f\n", geo.p50, geo.p95);
    std::printf("hit       p50_us=%.3f p95_us=%.3f\n", hit.p50, hit.p95);
    std::printf("draw      p50_us=%.1f p95_us=%.1f (software target, includes a geometry pass)\n", draw.p50, draw.p95);
    if (with_refresh) std::printf("refresh   p50_us=%.0f p95_us=%.0f real_items=%zu\n", refresh.p50, refresh.p95, real_items);
    CoUninitialize();
    return 0;
}
