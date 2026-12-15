// Liquid-glass cost per frame on the real GPU path, plus a pixel dump for before/after comparison.
//
//   pulse_desktop_glass_gpu_bench [--dump <file>] [--compare <file>] [--frost]
//
// Scene: a 2560x1440 detailed backdrop (gradients, fine stripes, noise), 12 cards (360x240 DIP) and
// a Dock pill (900x76), default glass recipe (or a heavy-frost one with --frost), at 1.0 DPI scale.
// Each frame is drawn twice in separate timed passes: backdrop only, and backdrop + glass; the
// glass cost is the difference. GPU time comes from D3D11 timestamp queries, CPU time is the
// wall time of recording the draws (DrawTile calls) and of EndDraw (submission).
#include "host/render/tile_liquid_glass.h"

#include <d2d1_1.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_4.h>
#include <psapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace render = pulse::desktop::render;
namespace model = pulse::desktop::model;

namespace {
constexpr uint32_t kW = 2560, kH = 1440;

struct Gpu {
    ComPtr<ID3D11Device> d3d;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID2D1Factory1> factory;
    ComPtr<ID2D1Device> d2d;
    ComPtr<ID2D1DeviceContext> dc;
    ComPtr<ID3D11Texture2D> rt_tex;
    ComPtr<ID2D1Bitmap1> target;
    std::wstring adapter;
    bool Init() {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
        D3D_FEATURE_LEVEL got{};
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                     ARRAYSIZE(levels), D3D11_SDK_VERSION, &d3d, &got, &ctx)))
            return false;
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> ad;
        if (FAILED(d3d.As(&dxgi)) || FAILED(dxgi->GetAdapter(&ad))) return false;
        DXGI_ADAPTER_DESC desc{};
        ad->GetDesc(&desc);
        adapter = desc.Description;
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr,
                                     reinterpret_cast<void**>(factory.GetAddressOf()))) ||
            FAILED(factory->CreateDevice(dxgi.Get(), &d2d)) ||
            FAILED(d2d->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc)))
            return false;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kW;
        td.Height = kH;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(d3d->CreateTexture2D(&td, nullptr, &rt_tex))) return false;
        ComPtr<IDXGISurface> surf;
        rt_tex.As(&surf);
        const auto bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        return SUCCEEDED(dc->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &target));
    }
    ComPtr<ID2D1Bitmap1> Upload(uint32_t w, uint32_t h, const std::vector<uint8_t>& px) {
        ComPtr<ID2D1Bitmap1> b;
        const auto bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                                                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        dc->CreateBitmap(D2D1::SizeU(w, h), px.data(), w * 4u, &bp, &b);
        return b;
    }
    std::vector<uint8_t> Readback() {
        D3D11_TEXTURE2D_DESC td{};
        rt_tex->GetDesc(&td);
        td.BindFlags = 0;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> st;
        d3d->CreateTexture2D(&td, nullptr, &st);
        ctx->CopyResource(st.Get(), rt_tex.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        std::vector<uint8_t> out(static_cast<size_t>(kW) * kH * 4);
        if (SUCCEEDED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            for (uint32_t y = 0; y < kH; ++y)
                std::memcpy(out.data() + static_cast<size_t>(y) * kW * 4, static_cast<uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch, kW * 4);
            ctx->Unmap(st.Get(), 0);
        }
        return out;
    }
};

// Deterministic detailed backdrop: what a photo wallpaper or a video frame looks like to a blur.
std::vector<uint8_t> MakeBackdrop(uint32_t w, uint32_t h) {
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
    uint32_t seed = 12345;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            seed = seed * 1664525u + 1013904223u;
            const float fx = static_cast<float>(x) / w, fy = static_cast<float>(y) / h;
            const float stripe = ((x / 3 + y / 7) % 2) ? 0.18f : 0.0f;
            const float noise = static_cast<float>((seed >> 24) & 0xFF) / 255.0f * 0.12f;
            const float r = std::clamp(0.25f + 0.55f * fx + stripe + noise, 0.0f, 1.0f);
            const float g = std::clamp(0.20f + 0.45f * (0.5f + 0.5f * std::sin(fy * 9.0f)) + noise, 0.0f, 1.0f);
            const float b = std::clamp(0.70f - 0.40f * fy + stripe * 0.5f, 0.0f, 1.0f);
            uint8_t* p = px.data() + (static_cast<size_t>(y) * w + x) * 4;
            p[0] = static_cast<uint8_t>(b * 255.0f);
            p[1] = static_cast<uint8_t>(g * 255.0f);
            p[2] = static_cast<uint8_t>(r * 255.0f);
            p[3] = 255;
        }
    }
    return px;
}

