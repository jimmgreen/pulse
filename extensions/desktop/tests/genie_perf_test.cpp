// genie_perf_test.cpp - Same-condition benchmark, visual verification & regression test
// for DockGenieAnimator and CaptureWindowSnapshotForDock.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwmapi.h>
#include <dxgi1_4.h>
#include <psapi.h>
#include <wrl/client.h>

#include "host/render/dock_genie.h"
#include "dock_snapshot_cache_checks.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
using namespace pulse::desktop::render;

double NowMs() noexcept {
    static const LARGE_INTEGER freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return freq.QuadPart > 0
        ? (static_cast<double>(t.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart))
        : static_cast<double>(GetTickCount64());
}

struct StatsSummary {
    double min_v = 0.0;
    double p50 = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
    double max_v = 0.0;
    double mean = 0.0;
};

StatsSummary ComputeStats(std::vector<double> vals) {
    StatsSummary s{};
    if (vals.empty()) return s;
    std::sort(vals.begin(), vals.end());
    auto pct = [&](double q) {
        const double idx = q * static_cast<double>(vals.size() - 1);
        const size_t lo = static_cast<size_t>(std::floor(idx));
        const size_t hi = std::min(vals.size() - 1, lo + 1);
        const double frac = idx - static_cast<double>(lo);
        return vals[lo] + (vals[hi] - vals[lo]) * frac;
    };
    s.min_v = vals.front();
    s.p50 = pct(0.50);
    s.p95 = pct(0.95);
    s.p99 = pct(0.99);
    s.max_v = vals.back();
    s.mean = std::accumulate(vals.begin(), vals.end(), 0.0) / static_cast<double>(vals.size());
    return s;
}

double QueryProcessPrivateMb() noexcept {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        return 0.0;
    }
    return static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
}

double QueryProcessWorkingSetMb() noexcept {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        return 0.0;
    }
    return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
}

struct VramQuerier {
    ComPtr<IDXGIAdapter3> adapter;
    std::wstring desc;
    double dedicated_mb = 0.0;

    void Init() {
        ComPtr<IDXGIFactory4> fac;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))) || !fac) return;
        ComPtr<IDXGIAdapter1> ad;
        for (UINT i = 0; fac->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 d{};
            ad->GetDesc1(&d);
            if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
                ad.Reset();
                continue;
            }
            if (SUCCEEDED(ad.As(&adapter)) && adapter) {
                desc = d.Description;
                dedicated_mb = static_cast<double>(d.DedicatedVideoMemory) / (1024.0 * 1024.0);
                break;
            }
            ad.Reset();
        }
    }

    double CurrentVramMb() const noexcept {
        if (!adapter) return -1.0;
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) return -1.0;
        return static_cast<double>(info.CurrentUsage) / (1024.0 * 1024.0);
    }
};

double ProcessCpuTimeMs() noexcept {
    FILETIME ct{}, et{}, kt{}, ut{};
    if (!GetProcessTimes(GetCurrentProcess(), &ct, &et, &kt, &ut)) return 0.0;
    ULARGE_INTEGER k{}, u{};
    k.LowPart = kt.dwLowDateTime;
    k.HighPart = kt.dwHighDateTime;
    u.LowPart = ut.dwLowDateTime;
    u.HighPart = ut.dwHighDateTime;
    return static_cast<double>(k.QuadPart + u.QuadPart) / 10000.0;
}

bool WriteBmp32(const std::filesystem::path& path, const std::vector<uint32_t>& bgra, int w, int h) {
    if (w <= 0 || h <= 0 || bgra.size() != static_cast<size_t>(w) * static_cast<size_t>(h)) return false;
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    const uint32_t img_bytes = static_cast<uint32_t>(w * h * 4);
    BITMAPFILEHEADER bfh{};
    bfh.bfType = 0x4D42;
    bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    bfh.bfSize = bfh.bfOffBits + img_bytes;
    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = w;
    bih.biHeight = -h;
    bih.biPlanes = 1;
    bih.biBitCount = 32;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = img_bytes;
    out.write(reinterpret_cast<const char*>(&bfh), sizeof(bfh));
    out.write(reinterpret_cast<const char*>(&bih), sizeof(bih));
    out.write(reinterpret_cast<const char*>(bgra.data()), static_cast<std::streamsize>(img_bytes));
    return out.good();
}

