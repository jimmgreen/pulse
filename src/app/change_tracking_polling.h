#pragma once
#include <cstdint>
#include <windows.h>

namespace pulse::app {
inline bool ShouldPollChangeTracking(HWND window) {
    return window && IsWindowVisible(window) && !IsIconic(window);
}

// A new view or a completed operation still requests fresh results. Periodic
// refreshes of an unchanged background view should not keep a service alive.
inline bool RefreshChangeBadges(bool foreground, bool inspecting, uint64_t last_input, uint64_t now,
                                DWORD idle_ms = 0) {
    return (foreground && idle_ms < 30000) || inspecting || (last_input && now - last_input < 5000);
}
}
