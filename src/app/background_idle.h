#pragma once
#include <cstdint>

namespace pulse::app {

// The Shell host is shared. Only fully hidden windows may give up their
// previews. An iconic window keeps its viewport ready for a quick restore.
struct IdleWindows {
    bool visible = false;
    bool minimized = false;
    bool menu_open = false;

    void Observe(bool shown, bool iconic, bool preview, bool menu) noexcept {
        visible |= (shown && !iconic) || preview;
        minimized |= shown && iconic;
        menu_open |= menu;
    }

    bool Hidden() const noexcept { return !visible && !minimized; }
    static bool Quiet(uint64_t now, uint64_t activity) noexcept {
        return activity && now >= activity && now - activity >= 30000;
    }

    // A passive redraw gets a short grace period, but only interaction
    // starts another idle cycle. Continuous painting keeps its hot surfaces.
    bool GraphicsDue(uint64_t now, uint64_t input, uint64_t activity, uint64_t last) const noexcept {
        return visible && !menu_open && input > last && Quiet(now, input) &&
               now >= activity && now - activity >= 5000;
    }

    // The Shell client separately checks its own last request/reply and
    // refuses to suspend while requests are pending.
    uint64_t ShellDelay(uint64_t now, uint64_t activity) const noexcept {
        if (Hidden()) return 8000;
        if (!visible) return 15000;
        return Quiet(now, activity) ? 60000 : 180000;
    }

    bool ShellDue(uint64_t now, uint64_t last, bool entering_tray) const noexcept {
        if (menu_open) return false;
        if (entering_tray) return true;
        const uint64_t interval = visible ? 15000 : 10000;
        return last && now >= last && now - last >= interval;
    }
};

} // namespace pulse::app