// Composite premultiplied BGRA over a rich dark desktop wallpaper gradient so screenshots show alpha/AA clearly.
std::vector<uint32_t> CompositeOverBackdrop(const std::vector<uint32_t>& fg, int w, int h) {
    std::vector<uint32_t> out(static_cast<size_t>(w) * static_cast<size_t>(h));
    for (int y = 0; y < h; ++y) {
        const float fy = static_cast<float>(y) / static_cast<float>(std::max(1, h - 1));
        for (int x = 0; x < w; ++x) {
            const float fx = static_cast<float>(x) / static_cast<float>(std::max(1, w - 1));
            const uint32_t bg_r = static_cast<uint32_t>(20.0f + 36.0f * fx + 24.0f * (1.0f - fy));
            const uint32_t bg_g = static_cast<uint32_t>(28.0f + 42.0f * (1.0f - fx) + 30.0f * fy);
            const uint32_t bg_b = static_cast<uint32_t>(56.0f + 68.0f * fx + 35.0f * fy);
            const uint32_t p = fg[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)];
            const uint32_t a = (p >> 24) & 0xFFu;
            const uint32_t inv_a = 255u - a;
            const uint32_t pr = (p >> 16) & 0xFFu;
            const uint32_t pg = (p >> 8) & 0xFFu;
            const uint32_t pb = p & 0xFFu;
            const uint32_t r = std::min(255u, pr + (bg_r * inv_a) / 255u);
            const uint32_t g = std::min(255u, pg + (bg_g * inv_a) / 255u);
            const uint32_t b = std::min(255u, pb + (bg_b * inv_a) / 255u);
            out[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] =
                0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    return out;
}

DockWindowSnapshot MakeRichSyntheticSnapshot(int w, int h, RECT rect) {
    DockWindowSnapshot snap{};
    snap.width = w;
    snap.height = h;
    snap.screen_rect = rect;
    snap.pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
    for (int y = 0; y < h; ++y) {
        const bool title = y < 44;
        const bool toolbar = y >= 44 && y < 96;
        for (int x = 0; x < w; ++x) {
            uint32_t c = 0xFFF3F6FAu;
            if (title) {
                // Dark title bar with macOS/Win style controls
                const int r = 34 + (x * 16) / std::max(1, w);
                const int g = 40 + (x * 18) / std::max(1, w);
                const int b = 56 + (x * 24) / std::max(1, w);
                c = 0xFF000000u | (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
                if (y >= 14 && y <= 28 && x >= 18 && x <= 32) c = 0xFFFF5F57u;
                else if (y >= 14 && y <= 28 && x >= 42 && x <= 56) c = 0xFFFEBC2Eu;
                else if (y >= 14 && y <= 28 && x >= 66 && x <= 80) c = 0xFF28C840u;
            } else if (toolbar) {
                c = 0xFFE6ECF4u;
            } else if (x < w / 5) {
                // Sidebar
                c = ((y / 38) % 2 == 0) ? 0xFFEAEFF6u : 0xFFE1E8F2u;
                if (y >= 120 && y < 152 && x >= 16 && x < w / 5 - 16) c = 0xFF3A7BD5u;
            } else {
                // Content rows + crisp high-frequency lines to stress mipmaps & AA
                const int row = (y - 96) / 28;
                const bool stripe = (row % 2 == 0);
                c = stripe ? 0xFFFAFBFD : 0xFFF0F4F9u;
                if (((y - 96) % 28) >= 10 && ((y - 96) % 28) <= 13 && (x % 160) < 110 && x > w / 5 + 24) {
                    c = 0xFF2B3442u;
                }
                if (x > w * 3 / 4 && y > h / 2 && ((x / 3 + y / 3) & 1)) {
                    c = 0xFFCBD6E6u;
                }
            }
            snap.pixels[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] = c;
        }
    }
    return snap;
}

// Real GDI-painted test window for benchmarking CaptureWindowSnapshotForDock.
LRESULT CALLBACK BenchWindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        HBRUSH bg = CreateSolidBrush(RGB(242, 246, 252));
        FillRect(dc, &rc, bg);
        DeleteObject(bg);
        RECT top{0, 0, w, 52};
        HBRUSH hdr = CreateSolidBrush(RGB(38, 48, 68));
        FillRect(dc, &top, hdr);
        DeleteObject(hdr);
        RECT side{0, 52, std::max(180, w / 5), h};
        HBRUSH sb = CreateSolidBrush(RGB(224, 232, 244));
        FillRect(dc, &side, sb);
        DeleteObject(sb);
        HBRUSH accent = CreateSolidBrush(RGB(58, 123, 213));
        for (int i = 0; i < 12; ++i) {
            RECT card{side.right + 32 + (i % 4) * 220, 88 + (i / 4) * 180,
                      side.right + 216 + (i % 4) * 220, 230 + (i / 4) * 180};
            if (card.right < w && card.bottom < h) {
                FillRect(dc, &card, accent);
            }
        }
        DeleteObject(accent);
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

constexpr UINT kMsgEndTestMenu = WM_APP + 10;

LRESULT CALLBACK CaptureGuardTestWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    } else if (msg == kMsgEndTestMenu || (msg == WM_TIMER && wp == 1)) {
        EndMenu();
        PostMessageW(hwnd, WM_NULL, 0, 0);
        return 0;
    } else if (msg == WM_PRINT || msg == WM_PRINTCLIENT) {
        if (auto* cnt = reinterpret_cast<std::atomic<int>*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
            cnt->fetch_add(1, std::memory_order_relaxed);
        }
    } else if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        HBRUSH bg = CreateSolidBrush(RGB(230, 236, 245));
        FillRect(dc, &rc, bg);
        DeleteObject(bg);
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

HWND CreateBenchWindow(HINSTANCE hinst, const wchar_t* cls_name, int x, int y, int w, int h) {
    WNDCLASSEXW wc{sizeof(wc)};
    if (!GetClassInfoExW(hinst, cls_name, &wc)) {
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &BenchWindowProc;
        wc.hInstance = hinst;
        wc.lpszClassName = cls_name;
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        RegisterClassExW(&wc);
    }
    HWND hw = CreateWindowExW(WS_EX_APPWINDOW, cls_name, L"PulseGenieBenchTarget",
                              WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                              x, y, w, h, nullptr, nullptr, hinst, nullptr);
    if (hw) {
        ShowWindow(hw, SW_SHOWNOACTIVATE);
        UpdateWindow(hw);
        for (int i = 0; i < 6; ++i) {
            MSG m{};
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
            Sleep(10);
        }
    }
    return hw;
}

struct PlaybackMetrics {
    int frames_submitted = 0;
    int unstalled_intervals = 0;
    double elapsed_ms = 0.0;
    double target_period_ms = 1000.0 / 60.0;
    double effective_fps = 0.0;
    double unstalled_p50_ms = 0.0;
    StatsSummary dt_ms{};
    StatsSummary draw_ms{};
    int drops_over_20ms = 0;
    int double_submits_under_6ms = 0;
    double cpu_total_pct = 0.0;      // Process CPU% across all logical cores
    double cpu_one_core_pct = 0.0;   // CPU time / wall time * 100
    double peak_private_mb = 0.0;
    double peak_vram_mb = 0.0;
    double post_vram_mb = 0.0;
    bool completed = false;
};

constexpr UINT kMsgBenchVsync = WM_APP + 101;

PlaybackMetrics RunPlaybackScenario(DockGenieAnimator& genie,
                                    const DockWindowSnapshot& snap,
                                    RECT win_rect,
                                    RECT dock_rect,
                                    bool reverse,
                                    bool enable_host_vsync,
                                    bool inject_ui_stalls,
                                    VramQuerier& vram) {
    PlaybackMetrics pm{};
    std::vector<double> submit_times;
    std::vector<double> draw_durs;
    submit_times.reserve(64);
    draw_durs.reserve(64);

    // Host dummy window receiving VSync posts (mirrors host_main.cpp StartVsyncClockThread).
    HINSTANCE hinst = GetModuleHandleW(nullptr);
    static const wchar_t* kHostCls = L"PulseGenieBenchHostWnd";
    WNDCLASSEXW wc{sizeof(wc)};
    if (!GetClassInfoExW(hinst, kHostCls, &wc)) {
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = hinst;
        wc.lpszClassName = kHostCls;
        RegisterClassExW(&wc);
    }
    HWND host_wnd = CreateWindowExW(0, kHostCls, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, hinst, nullptr);

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const double ncores = static_cast<double>(std::max<DWORD>(1, si.dwNumberOfProcessors));

    std::atomic<bool> stop_vsync{false};
    std::atomic<bool> frame_pending{false};
    std::thread vsync_thread;

    bool done_flag = false;
    const double cpu0 = ProcessCpuTimeMs();
    const double t_start = NowMs();

    const bool started = genie.Start(snap, win_rect, dock_rect, reverse, DockMinimizeEffect::Genie,
                                     [&] { done_flag = true; }, 0);
    if (!started) {
        if (host_wnd) DestroyWindow(host_wnd);
        return pm;
    }

    const double t_frame0 = NowMs();
    submit_times.push_back(t_frame0);
    pm.peak_private_mb = std::max(pm.peak_private_mb, QueryProcessPrivateMb());
    pm.peak_vram_mb = std::max(pm.peak_vram_mb, vram.CurrentVramMb());

    if (enable_host_vsync && host_wnd) {
        vsync_thread = std::thread([&]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            while (!stop_vsync.load(std::memory_order_relaxed)) {
                if (FAILED(DwmFlush())) Sleep(8);
                if (stop_vsync.load(std::memory_order_relaxed)) break;
                if (!frame_pending.exchange(true, std::memory_order_acq_rel)) {
                    PostMessageW(host_wnd, kMsgBenchVsync, 0, 0);
                }
            }
        });
    }

    // Stall injection schedule matching real host_main.cpp bursts (RefreshLiquidDockBar / DesktopRenderer repaint)
    const double stall_at_ms[] = {28.0, 145.0, 275.0, 380.0};
    const DWORD stall_dur_ms[] = {32, 28, 30, 22};
    size_t next_stall = 0;

    const double deadline = t_start + 2200.0;
    const HWND overlay_hwnd = genie.OverlayHandle();
    while (genie.IsActive() && NowMs() < deadline) {
        if (inject_ui_stalls && next_stall < std::size(stall_at_ms)) {
            if ((NowMs() - t_start) >= stall_at_ms[next_stall]) {
                Sleep(stall_dur_ms[next_stall]);
                ++next_stall;
            }
        }
        MSG msg{};
        bool got_any = false;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            got_any = true;
            if (msg.hwnd == host_wnd && msg.message == kMsgBenchVsync) {
                frame_pending.store(false, std::memory_order_release);
                const double d0 = NowMs();
                genie.Tick(d0);
#ifndef PULSE_GENIE_HAS_TELEMETRY
                const double d1 = NowMs();
                submit_times.push_back(d1);
                draw_durs.push_back(d1 - d0);
#endif
                pm.peak_private_mb = std::max(pm.peak_private_mb, QueryProcessPrivateMb());
                pm.peak_vram_mb = std::max(pm.peak_vram_mb, vram.CurrentVramMb());
            } else {
                const bool is_overlay_timer = (overlay_hwnd && msg.hwnd == overlay_hwnd && msg.message == WM_TIMER);
#ifndef PULSE_GENIE_HAS_TELEMETRY
                const double d0 = is_overlay_timer ? NowMs() : 0.0;
#endif
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
                if (is_overlay_timer) {
#ifndef PULSE_GENIE_HAS_TELEMETRY
                    const double d1 = NowMs();
                    submit_times.push_back(d1);
                    draw_durs.push_back(d1 - d0);
#endif
                    pm.peak_private_mb = std::max(pm.peak_private_mb, QueryProcessPrivateMb());
                    pm.peak_vram_mb = std::max(pm.peak_vram_mb, vram.CurrentVramMb());
                }
            }
        }
        if (!got_any && genie.IsActive()) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 4, QS_ALLINPUT);
        }
    }

    stop_vsync.store(true, std::memory_order_relaxed);
    if (vsync_thread.joinable()) vsync_thread.join();
    if (host_wnd) DestroyWindow(host_wnd);

    const double t_end = NowMs();
    const double cpu1 = ProcessCpuTimeMs();

    pm.completed = !genie.IsActive() && done_flag;
    pm.elapsed_ms = t_end - t_start;
    const double cpu_delta = std::max(0.0, cpu1 - cpu0);
    pm.cpu_one_core_pct = (pm.elapsed_ms > 1.0) ? (cpu_delta / pm.elapsed_ms * 100.0) : 0.0;
    pm.cpu_total_pct = pm.cpu_one_core_pct / ncores;

    // Wait one DWM tick so released swapchain VRAM settles before querying post-animation VRAM.
    DwmFlush();
    Sleep(16);
    pm.post_vram_mb = vram.CurrentVramMb();

