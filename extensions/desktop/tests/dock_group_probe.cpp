// Read-only diagnostic: the Dock's grouping of this machine's windows against
// LiquidDockBarState::ResolveWindowApp, which 台前调度 groups by, and the cost of 台前调度's window list
// (what every window event pays). Nothing is moved or activated.
#include "host/render/liquid_dock_bar.h"
#include "host/render/dock_genie.h"
#include "host/stage/stage_windows.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
using namespace pulse::desktop::render;

int main() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    LiquidDockBarState dock;
    std::vector<std::wstring> pins;
    dock.RefreshSystemItems(pins, GetCurrentProcessId(), 0, 0.0);
    std::map<HWND, std::wstring> by_dock;
    std::map<HWND, bool> pinned;
    size_t running = 0;
    for (const auto& it : dock.items) {
        if (it.windows.empty()) continue;
        ++running;
        for (HWND h : it.windows) {
            by_dock[h] = it.key;
            pinned[h] = it.pinned;
        }
    }
    int mismatch = 0, checked = 0, merged = 0;
    for (const auto& [h, key] : by_dock) {
        const auto app = LiquidDockBarState::ResolveWindowApp(h, GetCurrentProcessId());
        ++checked;
        if (app.ok && app.key == key) continue;
        // A pinned icon takes in the running windows of its app family under the pin's own key.
        if (app.ok && pinned[h]) {
            ++merged;
            std::wprintf(L"pinned  %ls <- %ls\n", key.c_str(), app.key.c_str());
            continue;
        }
        ++mismatch;
        std::wprintf(L"MISMATCH %p dock=%ls direct=%ls\n", static_cast<void*>(h), key.c_str(), app.key.c_str());
    }
    std::printf("running apps=%zu windows=%d merged-into-pins=%d mismatches=%d\n", running, checked, merged, mismatch);

    // 台前调度's catalog on the real windows: first call (process lookups) and the steady cost after it.
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    pulse::desktop::stage::WindowCatalog catalog;
    auto time_ms = [&] {
        const auto t0 = std::chrono::steady_clock::now();
        const auto live = catalog.List(mi.rcMonitor, GetCurrentProcessId());
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        return std::make_pair(ms, live.size());
    };
    const auto first = time_ms();
    std::vector<double> runs;
    size_t managed = 0;
    for (int i = 0; i < 40; ++i) {
        const auto r = time_ms();
        runs.push_back(r.first);
        managed = r.second;
    }
    std::sort(runs.begin(), runs.end());
    std::printf("stage catalog: %zu managed windows, first %.2f ms, median %.2f ms, p95 %.2f ms\n", managed, first.first,
                runs[runs.size() / 2], runs[runs.size() * 95 / 100]);

    // The picture a card gets when its window leaves: a copy of the composed screen (never PrintWindow).
    std::vector<double> caps;
    int captured = 0, refused = 0;
    for (const auto& lw : catalog.List(mi.rcMonitor, GetCurrentProcessId())) {
        const HWND h = reinterpret_cast<HWND>(lw.id);
        if (lw.minimized) continue;
        DockWindowSnapshot snap;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = CaptureWindowSnapshotForDock(h, snap, 720, WindowCaptureMode::PassiveScreenOnly, nullptr);
        caps.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        (ok ? captured : refused) += 1;
    }
    if (!caps.empty()) {
        std::sort(caps.begin(), caps.end());
        std::printf("card pictures: %d captured, %d covered or refused, median %.2f ms, max %.2f ms\n", captured, refused,
                    caps[caps.size() / 2], caps.back());
    }
    return mismatch ? 1 : 0;
}
