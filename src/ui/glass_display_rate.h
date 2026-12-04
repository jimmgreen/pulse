#pragma once
#include <windows.h>
#include <array>

namespace pulse::ui {

// Keep display-mode queries out of the per-frame capture path. Moving the
// window to a different monitor refreshes immediately; a mode change on the
// same monitor is picked up within a second.
inline unsigned WindowDisplayRate(HWND hwnd) {
    struct MonitorRate {
        HMONITOR monitor{};
        ULONGLONG queried{};
        unsigned hz{};
    };
    // A popup on another monitor must not evict the main window's mode every
    // frame. Keep a bounded per-UI-thread monitor cache, with no HWND lifetime.
    static thread_local std::array<MonitorRate, 8> cached{};
    static thread_local unsigned replacement = 0;
    const auto monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    const auto now = GetTickCount64();
    MonitorRate* found = nullptr;
    for (auto& entry : cached) if (entry.monitor == monitor && entry.hz) { found = &entry; break; }
    if (!found) found = &cached[replacement++ % cached.size()];
    auto& last = *found;
    if (!last.hz || monitor != last.monitor || now - last.queried >= 1000) {
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        DEVMODEW display{};
        display.dmSize = sizeof(display);
        unsigned hz = 60; // Unknown or virtual display; never a cap on a known mode.
        if (GetMonitorInfoW(monitor, &info) &&
            EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &display) &&
            display.dmDisplayFrequency > 1 && display.dmDisplayFrequency <= 1000)
            hz = display.dmDisplayFrequency;
        last = {monitor, now, hz};
    }
    return last.hz;
}

inline unsigned GlassDisplayRate(HWND hwnd, int mode) {
    return mode < 0 ? WindowDisplayRate(hwnd) : static_cast<unsigned>(mode);
}

} // namespace pulse::ui