#ifdef PULSE_GENIE_HAS_TELEMETRY
    const auto tel = genie.LastTelemetry();
    submit_times = tel.present_timestamps_ms;
    draw_durs = tel.draw_present_ms;
    if (tel.anim_duration_ms > 1.0) {
        pm.elapsed_ms = tel.anim_duration_ms;
    }
    if (tel.frame_period_ms > 0.0) {
        pm.target_period_ms = tel.frame_period_ms;
    }
#endif

    const double drop_thresh_ms = (pm.target_period_ms >= 15.0) ? 20.5 : (pm.target_period_ms * 1.45);
    const double dbl_thresh_ms = std::min(6.0, pm.target_period_ms * 0.40);

    pm.frames_submitted = static_cast<int>(submit_times.size());
    std::vector<double> dts;
    std::vector<double> unstalled_dts;
    for (size_t i = 1; i < submit_times.size(); ++i) {
        const double dt = submit_times[i] - submit_times[i - 1];
        dts.push_back(dt);
        if (i < draw_durs.size() && draw_durs[i] < pm.target_period_ms * 0.5) {
            unstalled_dts.push_back(dt);
        }
        if (dt > drop_thresh_ms) ++pm.drops_over_20ms;
        if (dt < dbl_thresh_ms) ++pm.double_submits_under_6ms;
    }
    pm.unstalled_intervals = static_cast<int>(unstalled_dts.size());
    if (!unstalled_dts.empty()) {
        pm.unstalled_p50_ms = ComputeStats(unstalled_dts).p50;
    }
    pm.dt_ms = ComputeStats(dts);
    pm.draw_ms = ComputeStats(draw_durs);
    if (submit_times.size() >= 2) {
        const double span_s = (submit_times.back() - submit_times.front()) / 1000.0;
        pm.effective_fps = (span_s > 0.01) ? (static_cast<double>(submit_times.size() - 1) / span_s) : 0.0;
    }
    return pm;
}

void PrintPlayback(const char* tag, const PlaybackMetrics& pm) {
    std::printf(
        "  %-28s done=%d frames=%2d wall=%.1fms fps=%5.1f | dt(ms) p50=%.2f p95=%.2f p99=%.2f max=%.2f (drops>20.5ms=%d dbl<6ms=%d) | draw(ms) p50=%.2f p95=%.2f max=%.2f | cpu=%.1f%%(1core=%.1f%%) | ram_pk=%.1fMB vram_pk=%.1fMB vram_post=%.1fMB\n",
        tag, pm.completed ? 1 : 0, pm.frames_submitted, pm.elapsed_ms, pm.effective_fps,
        pm.dt_ms.p50, pm.dt_ms.p95, pm.dt_ms.p99, pm.dt_ms.max_v,
        pm.drops_over_20ms, pm.double_submits_under_6ms,
        pm.draw_ms.p50, pm.draw_ms.p95, pm.draw_ms.max_v,
        pm.cpu_total_pct, pm.cpu_one_core_pct,
        pm.peak_private_mb, pm.peak_vram_mb, pm.post_vram_mb);
}

