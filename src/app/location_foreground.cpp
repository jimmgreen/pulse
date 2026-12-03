#include "location_foreground.h"
#include <commctrl.h>
#include <dwmapi.h>
#include <memory>
#include <new>

namespace pulse::app {
namespace {
constexpr UINT kOrderOnly = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
constexpr UINT_PTR kSubclass = 1; // Scoped to (HWND, subclass procedure).
bool IsTopmost(HWND w) {
    return (GetWindowLongPtrW(w, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
}

// Compare visible monitor coverage, not IsZoomed or exact screen coordinates.
// rcWork also describes monitors with a taskbar on the side or top.
bool IsCoveringApp(HWND w, HWND target, const RECT& target_rect, HMONITOR monitor, const RECT& work) {
    if (!monitor || !IsWindowVisible(w) || IsIconic(w)) return false;
    const auto ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
    if ((ex & WS_EX_NOACTIVATE) || w == GetShellWindow()) return false;
    DWORD pid = 0;
    if (!GetWindowThreadProcessId(w, &pid) || pid == GetCurrentProcessId() ||
        GetAncestor(w, GA_ROOTOWNER) == target) return false;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return false;
    RECT bounds{}, covered{}, visible_target{};
    if (!GetWindowRect(w, &bounds) || !IntersectRect(&covered, &bounds, &work) ||
        !IntersectRect(&visible_target, &target_rect, &work)) return false;
    const POINT center{visible_target.left + (visible_target.right - visible_target.left) / 2,
                       visible_target.top + (visible_target.bottom - visible_target.top) / 2};
    if (!PtInRect(&covered, center)) return false;
    return 100LL * (covered.right - covered.left) >= 85LL * (work.right - work.left) &&
           100LL * (covered.bottom - covered.top) >= 85LL * (work.bottom - work.top);
}

struct CoverSearch {
    HWND target, blocker;
    RECT target_rect;
    HMONITOR monitor;
    MONITORINFO info{sizeof(MONITORINFO)};
};
BOOL CALLBACK FindCover(HWND w, LPARAM data) {
    auto& search = *reinterpret_cast<CoverSearch*>(data);
    if (w == search.target) return FALSE; // Only consider windows above this one.
    if (IsCoveringApp(w, search.target, search.target_rect, search.monitor, search.info.rcWork)) {
        search.blocker = w;
        return FALSE;
    }
    return TRUE;
}

LRESULT CALLBACK RaisedProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref) {
    const auto timer = reinterpret_cast<UINT_PTR>(&RaisedProc);
    const bool tick = msg == WM_TIMER && wp == timer;
    const bool own_dialog = msg == WM_ACTIVATE && lp &&
        GetAncestor(reinterpret_cast<HWND>(lp), GA_ROOTOWNER) == hwnd;
    bool release = (msg == WM_ACTIVATEAPP && !wp) ||
        (msg == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE && !own_dialog) ||
        (msg == WM_SHOWWINDOW && !wp) || (msg == WM_SIZE && wp == SIZE_MINIMIZED) || msg == WM_NCDESTROY;
    if (tick) {
        const HWND fg = GetForegroundWindow();
        const HWND cover = reinterpret_cast<HWND>(ref);
        RECT bounds{};
        MONITORINFO monitor{sizeof(MONITORINFO)};
        const HMONITOR screen = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
        release = (!fg || GetAncestor(fg, GA_ROOTOWNER) != hwnd) ||
            !GetMonitorInfoW(screen, &monitor) || !GetWindowRect(hwnd, &bounds) ||
            !IsTopmost(cover) || !IsCoveringApp(cover, hwnd, bounds, screen, monitor.rcWork);
    }
    if (release) {
        KillTimer(hwnd, timer);
        RemoveWindowSubclass(hwnd, RaisedProc, id);
        if (msg != WM_NCDESTROY && IsTopmost(hwnd))
            SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, kOrderOnly);
    }
    if (tick) return 0;
    return DefSubclassProc(hwnd, msg, wp, lp);
}

HWND CoverAbove(HWND target) {
    CoverSearch search{target, nullptr, {}, MonitorFromWindow(target, MONITOR_DEFAULTTONULL)};
    if (!search.monitor || !GetMonitorInfoW(search.monitor, &search.info) ||
        !GetWindowRect(target, &search.target_rect)) return nullptr;
    EnumWindows(FindCover, reinterpret_cast<LPARAM>(&search));
    return search.blocker;
}

void OrderLocationWindow(HWND target) {
    const HWND active = GetForegroundWindow();
    if ((active && active != target) || !IsWindowVisible(target) || IsIconic(target)) return;
    const bool already_pinned = IsTopmost(target);
    if (!already_pinned) SetWindowPos(target, HWND_TOP, 0, 0, 0, 0, kOrderOnly);
    const HWND cover = CoverAbove(target);
    if (!cover) return;

    if (!IsTopmost(cover) && !already_pinned) {
        // A no-activate HWND_TOP request can succeed without passing the
        // covering window. Insert just ahead of that window, in its own band.
        const HWND predecessor = GetWindow(cover, GW_HWNDPREV);
        if (predecessor && predecessor != target && !IsTopmost(predecessor)) {
            SetWindowPos(target, predecessor, 0, 0, 0, 0, kOrderOnly);
            // Its band could have changed between the two API calls.
            if (IsTopmost(target)) SetWindowPos(target, HWND_NOTOPMOST, 0, 0, 0, 0, kOrderOnly);
        }
        if (GetForegroundWindow() == target && CoverAbove(target) == cover) {
            // No normal-band predecessor (or the relative move didn't land).
            // Only for an already activated target, splice back at the head
            // of the normal band, without leaving it pinned.
            if (SetWindowPos(target, HWND_TOPMOST, 0, 0, 0, 0, kOrderOnly))
                SetWindowPos(target, HWND_NOTOPMOST, 0, 0, 0, 0, kOrderOnly);
        }
        return;
    }
    if (GetForegroundWindow() != target) return;
    // A foreground window in the normal band is still behind a topmost app.
    // Never demote a window that was already pinned by someone else.
    if (!already_pinned && !SetWindowSubclass(target, RaisedProc, kSubclass,
            reinterpret_cast<DWORD_PTR>(cover))) return;
    if (!already_pinned) SetTimer(target, reinterpret_cast<UINT_PTR>(&RaisedProc), 1000, nullptr);
    if (!SetWindowPos(target, HWND_TOPMOST, 0, 0, 0, 0, kOrderOnly) && !already_pinned) {
        KillTimer(target, reinterpret_cast<UINT_PTR>(&RaisedProc));
        RemoveWindowSubclass(target, RaisedProc, kSubclass);
    }
}

struct Pending { LocationActivation origin; ULONGLONG started; bool retried = false; };
LRESULT CALLBACK PendingProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref) {
    auto* request = reinterpret_cast<Pending*>(ref);
    const auto timer = reinterpret_cast<UINT_PTR>(&PendingProc);
    const bool tick = msg == WM_TIMER && wp == timer;
    bool activated = false;
    if (tick && GetTickCount64() - request->started <= 500 && IsWindowVisible(hwnd) && !IsIconic(hwnd)) {
        const auto current = CaptureLocationActivation();
        const auto& source = request->origin;
        activated = current.previous == hwnd;
        if (!activated && source.input_known && current.input_known && current.input.dwTime == source.input.dwTime) {
            if (!current.previous) return 0; // between owners; wait for the normal activation to settle
            if (source.previous == current.previous && source.thread == current.thread && source.pid == current.pid) {
                GUITHREADINFO gui{sizeof(GUITHREADINFO)};
                constexpr DWORD menus = GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE;
                if (!request->retried && GetGUIThreadInfo(current.thread, &gui) && !(gui.flags & menus)) {
                    request->retried = true;
                    SetForegroundWindow(hwnd);
                    // Activation can dispatch messages synchronously. Do not
                    // touch the request afterwards; sample the result at next tick.
                }
                return 0;
            }
        }
    }
    if (tick || msg == WM_NCDESTROY || (msg == WM_SHOWWINDOW && !wp) ||
        (msg == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE) || (msg == WM_SIZE && wp == SIZE_MINIMIZED)) {
        KillTimer(hwnd, timer);
        RemoveWindowSubclass(hwnd, PendingProc, id);
        delete request;
        if (tick) {
            if (activated) OrderLocationWindow(hwnd);
            return 0;
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}
} // namespace

LocationActivation CaptureLocationActivation() {
    LocationActivation result;
    result.previous = GetForegroundWindow();
    if (result.previous) result.thread = GetWindowThreadProcessId(result.previous, &result.pid);
    result.input_known = GetLastInputInfo(&result.input) != FALSE;
    return result;
}

void FinishLocationActivation(HWND target, const LocationActivation& origin) {
    if (!target || !IsWindowVisible(target) || IsIconic(target)) return;
    const HWND current = GetForegroundWindow();
    if (current == target) { OrderLocationWindow(target); return; }
    // During menu teardown Windows can briefly report no foreground window.
    // Honor presentation in the normal band only; this neither takes keyboard
    // focus nor pins Pulse above a different active application.
    if (!current && !IsTopmost(target)) OrderLocationWindow(target);
    if (current && current != origin.previous) return;
    DWORD_PTR pending = 0;
    if (GetWindowSubclass(target, PendingProc, kSubclass, &pending)) {
        *reinterpret_cast<Pending*>(pending) = {origin, GetTickCount64()};
        return;
    }
    auto request = std::unique_ptr<Pending>(new(std::nothrow) Pending{origin, GetTickCount64()});
    if (!request || !SetWindowSubclass(target, PendingProc, kSubclass, reinterpret_cast<DWORD_PTR>(request.get()))) return;
    if (SetTimer(target, reinterpret_cast<UINT_PTR>(&PendingProc), 100, nullptr)) request.release();
    else RemoveWindowSubclass(target, PendingProc, kSubclass);
}
} // namespace pulse::app