std::vector<uint8_t> Quarter(const std::vector<uint8_t>& src, uint32_t w, uint32_t h) {
    const uint32_t qw = w / 4, qh = h / 4;
    std::vector<uint8_t> out(static_cast<size_t>(qw) * qh * 4);
    for (uint32_t y = 0; y < qh; ++y)
        for (uint32_t x = 0; x < qw; ++x)
            for (int c = 0; c < 4; ++c) {
                unsigned sum = 0;
                for (uint32_t dy = 0; dy < 4; ++dy)
                    for (uint32_t dx = 0; dx < 4; ++dx) sum += src[((static_cast<size_t>(y) * 4 + dy) * w + x * 4 + dx) * 4 + c];
                out[(static_cast<size_t>(y) * qw + x) * 4 + c] = static_cast<uint8_t>(sum / 16);
            }
    return out;
}

struct Stat { double p50 = 0, p95 = 0; };
Stat Pct(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    if (v.empty()) return {};
    return {v[v.size() / 2], v[std::min(v.size() - 1, v.size() * 95 / 100)]};
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    std::wstring dump, compare;
    bool frost = false;
    int soak = 0;
    bool no_shadow = false;
    bool shadow_cost = false;
    bool reuse_check = false;
    bool realistic = false;
    for (int i = 1; i < argc; ++i) {
        if (!wcscmp(argv[i], L"--dump") && i + 1 < argc) dump = argv[++i];
        else if (!wcscmp(argv[i], L"--compare") && i + 1 < argc) compare = argv[++i];
        else if (!wcscmp(argv[i], L"--frost")) frost = true;
        else if (!wcscmp(argv[i], L"--soak") && i + 1 < argc) soak = _wtoi(argv[++i]);
        else if (!wcscmp(argv[i], L"--no-shadow")) no_shadow = true; // control: isolates the drop-shadow cost
        else if (!wcscmp(argv[i], L"--shadow-cost")) shadow_cost = true;
        else if (!wcscmp(argv[i], L"--reuse-check")) reuse_check = true;
        else if (!wcscmp(argv[i], L"--realistic")) realistic = true; // soak: only the Dock and one hovered card resize
    }
    Gpu gpu;
    if (!gpu.Init()) {
        std::printf("GPU init failed\n");
        return 2;
    }
    const auto backdrop = MakeBackdrop(kW, kH);
    const auto quarter = Quarter(backdrop, kW, kH);
    auto sharp = gpu.Upload(kW, kH, backdrop);
    auto frost_bmp = gpu.Upload(kW / 4, kH / 4, quarter);

    model::BeautifySettings settings;
    if (frost) {
        settings.glass_frost = 58; // the heaviest built-in recipe
    }
    auto cfg = render::MakeTileGlassConfig(settings, 18.0f, false, false);
    auto dock_cfg = render::MakeTileGlassConfig(settings, 24.0f, false, false);
    if (no_shadow) cfg.enable_drop_shadow = dock_cfg.enable_drop_shadow = false;
    std::vector<D2D1_RECT_F> cards;
    for (int i = 0; i < 12; ++i) {
        const float x = 60.0f + static_cast<float>(i % 4) * 400.0f, y = 60.0f + static_cast<float>(i / 4) * 280.0f;
        cards.push_back(D2D1::RectF(x, y, x + 360.0f, y + 240.0f));
    }
    D2D1_RECT_F dock = D2D1::RectF(830.0f, 1340.0f, 1730.0f, 1416.0f);
    float light_x = -1.0f, light_y = -1.0f;

    render::TileLiquidGlassRenderer glass;
    D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    ComPtr<ID3D11Query> disjoint, t0, t1;
    gpu.d3d->CreateQuery(&qd, &disjoint);
    qd.Query = D3D11_QUERY_TIMESTAMP;
    gpu.d3d->CreateQuery(&qd, &t0);
    gpu.d3d->CreateQuery(&qd, &t1);

    auto frame = [&](bool with_glass, double& gpu_ms, double& rec_ms, double& submit_ms) {
        gpu.ctx->Begin(disjoint.Get());
        gpu.ctx->End(t0.Get());
        const auto a = std::chrono::steady_clock::now();
        gpu.dc->SetTarget(gpu.target.Get());
        gpu.dc->BeginDraw();
        gpu.dc->DrawBitmap(sharp.Get());
        if (with_glass) {
            glass.BeginFrame();
            for (const auto& r : cards)
                glass.DrawTile(gpu.factory.Get(), gpu.dc.Get(), sharp.Get(), kW, kH, kW, kH, 0.0f, 0.0f, 1.0f, r, cfg, 1.0f, true,
                               light_x, light_y, frost_bmp.Get(), kW / 4, kH / 4);
            glass.DrawTile(gpu.factory.Get(), gpu.dc.Get(), sharp.Get(), kW, kH, kW, kH, 0.0f, 0.0f, 1.0f, dock, dock_cfg, 1.0f,
                           true, -1.0f, -1.0f, frost_bmp.Get(), kW / 4, kH / 4);
            glass.EndFrame();
        }
        const auto b = std::chrono::steady_clock::now();
        if (const auto hr = gpu.dc->EndDraw(); FAILED(hr)) {
            std::fprintf(stderr, "glass frame failed: 0x%08lX\n", static_cast<unsigned long>(hr));
            std::exit(4);
        }
        const auto c = std::chrono::steady_clock::now();
        gpu.ctx->End(t1.Get());
        gpu.ctx->End(disjoint.Get());
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        while (gpu.ctx->GetData(disjoint.Get(), &dj, sizeof(dj), 0) == S_FALSE) {}
        UINT64 s = 0, e = 0;
        while (gpu.ctx->GetData(t0.Get(), &s, sizeof(s), 0) == S_FALSE) {}
        while (gpu.ctx->GetData(t1.Get(), &e, sizeof(e), 0) == S_FALSE) {}
        gpu_ms = dj.Disjoint ? -1.0 : static_cast<double>(e - s) * 1000.0 / static_cast<double>(dj.Frequency);
        rec_ms = std::chrono::duration<double, std::milli>(b - a).count();
        submit_ms = std::chrono::duration<double, std::milli>(c - b).count();
    };

    // --soak N: N frames whose cards keep moving and resizing (drag, Dock magnification, hover light),
    // reported in fixed windows so growth over time shows as a trend.
    // --shadow-cost: how long making one new shadow takes, split into texels and the bitmap upload.
    if (shadow_cost) {
        uint32_t rng = 7;
        std::vector<double> tex_us, up_us;
        std::vector<uint8_t> px;
        for (int i = 0; i < 400; ++i) {
            rng = rng * 1664525u + 1013904223u;
            const int w = 220 + static_cast<int>((rng >> 8) % 300), h = 160 + static_cast<int>((rng >> 16) % 200);
            int tw = 0, th = 0;
            const auto a = std::chrono::steady_clock::now();
            if (!render::BuildAmbientShadowAlpha(w, h, 36, 80, 56, tw, th, px)) return 4;
            const auto b = std::chrono::steady_clock::now();
            ComPtr<ID2D1Bitmap1> bmp;
            const auto bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                                                    D2D1::PixelFormat(DXGI_FORMAT_A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            if (FAILED(gpu.dc->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(tw), static_cast<UINT32>(th)),
                                             px.data(), static_cast<UINT32>(tw), &bp, &bmp))) return 4;
            const auto c = std::chrono::steady_clock::now();
            tex_us.push_back(std::chrono::duration<double, std::micro>(b - a).count());
            up_us.push_back(std::chrono::duration<double, std::micro>(c - b).count());
        }
        const Stat st = Pct(tex_us), su = Pct(up_us);
        std::printf("one new shadow: texels p50_us=%.0f p95_us=%.0f  CreateBitmap p50_us=%.0f p95_us=%.0f\n", st.p50, st.p95, su.p50, su.p95);
        return 0;
    }
    // --reuse-check: the fixed scene drawn fresh, then again after 2000 frames of random sizes have
    // filled the shadow pool with bitmaps holding older shadows; both frames must match byte for byte.
    if (reuse_check) {
        const auto fixed_cards = cards;
        const D2D1_RECT_F fixed_dock = dock;
        double g, r, s;
        frame(true, g, r, s);
        const auto fresh = gpu.Readback();
        uint32_t rng = 5;
        auto rnd = [&](float lo, float hi) {
            rng = rng * 1664525u + 1013904223u;
            return lo + (hi - lo) * static_cast<float>(rng >> 8) / 16777216.0f;
        };
        for (int f = 0; f < 2000; ++f) {
            for (auto& c : cards) {
                const float w = std::round(rnd(300.0f, 700.0f)), h = std::round(rnd(200.0f, 500.0f));
                const float x = std::round(rnd(0.0f, kW - w)), y = std::round(rnd(0.0f, 1300.0f - h));
                c = D2D1::RectF(x, y, x + w, y + h);
            }
            frame(true, g, r, s);
        }
        cards = fixed_cards;
        dock = fixed_dock;
        frame(true, g, r, s);
        const auto again = gpu.Readback();
        size_t differ = 0;
        for (size_t i = 0; i < fresh.size(); ++i) differ += fresh[i] != again[i];
        std::printf("reuse-check: differing_bytes=%zu\n", differ);
        return differ ? 4 : 0;
    }
    if (soak > 0) {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> ad;
        ComPtr<IDXGIAdapter3> ad3;
        gpu.d3d.As(&dxgi);
        if (dxgi) dxgi->GetAdapter(&ad);
        if (ad) ad.As(&ad3);
        uint32_t rng = 99;
        auto rnd = [&](float lo, float hi) {
            rng = rng * 1664525u + 1013904223u;
            return lo + (hi - lo) * static_cast<float>(rng >> 8) / 16777216.0f;
        };
        const int window = realistic ? 5000 : 1000;
        std::printf("soak frames=%d (window = %d frames)\n", soak, window);
        std::printf("%8s %9s %9s %9s %9s %10s %10s %8s %6s\n", "frame", "gpu_p50", "gpu_p95", "cpu_p50", "cpu_p95", "private_MB",
                    "vram_MB", "handles", "slots");
        std::vector<double> gw, cw;
        const auto fixed_cards = cards;
        for (int f = 1; f <= soak; ++f) {
            if (realistic) {
                // Dock magnification sweeps (a new pill width every frame) and one card hover-expands.
                const float t = static_cast<float>(f % 240) / 240.0f;
                const float dw = std::round(900.0f + 300.0f * std::sin(t * 6.2831853f));
                dock = D2D1::RectF((kW - dw) * 0.5f, 1340.0f, (kW + dw) * 0.5f, 1416.0f);
                cards = fixed_cards;
                const float grow = std::round(20.0f * std::sin(static_cast<float>(f % 60) / 60.0f * 3.14159265f));
                cards[5] = D2D1::RectF(fixed_cards[5].left - grow, fixed_cards[5].top - grow * 0.66f,
                                       fixed_cards[5].right + grow, fixed_cards[5].bottom + grow * 0.66f);
                light_x = rnd(0.0f, 1.0f);
                light_y = rnd(0.0f, 1.0f);
                double g, r, s;
                frame(true, g, r, s);
                if (g >= 0) gw.push_back(g);
                cw.push_back(r + s);
                if (f % window == 0) {
                    PROCESS_MEMORY_COUNTERS_EX pm{};
                    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm));
                    DWORD handles = 0;
                    GetProcessHandleCount(GetCurrentProcess(), &handles);
                    DXGI_QUERY_VIDEO_MEMORY_INFO vm{};
                    if (ad3) ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vm);
                    const Stat sg = Pct(gw), sc = Pct(cw);
                    std::printf("%8d %9.3f %9.3f %9.3f %9.3f %10.1f %10.1f %8lu %6zu\n", f, sg.p50, sg.p95, sc.p50, sc.p95,
                                pm.PrivateUsage / 1048576.0, vm.CurrentUsage / 1048576.0, handles, glass.EffectSlotCount());
                    std::fflush(stdout);
                    gw.clear();
                    cw.clear();
                }
                continue;
            }
            for (size_t i = 0; i < cards.size(); ++i) {
                const float w = std::round(rnd(220.0f, 520.0f)), h = std::round(rnd(160.0f, 360.0f));
                const float x = std::round(rnd(0.0f, static_cast<float>(kW) - w)), y = std::round(rnd(0.0f, 1300.0f - h));
                cards[i] = D2D1::RectF(x + rnd(0.0f, 1.0f), y + rnd(0.0f, 1.0f), x + w, y + h); // sub-pixel drags
            }
            const float dw = std::round(rnd(700.0f, 1300.0f));
            dock = D2D1::RectF((kW - dw) * 0.5f, 1340.0f - rnd(0.0f, 30.0f), (kW + dw) * 0.5f, 1416.0f);
            light_x = (f % 3 == 0) ? -1.0f : rnd(0.0f, 1.0f);
            light_y = (f % 3 == 0) ? -1.0f : rnd(0.0f, 1.0f);
            double g, r, s;
            frame(true, g, r, s);
            if (g >= 0) gw.push_back(g);
            cw.push_back(r + s);
            if (f % window == 0) {
                PROCESS_MEMORY_COUNTERS_EX pm{};
                GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm));
                DWORD handles = 0;
                GetProcessHandleCount(GetCurrentProcess(), &handles);
                DXGI_QUERY_VIDEO_MEMORY_INFO vm{};
                if (ad3) ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vm);
                const Stat sg = Pct(gw), sc = Pct(cw);
                std::printf("%8d %9.3f %9.3f %9.3f %9.3f %10.1f %10.1f %8lu %6zu\n", f, sg.p50, sg.p95, sc.p50, sc.p95,
                            pm.PrivateUsage / 1048576.0, vm.CurrentUsage / 1048576.0, handles, glass.EffectSlotCount());
                std::fflush(stdout);
                gw.clear();
                cw.clear();
            }
        }
        return 0;
    }

    for (int i = 0; i < 20; ++i) {
        double g, r, s;
        frame(true, g, r, s);
        frame(false, g, r, s);
    }
    std::vector<double> g_base, g_glass, rec, sub;
    for (int i = 0; i < 200; ++i) {
        double g, r, s;
        frame(false, g, r, s);
        if (g >= 0) g_base.push_back(g);
        frame(true, g, r, s);
        if (g >= 0) g_glass.push_back(g);
        rec.push_back(r);
        sub.push_back(s);
    }
    const Stat sb = Pct(g_base), sg = Pct(g_glass), sr = Pct(rec), ss = Pct(sub);
    std::printf("adapter=%ls recipe=%s cards=12+dock glass_px=%.0f\n", gpu.adapter.c_str(), frost ? "frost" : "default",
                12.0 * 360 * 240 + 900.0 * 76);
    std::printf("gpu backdrop-only p50_ms=%.3f p95_ms=%.3f\n", sb.p50, sb.p95);
    std::printf("gpu with-glass    p50_ms=%.3f p95_ms=%.3f  -> glass p50_ms=%.3f\n", sg.p50, sg.p95, sg.p50 - sb.p50);
    std::printf("cpu record(DrawTile x13) p50_ms=%.3f p95_ms=%.3f  submit(EndDraw) p50_ms=%.3f p95_ms=%.3f\n", sr.p50, sr.p95, ss.p50,
                ss.p95);

    // Final frame pixels for before/after comparison.
    double g, r, s;
    frame(true, g, r, s);
    const auto px = gpu.Readback();
    if (!dump.empty()) {
        std::ofstream(dump, std::ios::binary).write(reinterpret_cast<const char*>(px.data()), static_cast<std::streamsize>(px.size()));
        std::printf("dumped %zu bytes\n", px.size());
    }
    if (!compare.empty()) {
        std::ifstream f(compare, std::ios::binary);
        std::vector<uint8_t> ref((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (ref.size() != px.size()) {
            std::printf("compare: size mismatch\n");
            return 3;
        }
        size_t differ = 0;
        int max_diff = 0;
        for (size_t i = 0; i < px.size(); ++i) {
            const int d = std::abs(static_cast<int>(px[i]) - static_cast<int>(ref[i]));
            if (d) ++differ;
            max_diff = std::max(max_diff, d);
        }
        std::printf("compare: differing_bytes=%zu max_channel_diff=%d\n", differ, max_diff);
    }
    return 0;
}