int RunVisualDumpAndRegression(const std::filesystem::path& dump_dir) {
    int fails = 0;
    auto check = [&](bool ok, const char* msg) {
        if (ok) {
            std::printf("[PASS] %s\n", msg);
        } else {
            std::printf("[FAIL] %s\n", msg);
            ++fails;
        }
    };

    DockGenieAnimator genie{};
    const RECT win_rc{220, 70, 1380, 740};
    const RECT dock_rc{768, 886, 832, 950};
    auto snap = MakeRichSyntheticSnapshot(1160, 670, win_rc);

    std::vector<uint32_t> fr;
    // 1) Round 8px corners at p=0.00
    if (genie.RenderPreviewFrame(snap, 1600, 960, win_rc, dock_rc, 0.0f, DockMinimizeEffect::Genie, fr, 0)) {
        const uint32_t corner = fr[static_cast<size_t>(70) * 1600 + 220];
        const uint32_t inside = fr[static_cast<size_t>(84) * 1600 + 234];
        check((corner >> 24) < 40u && (inside >> 24) > 230u, "Genie p=0.00: crisp 8px rounded corners");
        if (!dump_dir.empty()) {
            WriteBmp32(dump_dir / "genie_p000.bmp", CompositeOverBackdrop(fr, 1600, 960), 1600, 960);
        }
    } else {
        check(false, "Genie p=0.00 render succeeded");
    }

    // 2) Mid-animation Genie funnel frames (25%, 55%, 80%) — verify curved narrowing & non-empty funnel
    for (float p : {0.25f, 0.55f, 0.80f}) {
        if (genie.RenderPreviewFrame(snap, 1600, 960, win_rc, dock_rc, p, DockMinimizeEffect::Genie, fr, 0)) {
            int top_w = 0, bot_w = 0;
            int min_y = 960, max_y = -1;
            for (int y = 0; y < 960; ++y) {
                int lx = 1600, rx = -1;
                for (int x = 0; x < 1600; ++x) {
                    if ((fr[static_cast<size_t>(y) * 1600 + x] >> 24) > 32u) {
                        lx = std::min(lx, x);
                        rx = std::max(rx, x);
                    }
                }
                if (rx >= lx) {
                    min_y = std::min(min_y, y);
                    max_y = std::max(max_y, y);
                }
            }
            auto span_at = [&](int y) {
                if (y < 0 || y >= 960) return 0;
                int lx = 1600, rx = -1;
                for (int x = 0; x < 1600; ++x) {
                    if ((fr[static_cast<size_t>(y) * 1600 + x] >> 24) > 32u) {
                        lx = std::min(lx, x);
                        rx = std::max(rx, x);
                    }
                }
                return (rx >= lx) ? (rx - lx + 1) : 0;
            };
            top_w = span_at(min_y + (max_y - min_y) / 6);
            bot_w = span_at(max_y - (max_y - min_y) / 8);
            char msg[160];
            std::snprintf(msg, sizeof(msg), "Genie p=%.2f: valid funnel silhouette (y=%d..%d, top_w=%d > bot_w=%d)",
                          p, min_y, max_y, top_w, bot_w);
            check(max_y > min_y + 20 && top_w > bot_w && bot_w > 20, msg);
            if (!dump_dir.empty()) {
                char fn[64];
                std::snprintf(fn, sizeof(fn), "genie_p%03d.bmp", static_cast<int>(p * 100.0f + 0.5f));
                WriteBmp32(dump_dir / fn, CompositeOverBackdrop(fr, 1600, 960), 1600, 960);
            }
        } else {
            check(false, "Genie mid-frame render succeeded");
        }
    }

    // 3) Absorb into icon at p=0.97
    if (genie.RenderPreviewFrame(snap, 1600, 960, win_rc, dock_rc, 0.97f, DockMinimizeEffect::Genie, fr, 0)) {
        uint32_t max_a = 0;
        bool outside = false;
        for (int y = 0; y < 960; ++y) {
            for (int x = 0; x < 1600; ++x) {
                const uint32_t a = fr[static_cast<size_t>(y) * 1600 + x] >> 24;
                max_a = std::max(max_a, a);
                if (a > 8u && (x < 756 || x > 844 || y < 874 || y > 960)) outside = true;
            }
        }
        check(!outside && max_a < 95u, "Genie p=0.97: fully absorbed inside dock icon rect & nearly faded");
        if (!dump_dir.empty()) {
            WriteBmp32(dump_dir / "genie_p097.bmp", CompositeOverBackdrop(fr, 1600, 960), 1600, 960);
        }
    } else {
        check(false, "Genie p=0.97 render succeeded");
    }

    // 4) Left & Right edge Genie + Scale sanity
    const RECT dock_left{12, 448, 76, 512};
    const RECT dock_right{1524, 448, 1588, 512};
    bool ok_left = genie.RenderPreviewFrame(snap, 1600, 960, win_rc, dock_left, 0.50f, DockMinimizeEffect::Genie, fr, 1);
    if (ok_left && !dump_dir.empty()) {
        WriteBmp32(dump_dir / "genie_left_p050.bmp", CompositeOverBackdrop(fr, 1600, 960), 1600, 960);
    }
    bool ok_right = genie.RenderPreviewFrame(snap, 1600, 960, win_rc, dock_right, 0.50f, DockMinimizeEffect::Genie, fr, 2);
    if (ok_right && !dump_dir.empty()) {
        WriteBmp32(dump_dir / "genie_right_p050.bmp", CompositeOverBackdrop(fr, 1600, 960), 1600, 960);
    }
    bool ok_scale = genie.RenderPreviewFrame(snap, 1600, 960, win_rc, dock_rc, 0.50f, DockMinimizeEffect::Scale, fr, 0);
    if (ok_scale && !dump_dir.empty()) {
        WriteBmp32(dump_dir / "scale_p050.bmp", CompositeOverBackdrop(fr, 1600, 960), 1600, 960);
    }
    check(ok_left && ok_right && ok_scale, "Genie Left/Right edge and Scale preview frames render cleanly");

    genie.Shutdown();
    return fails;
}

