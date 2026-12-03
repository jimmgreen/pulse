// window_restore.h - Bringing a minimized window back exactly once.
#pragma once
#include <windows.h>

namespace pulse::desktop {

// Restores a minimized window to the state it had before it was minimized: a maximized window
// comes back maximized, a normal one at its normal position.
//
// One request only. ShowWindowAsync is queued to the window's own thread, so IsIconic() still
// reads true right after it. A second request sent "in case the first did not arrive"
// (WM_SYSCOMMAND SC_RESTORE) then reaches a window that the first one has already maximized
// again, and SC_RESTORE on a maximized window turns it into a normal-sized one: the window
// flashes up maximized and drops to a small window. SC_RESTORE is used only when ShowWindowAsync
// could not be started at all.
inline bool RestoreMinimizedWindow(HWND target) noexcept {
    if (!target || !IsWindow(target) || !IsIconic(target)) return false;
    if (ShowWindowAsync(target, SW_RESTORE)) return true;
    return !IsHungAppWindow(target) && PostMessageW(target, WM_SYSCOMMAND, SC_RESTORE, 0) != FALSE;
}

} // namespace pulse::desktop
