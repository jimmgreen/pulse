#pragma once
#include <windows.h>
#include <array>

namespace pulse::ui {

// Bounded per-UI-thread monitor refresh-rate cache (refreshes across monitor move or every 1s).
inline unsigned WindowDisplayRate(HWND hwnd) {
    struct MonitorRate { HMONITOR monitor{}; ULONGLONG queried{}; unsigned hz{}; };
    static thread_local std::array<MonitorRate, 8> cached{};
    static thread_local unsigned next_slot = 0;
    const HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    const ULONGLONG now = GetTickCount64();
    MonitorRate* entry = nullptr;
    for (auto& e : cached) if (e.monitor == mon && e.hz) { entry = &e; break; }
    if (!entry) entry = &cached[next_slot++ % cached.size()];
    if (!entry->hz || entry->monitor != mon || now - entry->queried >= 1000u) {
        MONITORINFOEXW info{}; info.cbSize = sizeof(info);
        DEVMODEW dm{}; dm.dmSize = sizeof(dm);
        unsigned hz = 60;
        if (GetMonitorInfoW(mon, &info) &&
            EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
            dm.dmDisplayFrequency > 1 && dm.dmDisplayFrequency <= 1000) {
            hz = dm.dmDisplayFrequency;
        }
        *entry = {mon, now, hz};
    }
    return entry->hz;
}

inline unsigned GlassDisplayRate(HWND hwnd, int mode) {
    return mode < 0 ? WindowDisplayRate(hwnd) : static_cast<unsigned>(mode);
}

} // namespace pulse::ui