int RunFunctionalAndPerfRegression(VramQuerier& vram) {
    int fails = 0;
    auto check = [&](bool ok, const char* msg) {
        if (ok) {
            std::printf("[PASS] %s\n", msg);
        } else {
            std::printf("[FAIL] %s\n", msg);
            ++fails;
        }
    };

    HINSTANCE hinst = GetModuleHandleW(nullptr);

    // 1) Window capture regression: valid dimensions <= max_long_edge, opaque alpha, non-black pixels.
    {
        HWND target = CreateBenchWindow(hinst, L"PulseGenieRegCap", 80, 50, 1600, 960);
        DockWindowSnapshot cap{};
        const bool ok = target && CaptureWindowSnapshotForDock(
            target, cap, 1280, WindowCaptureMode::PreferScreenFallbackPrint);
        bool alpha_ok = ok && cap.Valid() && std::max(cap.width, cap.height) <= 1280;
        if (alpha_ok) {
            for (size_t i = 0; i < cap.pixels.size(); i += 997) {
                if ((cap.pixels[i] >> 24) != 0xFFu) { alpha_ok = false; break; }
            }
        }
        check(alpha_ok, "CaptureWindowSnapshotForDock produces downscaled opaque BGRA snapshot <= 1280px");
        if (target) DestroyWindow(target);
    }

    // 1b) Modal menu and popup-class policy predicates.
    {
        const bool flags_ok =
            IsGuiThreadInModalMenuOrMoveSize(GUI_INMENUMODE) &&
            IsGuiThreadInModalMenuOrMoveSize(GUI_POPUPMENUMODE) &&
            IsGuiThreadInModalMenuOrMoveSize(GUI_SYSTEMMENUMODE) &&
            IsGuiThreadInModalMenuOrMoveSize(GUI_INMOVESIZE) &&
            !IsGuiThreadInModalMenuOrMoveSize(0) &&
            !IsGuiThreadInModalMenuOrMoveSize(GUI_CARETBLINKING);
        const bool cls_ok =
            IsPopupMenuWindowClass(L"#32768") &&
            IsPopupMenuWindowClass(L"DropDown") &&
            IsPopupMenuWindowClass(L"dropdown") &&
            !IsPopupMenuWindowClass(L"EVERYTHING") &&
            !IsPopupMenuWindowClass(L"CabinetWClass") &&
            !IsPopupMenuWindowClass(L"tooltips_class32") &&
            !IsPopupMenuWindowClass(L"");
        check(flags_ok && cls_ok,
              "Modal menu flags and popup menu window class predicates classify cleanly");
    }

    // 1c) Blocked UI thread under screen-edge PrintWindow fallback must fail fast without sending WM_PRINT.
    {
        const wchar_t* const kTargetCls = L"PulseGenieBlockedTargetCls";
        WNDCLASSEXW wc_t{sizeof(wc_t)};
        wc_t.lpfnWndProc = &CaptureGuardTestWndProc;
        wc_t.hInstance = hinst;
        wc_t.lpszClassName = kTargetCls;
        wc_t.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        RegisterClassExW(&wc_t);

        std::atomic<int> wm_print_count{0};
        std::atomic<HWND> blocked_hwnd{nullptr};
        HANDLE ready_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE release_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);

        std::thread worker([&]() {
            const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
            HWND target = CreateWindowExW(
                WS_EX_APPWINDOW, kTargetCls, L"PulseBlockedTarget",
                WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                vx - 40, 120, 240, 180, nullptr, nullptr, hinst, &wm_print_count);
            if (target) {
                ShowWindow(target, SW_SHOWNOACTIVATE);
                UpdateWindow(target);
            }
            MSG m{};
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
            blocked_hwnd.store(target, std::memory_order_release);
            if (ready_ev) SetEvent(ready_ev);
            if (release_ev) WaitForSingleObject(release_ev, 1500);
            if (target) DestroyWindow(target);
        });

        if (ready_ev) WaitForSingleObject(ready_ev, 2000);
        HWND target = blocked_hwnd.load(std::memory_order_acquire);
        DockWindowSnapshot cap{};
        const double t0 = NowMs();
        const bool ok = target && CaptureWindowSnapshotForDock(
            target, cap, 1280, WindowCaptureMode::PreferScreenFallbackPrint);
        const double elapsed_ms = NowMs() - t0;
        if (release_ev) SetEvent(release_ev);
        if (worker.joinable()) worker.join();
        if (ready_ev) CloseHandle(ready_ev);
        if (release_ev) CloseHandle(release_ev);
        UnregisterClassW(kTargetCls, hinst);

        char msg[200];
        std::snprintf(msg, sizeof(msg),
                      "Blocked UI window aborts PrintWindow fallback quickly (elapsed=%.1fms, wm_print=%d)",
                      elapsed_ms, wm_print_count.load());
        check(target != nullptr && !ok && elapsed_ms < 300.0 && wm_print_count.load() == 0, msg);
    }

    // 1d) Live #32768 popup menu loop skips PrintWindow and returns false cleanly.
    {
        const wchar_t* const kMenuCls = L"PulseGenieModalMenuCls";
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = &CaptureGuardTestWndProc;
        wc.hInstance = hinst;
        wc.lpszClassName = kMenuCls;
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        RegisterClassExW(&wc);

        std::atomic<int> wm_print_count{0};
        std::atomic<HWND> menu_hwnd{nullptr};
        std::atomic<DWORD> worker_tid{0};
        HANDLE ready_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);

        std::thread worker([&]() {
            worker_tid.store(GetCurrentThreadId(), std::memory_order_release);
            HWND target = CreateWindowExW(
                WS_EX_APPWINDOW, kMenuCls, L"PulseModalMenuTarget",
                WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                160, 140, 320, 220, nullptr, nullptr, hinst, &wm_print_count);
            if (target) {
                ShowWindow(target, SW_SHOW);
                SetForegroundWindow(target);
                UpdateWindow(target);
            }
            MSG m{};
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
            HMENU popup = CreatePopupMenu();
            if (popup) {
                AppendMenuW(popup, MF_STRING, 1001, L"Item A");
                AppendMenuW(popup, MF_STRING, 1002, L"Item B");
            }
            menu_hwnd.store(target, std::memory_order_release);
            if (ready_ev) SetEvent(ready_ev);
            if (target && popup) {
                SetTimer(target, 1, 1500, nullptr);
                TrackPopupMenuEx(popup, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_NONOTIFY | TPM_RETURNCMD,
                                 240, 220, target, nullptr);
                KillTimer(target, 1);
            }
            if (popup) DestroyMenu(popup);
            if (target) DestroyWindow(target);
        });

        if (ready_ev) WaitForSingleObject(ready_ev, 2000);
        const DWORD wtid = worker_tid.load(std::memory_order_acquire);
        HWND target = menu_hwnd.load(std::memory_order_acquire);

        bool entered_menu = false;
        const double poll_start = NowMs();
        while ((NowMs() - poll_start) < 500.0 && wtid != 0) {
            GUITHREADINFO gti{sizeof(gti)};
            if (GetGUIThreadInfo(wtid, &gti) &&
                (gti.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE)) != 0) {
                entered_menu = true;
                break;
            }
            Sleep(5);
        }

        bool cap_ok = true;
        if (entered_menu && target) {
            DockWindowSnapshot cap{};
            cap_ok = CaptureWindowSnapshotForDock(
                target, cap, 1280, WindowCaptureMode::PreferScreenFallbackPrint);
        }

        if (target) {
            DWORD_PTR unused = 0;
            SendMessageTimeoutW(target, kMsgEndTestMenu, 0, 0, SMTO_ABORTIFHUNG, 500, &unused);
            SendMessageTimeoutW(target, WM_CANCELMODE, 0, 0, SMTO_ABORTIFHUNG, 500, &unused);
            PostMessageW(target, WM_NULL, 0, 0);
        }
        if (worker.joinable()) worker.join();
        if (ready_ev) CloseHandle(ready_ev);
        UnregisterClassW(kMenuCls, hinst);

        char msg[200];
        std::snprintf(msg, sizeof(msg),
                      "Live #32768 context menu mode skips PrintWindow (entered_menu=%d, cap_ok=%d, wm_print=%d)",
                      entered_menu ? 1 : 0, cap_ok ? 1 : 0, wm_print_count.load());
        check(entered_menu && !cap_ok && wm_print_count.load() == 0, msg);
    }

    // 2) Live playback regression: smooth pacing, zero double-submits, instant ForceComplete, 0 MB VRAM retention.
    DockGenieAnimator genie{};
    const bool init_ok = genie.Initialize(hinst);
    const double idle_vram = vram.CurrentVramMb();
    check(init_ok, "DockGenieAnimator::Initialize succeeds with precompiled FXC shaders");
    if (init_ok) {
        const RECT win_rc{140, 60, 1740, 1020};
        const RECT dock_rc{908, 1060, 972, 1124};
        auto snap = MakeRichSyntheticSnapshot(1280, 768, win_rc);

        // Run under busy host UI stalls (verifies dedicated VSync worker isolation + zero double submits).
        const auto m_busy = RunPlaybackScenario(genie, snap, win_rc, dock_rc, false, true, true, vram);
        const double native_hz = 1000.0 / std::max(kGenieMinFramePeriodMs, m_busy.target_period_ms);
        char msg[240];
        std::snprintf(msg, sizeof(msg),
                      "Genie live playback under busy UI: fps=%.1f (target=%.1fHz, dt p95=%.2fms, dbl=%d, draw p95=%.2fms)",
                      m_busy.effective_fps, native_hz, m_busy.dt_ms.p95, m_busy.double_submits_under_6ms, m_busy.draw_ms.p95);
        check(m_busy.completed && m_busy.effective_fps >= native_hz * 0.90 && m_busy.double_submits_under_6ms == 0 &&
              m_busy.draw_ms.p95 < 5.0, msg);

        // Verify post-animation transient VRAM is fully released back to idle baseline.
        const bool vram_clean = (idle_vram < 0.0) || (m_busy.post_vram_mb <= idle_vram + 1.5);
        std::snprintf(msg, sizeof(msg),
                      "Post-animation VRAM reclaimed (idle=%.1fMB, peak=%.1fMB, post=%.1fMB)",
                      idle_vram, m_busy.peak_vram_mb, m_busy.post_vram_mb);
        check(vram_clean, msg);

        // 3) Deterministic high-refresh-rate period resolution (30..480Hz, fractional DWM, multi-monitor, clamping).
        {
            auto near_eq = [](double a, double b, double eps = 1e-4) noexcept {
                return std::fabs(a - b) <= eps;
            };
            bool res_ok = true;
            // Fractional DWM matching monitor Hz across 48 / 50 / 60 / 120 / 144 / 165 / 240 / 360 / 480 Hz.
            const double frac_cases[][2] = {
                {48.0, 48.0},
                {50.0, 50.0},
                {59.0, 59.94},
                {60.0, 59.94},
                {120.0, 119.88},
                {144.0, 143.998},
                {165.0, 164.835},
                {240.0, 239.76},
                {360.0, 359.64},
                {480.0, 479.52},
                {480.0, 480.0},
            };
            for (const auto& fc : frac_cases) {
                const double dwm_p = 1000.0 / fc[1];
                const double got = ResolveGenieFramePeriodMs(fc[0], dwm_p);
                if (!near_eq(got, dwm_p)) res_ok = false;
            }
            // Mixed multi-monitor: prefer per-monitor Hz when DWM primary disagrees.
            for (double mon_hz : {48.0, 60.0, 120.0, 144.0, 165.0, 240.0, 360.0, 480.0}) {
                const double mismatched_dwm = (mon_hz == 60.0) ? (1000.0 / 240.0) : (1000.0 / 60.0);
                const double got = ResolveGenieFramePeriodMs(mon_hz, mismatched_dwm);
                if (!near_eq(got, 1000.0 / mon_hz)) res_ok = false;
            }
            // Distinguish 48Hz vs 50Hz power-saving panels.
            if (!near_eq(ResolveGenieFramePeriodMs(48.0, 1000.0 / 50.0), 1000.0 / 48.0)) res_ok = false;
            if (!near_eq(ResolveGenieFramePeriodMs(50.0, 1000.0 / 48.0), 1000.0 / 50.0)) res_ok = false;
            // DWM-only fallback when monitor Hz is unavailable (0 or Windows default sentinel 1).
            if (!near_eq(ResolveGenieFramePeriodMs(0.0, 1000.0 / 360.0), 1000.0 / 360.0)) res_ok = false;
            if (!near_eq(ResolveGenieFramePeriodMs(1.0, 1000.0 / 480.0), 1000.0 / 480.0)) res_ok = false;
            // Ceiling clamp (>480Hz -> 480Hz), floor (30Hz), and invalid/NaN fallback (60Hz).
            if (!near_eq(ResolveGenieFramePeriodMs(540.0, 1000.0 / 540.0), kGenieMinFramePeriodMs)) res_ok = false;
            if (!near_eq(ResolveGenieFramePeriodMs(540.0, 1000.0 / 60.0), kGenieMinFramePeriodMs)) res_ok = false;
            if (!near_eq(ResolveGenieFramePeriodMs(30.0, 33.3667), kGenieMaxFramePeriodMs)) res_ok = false;
            const double qnan = std::numeric_limits<double>::quiet_NaN();
            if (!near_eq(ResolveGenieFramePeriodMs(0.0, 0.0), 1000.0 / 60.0)) res_ok = false;
            if (!near_eq(ResolveGenieFramePeriodMs(qnan, qnan), 1000.0 / 60.0)) res_ok = false;
            if (!near_eq(ResolveGenieFramePeriodMs(1.0, 0.5), 1000.0 / 60.0)) res_ok = false;
            check(res_ok, "ResolveGenieFramePeriodMs handles 30..480Hz, fractional DWM, mixed multi-monitor, and clamps");
        }

        // 4) Deterministic AdvanceGenieNextTickMs: zero drift on steady frames + cold GPU Present hiccup re-anchor.
        {
            bool pace_ok = true;
            for (double hz : {48.0, 60.0, 120.0, 144.0, 165.0, 240.0, 360.0, 480.0}) {
                const double p = 1000.0 / hz;
                const double start = 1000.0;
                double next = start + p;
                for (int k = 1; k <= 200; ++k) {
                    const double jitter = ((k % 3) * 0.12 + 0.05) * p; // < 0.5 * p
                    const double t1 = next + jitter;
                    next = AdvanceGenieNextTickMs(next, t1, p);
                }
                // Exact phase lock over 200 steady frames (zero cumulative drift).
                if (std::fabs(next - (start + 201.0 * p)) > 1e-6) pace_ok = false;

                // Severe cold GPU Present hiccup (t1 >= prev_target + p): must re-anchor to t1 + p.
                const double prev = 2000.0;
                const double t1_severe = prev + 1.4 * p;
                const double after_severe = AdvanceGenieNextTickMs(prev, t1_severe, p);
                if (std::fabs(after_severe - (t1_severe + p)) > 1e-6) pace_ok = false;

                // Moderate cold GPU Present hiccup (remaining < 0.5 * p, e.g. ~5.8ms at 60Hz):
                // must re-anchor to t1 + p so next frame NEVER double-submits (< 6ms at 60Hz).
                const double t1_mod = prev + 0.65 * p;
                const double after_mod = AdvanceGenieNextTickMs(prev, t1_mod, p);
                if (std::fabs(after_mod - (t1_mod + p)) > 1e-6) pace_ok = false;
                if ((after_mod - t1_mod) < p * 0.99) pace_ok = false;
            }
            check(pace_ok, "AdvanceGenieNextTickMs keeps zero-drift phase lock and prevents cold-start double-submits");
        }

        // 5) Real live D3D11 + DirectComposition pacing verification at 60 / 120 / 144 / 165 / 240 / 360 / 480 Hz.
        // Note: On displays whose physical DWM scanout is lower than the tested target (e.g. testing 240-480Hz
        // on a 60Hz monitor), Present(0, 0) may hit occasional physical-VBlank backpressure stalls; in that
        // oversubscribed regime we verify BOTH zero double-submits (dbl=0 even across stalls), exact target period
        // propagation, strictly elevated throughput above native refresh, and tight unstalled pacer cadence (p50).
        {
            const double test_rates_hz[] = {60.0, 120.0, 144.0, 165.0, 240.0, 360.0, 480.0};
            for (double hz : test_rates_hz) {
                const double expected_period = 1000.0 / hz;
                genie.SetFramePeriodOverrideMsForTest(expected_period);
                const auto mh = RunPlaybackScenario(genie, snap, win_rc, dock_rc, false, false, false, vram);
                const bool period_ok = std::fabs(mh.target_period_ms - expected_period) < 0.01;
                const double paced_p50_ms = (mh.unstalled_p50_ms > 0.01) ? mh.unstalled_p50_ms : mh.dt_ms.p50;
                const double paced_fps = (paced_p50_ms > 0.01) ? (1000.0 / paced_p50_ms) : 0.0;
                const bool oversubscribed_display = (hz > native_hz + 5.0);
                const bool fps_ok = oversubscribed_display
                    ? (mh.unstalled_intervals >= 16 &&
                       paced_fps >= hz * 0.88 && paced_fps <= hz * 1.12 &&
                       mh.effective_fps >= std::min(hz * 0.60, native_hz * 1.75))
                    : (mh.effective_fps >= hz * 0.90 && mh.effective_fps <= hz * 1.10 &&
                       paced_fps >= hz * 0.90 && paced_fps <= hz * 1.10);
                std::snprintf(msg, sizeof(msg),
                              "Genie live %3.0fHz pacing: frames=%3d fps=%5.1f paced_p50=%5.1fHz (dt p50=%.2fms p95=%.2fms max=%.2fms dbl=%d draw p95=%.2fms max=%.2fms)",
                              hz, mh.frames_submitted, mh.effective_fps, paced_fps,
                              mh.dt_ms.p50, mh.dt_ms.p95, mh.dt_ms.max_v,
                              mh.double_submits_under_6ms, mh.draw_ms.p95, mh.draw_ms.max_v);
                check(mh.completed && period_ok && fps_ok && mh.double_submits_under_6ms == 0, msg);
            }
            genie.SetFramePeriodOverrideMsForTest(0.0);
        }

        // Verify ForceComplete cancels immediately (< 50ms), hides overlay, and invokes callback.
        bool force_cb = false;
        const bool started = genie.Start(snap, win_rc, dock_rc, true, DockMinimizeEffect::Genie,
                                         [&] { force_cb = true; }, 0);
        const double fc0 = NowMs();
        genie.ForceComplete();
        const double fc_ms = NowMs() - fc0;
        const bool overlay_vis = genie.OverlayHandle() && IsWindowVisible(genie.OverlayHandle());
        std::snprintf(msg, sizeof(msg), "ForceComplete cancels in %.2fms, hides overlay, fires callback", fc_ms);
        check(started && !genie.IsActive() && !overlay_vis && force_cb && fc_ms < 50.0, msg);

        genie.Shutdown();
    }
    return fails;
}

} // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    if (argc == 2 && std::strcmp(argv[1], "--snapshot-cache") == 0)
        return RunDockSnapshotCacheChecks();

    bool run_bench = false;
    std::filesystem::path dump_dir;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--bench") == 0) {
            run_bench = true;
        } else if (std::strcmp(argv[i], "--dump-dir") == 0 && i + 1 < argc) {
            dump_dir = argv[++i];
        }
    }

    VramQuerier vram;
    vram.Init();
    DWM_TIMING_INFO dti{};
    dti.cbSize = sizeof(dti);
    const bool have_dwm = SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &dti));
    const double refresh_hz = (have_dwm && dti.rateRefresh.uiDenominator > 0)
        ? (static_cast<double>(dti.rateRefresh.uiNumerator) / static_cast<double>(dti.rateRefresh.uiDenominator))
        : 0.0;

    std::printf("=== Pulse Dock Genie Benchmark & Verification ===\n");
    std::printf("GPU: %ls (%.0f MB VRAM) | Screen: %dx%d | DPI: %u | DWM Refresh: %.2f Hz\n",
                vram.desc.c_str(), vram.dedicated_mb,
                GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
                GetDpiForSystem(), refresh_hz);
    std::printf("Baseline process mem: Private=%.1f MB, WS=%.1f MB, VRAM=%.1f MB\n",
                QueryProcessPrivateMb(), QueryProcessWorkingSetMb(), vram.CurrentVramMb());

    int fails = RunVisualDumpAndRegression(dump_dir);
    if (!run_bench) {
        fails += RunDockSnapshotCacheChecks();
        fails += RunFunctionalAndPerfRegression(vram);
        std::printf("\nSummary: %s (%d failures)\n", fails == 0 ? "PASS" : "FAIL", fails);
        return fails == 0 ? 0 : 1;
    }

    HINSTANCE hinst = GetModuleHandleW(nullptr);
    const int sizes[2][2] = {{1600, 960}, {2400, 1440}};

    // -------------------------------------------------------------------------
    // 1. Pre-animation Window Capture Latency (1600x960 and 2400x1440)
    // -------------------------------------------------------------------------
    std::printf("\n[Phase A] Window Capture Latency (CaptureWindowSnapshotForDock, max_long_edge=1280)\n");
    for (const auto& sz : sizes) {
        const int w = sz[0], h = sz[1];
        HWND target = CreateBenchWindow(hinst, L"PulseGenieBenchCap", 60, 40, w, h);
        if (!target) {
            std::printf("  %dx%d: failed to create target window\n", w, h);
            continue;
        }

        // Unobstructed passive screen capture
        std::vector<double> passive_ms;
        int passive_ok = 0;
        int out_w = 0, out_h = 0;
        double peak_ram = QueryProcessPrivateMb();
        for (int it = 0; it < 7; ++it) {
            DockWindowSnapshot s{};
            const double t0 = NowMs();
            const bool ok = CaptureWindowSnapshotForDock(target, s, 1280, WindowCaptureMode::PassiveScreenOnly);
            const double t1 = NowMs();
            if (it >= 1 && ok) {
                passive_ms.push_back(t1 - t0);
                ++passive_ok;
                out_w = s.width;
                out_h = s.height;
                peak_ram = std::max(peak_ram, QueryProcessPrivateMb());
            }
        }
        if (passive_ok > 0) {
            const auto st = ComputeStats(passive_ms);
            std::printf("  %dx%d PassiveScreen (BitBlt->%dx%d): n=%d p50=%.2fms p95=%.2fms max=%.2fms mean=%.2fms peak_ram=%.1fMB\n",
                        w, h, out_w, out_h, passive_ok, st.p50, st.p95, st.max_v, st.mean, peak_ram);
        } else {
            std::printf("  %dx%d PassiveScreen: unavailable (likely isolated desktop screen DC black)\n", w, h);
        }

        // Occluded PrintWindow fallback (place a small occluder over target)
        HWND occluder = CreateBenchWindow(hinst, L"PulseGenieBenchOcc", 120, 100, 320, 220);
        SetWindowPos(occluder, HWND_TOPMOST, 120, 100, 320, 220, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        std::vector<double> pw_ms;
        int pw_ok = 0;
        peak_ram = QueryProcessPrivateMb();
        for (int it = 0; it < 6; ++it) {
            DockWindowSnapshot s{};
            const double t0 = NowMs();
            const bool ok = CaptureWindowSnapshotForDock(target, s, 1280, WindowCaptureMode::PreferScreenFallbackPrint);
            const double t1 = NowMs();
            if (it >= 1 && ok) {
                pw_ms.push_back(t1 - t0);
                ++pw_ok;
                out_w = s.width;
                out_h = s.height;
                peak_ram = std::max(peak_ram, QueryProcessPrivateMb());
            }
        }
        if (pw_ok > 0) {
            const auto st = ComputeStats(pw_ms);
            std::printf("  %dx%d Occluded PrintWindow (->%dx%d): n=%d p50=%.2fms p95=%.2fms max=%.2fms mean=%.2fms peak_ram=%.1fMB\n",
                        w, h, out_w, out_h, pw_ok, st.p50, st.p95, st.max_v, st.mean, peak_ram);
        } else {
            std::printf("  %dx%d Occluded PrintWindow: failed\n", w, h);
        }

        if (occluder) DestroyWindow(occluder);
        DestroyWindow(target);
    }

    // -------------------------------------------------------------------------
    // 2. Cold Initialize() + Warm Start() First-Frame Latency
    // -------------------------------------------------------------------------
    std::printf("\n[Phase B] Cold Initialize() & Warm Start() First-Frame Latency\n");
    DockGenieAnimator genie{};
    const double init_t0 = NowMs();
    const bool init_ok = genie.Initialize(hinst);
    const double init_t1 = NowMs();
    std::printf("  Cold Initialize(): ok=%d time=%.2fms | idle_vram=%.1fMB\n",
                init_ok ? 1 : 0, init_t1 - init_t0, vram.CurrentVramMb());

    for (const auto& sz : sizes) {
        const int w = sz[0], h = sz[1];
        const RECT win_rc{120, 60, 120 + w, 60 + h};
        const RECT dock_rc{120 + w / 2 - 32, 60 + h + 40, 120 + w / 2 + 32, 60 + h + 104};
        const int sw = std::min(w, 1280);
        const int sh = static_cast<int>(std::lround(static_cast<double>(h) * sw / w));
        auto snap = MakeRichSyntheticSnapshot(sw, sh, win_rc);

        std::vector<double> start_ms;
        for (int it = 0; it < 6; ++it) {
            const double t0 = NowMs();
            const bool ok = genie.Start(snap, win_rc, dock_rc, false, DockMinimizeEffect::Genie, nullptr, 0);
            const double t1 = NowMs();
            if (ok) {
                if (it >= 1) start_ms.push_back(t1 - t0);
                genie.ForceComplete();
                DwmFlush();
            }
        }
        const auto st = ComputeStats(start_ms);
        std::printf("  %dx%d Warm Start() (upload+mips+swapchain+frame0): n=%zu p50=%.2fms p95=%.2fms max=%.2fms | post_idle_vram=%.1fMB\n",
                    w, h, start_ms.size(), st.p50, st.p95, st.max_v, vram.CurrentVramMb());
    }

    // -------------------------------------------------------------------------
    // 3. Real-Time Animation Playback (1600x960 and 2400x1440)
    // -------------------------------------------------------------------------
    std::printf("\n[Phase C] Real-Time Animation Playback (Minimize & Restore)\n");
    for (const auto& sz : sizes) {
        const int w = sz[0], h = sz[1];
        const RECT win_rc{100, 40, 100 + w, 40 + h};
        const RECT dock_rc{100 + w / 2 - 32, std::min(GetSystemMetrics(SM_CYSCREEN) - 70, 40 + h + 80),
                           100 + w / 2 + 32, std::min(GetSystemMetrics(SM_CYSCREEN) - 6, 40 + h + 144)};
        const int sw = std::min(w, 1280);
        const int sh = static_cast<int>(std::lround(static_cast<double>(h) * sw / w));
        auto snap = MakeRichSyntheticSnapshot(sw, sh, win_rc);

        std::printf("--- Target %dx%d (snap %dx%d, union %dx%d) ---\n",
                    w, h, sw, sh,
                    static_cast<int>(std::max(win_rc.right, dock_rc.right) - std::min(win_rc.left, dock_rc.left)),
                    static_cast<int>(std::max(win_rc.bottom, dock_rc.bottom) - std::min(win_rc.top, dock_rc.top)));

        // C1: Clean host VSync + UI pump
        auto m_clean = RunPlaybackScenario(genie, snap, win_rc, dock_rc, false, true, false, vram);
        PrintPlayback("C1 Minimize (Clean Host)", m_clean);

        // C2: Contended host UI thread (simulating RefreshLiquidDockBar / Dock repaint bursts)
        auto m_contended = RunPlaybackScenario(genie, snap, win_rc, dock_rc, false, true, true, vram);
        PrintPlayback("C2 Minimize (Busy Host UI)", m_contended);

        // C3: Suspended host clock (only Genie's internal pacing / watchdog runs)
        auto m_suspended = RunPlaybackScenario(genie, snap, win_rc, dock_rc, false, false, false, vram);
        PrintPlayback("C3 Minimize (Host Suspended)", m_suspended);

        // C4: Restore (reverse=true, Clean Host)
        auto m_restore = RunPlaybackScenario(genie, snap, win_rc, dock_rc, true, true, false, vram);
        PrintPlayback("C4 Restore (Clean Host)", m_restore);
    }

    // -------------------------------------------------------------------------
    // 4. Unthrottled Raw RenderPreviewFrame + Mesh Throughput Microbench
    // -------------------------------------------------------------------------
    std::printf("\n[Phase D] Offscreen RenderPreviewFrame Cost (includes GPU draw + staging readback)\n");
    for (const auto& sz : sizes) {
        const int w = sz[0], h = sz[1];
        const RECT win_rc{80, 40, w - 80, h - 120};
        const RECT dock_rc{w / 2 - 32, h - 72, w / 2 + 32, h - 8};
        const int sw = std::min(w - 160, 1280);
        const int sh = static_cast<int>(std::lround(static_cast<double>(h - 160) * sw / std::max(1, w - 160)));
        auto snap = MakeRichSyntheticSnapshot(sw, sh, win_rc);
        std::vector<uint32_t> fr;
        std::vector<double> durs;
        for (int i = 0; i < 12; ++i) {
            const float p = static_cast<float>(i) / 11.0f;
            const double t0 = NowMs();
            const bool ok = genie.RenderPreviewFrame(snap, w, h, win_rc, dock_rc, p, DockMinimizeEffect::Genie, fr, 0);
            const double t1 = NowMs();
            if (ok && i >= 2) durs.push_back(t1 - t0);
        }
        const auto st = ComputeStats(durs);
        std::printf("  %dx%d RenderPreviewFrame: n=%zu p50=%.2fms p95=%.2fms max=%.2fms\n",
                    w, h, durs.size(), st.p50, st.p95, st.max_v);
    }

    genie.Shutdown();
    DwmFlush();
    Sleep(16);
    std::printf("\nAfter Shutdown(): Private=%.1f MB, WS=%.1f MB, VRAM=%.1f MB\n",
                QueryProcessPrivateMb(), QueryProcessWorkingSetMb(), vram.CurrentVramMb());
    std::printf("Summary: %s (%d failures)\n", fails == 0 ? "PASS" : "FAIL", fails);
    return fails == 0 ? 0 : 1;
}
