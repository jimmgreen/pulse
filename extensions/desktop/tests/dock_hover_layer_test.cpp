// Real HWND regression on a private Windows desktop. Never switch desktops, move the mouse,
// enable icon takeover. Feed deterministic cursor samples to the host translation unit only;
// WindowFromPoint, activation, drawing, window creation and z-order are the real Win32 APIs.
#include <windows.h>
namespace {
POINT qa_cursor{};
BOOL WINAPI SampleQaCursor(LPPOINT pt) { *pt = qa_cursor; return TRUE; }
}
#define GetCursorPos SampleQaCursor
#define main DesktopPluginEntryForHoverLayerTest
#include "host/host_main.cpp"
#undef main
#undef GetCursorPos

namespace {
bool Above(HWND front, HWND back) {
    if (!front || !back || front == back || !IsWindowVisible(front) || !IsWindowVisible(back)) return false;
    for (HWND h = GetWindow(back, GW_HWNDPREV); h; h = GetWindow(h, GW_HWNDPREV))
        if (h == front) return true;
    return false;
}
POINT Center(RECT r) { return {(r.left + r.right) / 2, (r.top + r.bottom) / 2}; }

struct DesktopPreviewHostTestPeer {
    static int Run() {
        int failures = 0;
        const auto check = [&](bool ok, const char* msg) {
            std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", msg); failures += !ok;
        };
        DesktopHostSession host({}, 0);
        mount::MountHostCallbacks callbacks{};
        callbacks.on_message = [&](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, bool& handled) -> LRESULT {
            if (msg == WM_MOUSEMOVE || msg == WM_MOUSELEAVE)
                return host.OnSurfaceMessage(hwnd, msg, wp, lp, handled);
            handled = false; return 0;
        };
        if (FindWindowW(L"Progman", nullptr) || FindWindowW(L"WorkerW", nullptr)) return 4;
        if (!host.mount_.Mount(false, L"NUL", std::move(callbacks))) return 5;
        HWND dock = host.mount_.Hwnd();
        host.state_.settings.dock_enabled = true;
        host.state_.settings.dock_window_preview = true;
        // Same non-headless initialization as DesktopHostSession::Run, without joining the live desktop.
        host.interaction_.external_dock_name_tip = !host::IsHeadlessTestMode();
        host.dock_bar_reveal_ = 1.0f;
        host.interaction_.dock_bar_reveal = 1.0f;
        render::DockBarItem item{};
        item.kind = render::DockBarItemKind::App;
        item.key = L"qa:foreground"; item.title = L"Editor"; item.pinned = true;
        host.live_data_.dock.items = {item};
        const auto tick = static_cast<double>(GetTickCount64());
        host.live_data_.dock.ComputeGeometry(host.PrimaryWorkAreaClient(), host.state_.settings,
                                            -1.0f, 0.0f, tick, nullptr, 0.016f, 1.0f);
        const auto geo = host.BuildDockStackRequest(0);
        const POINT icon = Center(geo.icon_screen);
        const auto dpi = host.mount_.CurrentDpi();
        POINT lp_icon = host.mount_.ScreenPxToClientDip(icon);
        std::printf("[INFO] icon=(%ld,%ld)-(%ld,%ld) dip=(%ld,%ld) dpi=%u\n", geo.icon_screen.left,
            geo.icon_screen.top, geo.icon_screen.right, geo.icon_screen.bottom, lp_icon.x, lp_icon.y, dpi);
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"PulseDockLayerQAApp";
        if (!RegisterClassW(&wc)) return 6;
        HWND app = CreateWindowExW(0, wc.lpszClassName, L"QA editor", WS_OVERLAPPEDWINDOW, 0, 0,
            900, 600, nullptr, nullptr, wc.hInstance, nullptr);
        if (!app) return 7;
        const int top = geo.icon_screen.top - 400;
        SetWindowPos(app, HWND_TOP, icon.x - 420, top, 840, geo.icon_screen.top - top, SWP_SHOWWINDOW);
        SetActiveWindow(app); SetFocus(app);
        const auto focus_intact = [&] { return GetActiveWindow() == app && GetFocus() == app; };
        check(Above(app, dock) && focus_intact(), "regular app above desktop Dock owns local active window and focus");
        check(WindowFromPoint(icon) == dock, "icon is exposed and receives pointer hit before hover");
        const auto move_icon = [&] {
            POINT pt = icon; ScreenToClient(dock, &pt);
            SendMessageW(dock, WM_MOUSEMOVE, 0, MAKELPARAM(pt.x, pt.y));
        };
        qa_cursor = icon; move_icon();
        host.TickMotionAnimations(tick + 16);
        check(host.dock_bar_hovered_idx_ == 0 && host.interaction_.dock_bar_tooltip_alpha > 0.01f,
              "real mouse dispatch and animation select the icon and request its label");
        HWND tip = FindWindowW(L"PulseDesktopDockNameTip", nullptr);
        RECT tr{}; GetWindowRect(tip, &tr);
        POINT p = Center(tr);
        RECT ar{}; GetWindowRect(app, &ar);
        check(tip && PtInRect(&ar, p) && Above(tip, app), "visible label above overlapping app");
        const auto ex_tip = GetWindowLongPtrW(tip, GWL_EXSTYLE);
        check(tip && (ex_tip & WS_EX_NOACTIVATE) && WindowFromPoint(p) == app && focus_intact(),
              "label passes actual point hit to app and leaves focus there");
        host.live_data_.dock.items[0].running = true;
        host.live_data_.dock.items[0].windows = {app};
        const ULONGLONG start = GetTickCount64();
        host.TickDockPreview(start); host.TickDockPreview(start + 500);
        host.TickMotionAnimations(tick + 40);
        HWND pv = host.dock_preview_.Hwnd();
        const RECT panel = host.dock_preview_.Layout().panel;
        POINT card = Center(panel);
        check(pv && IsWindowVisible(pv) && Above(pv, app) && PtInRect(&ar, card) && WindowFromPoint(card) == pv,
              "hover opens a real clickable preview above overlapping app");
        check(focus_intact(), "preview keeps app active and focused");
        check(!IsWindowVisible(tip), "preview replaces the icon label rather than stacking both");
        const RECT live_icon = host.BuildDockStackRequest(0).icon_screen;
        const POINT bridge{(live_icon.left + live_icon.right) / 2, (panel.bottom + live_icon.top) / 2};
        std::printf("[INFO] panel=(%ld,%ld)-(%ld,%ld) icon_top=%ld gap_point=(%ld,%ld)\n",
            panel.left, panel.top, panel.right, panel.bottom, live_icon.top, bridge.x, bridge.y);
        const bool gap = pv && bridge.y >= panel.bottom && bridge.y < live_icon.top;
        check(gap && WindowFromPoint(bridge) == app, "gap does not take mouse input from the app");
        qa_cursor = bridge;
        SendMessageW(dock, WM_MOUSELEAVE, 0, 0);
        host.TickDockPreview(start + 550); host.TickDockPreview(start + 1100);
        check(gap && host.dock_preview_.IsOpen() && IsWindowVisible(pv),
              "slow crossing keeps the actual preview HWND after original leave timeout");
        qa_cursor = POINT{ar.left + 10, ar.top + 10};
        host.TickDockPreview(start + 1200); host.TickDockPreview(start + 1600);
        check(!host.dock_preview_.IsOpen(), "ordinary point away from icon and preview closes the actual preview HWND");
        for (int i = 1; i <= 25; ++i) host.TickMotionAnimations(tick + 100 + i * 50);
        check(!IsWindowVisible(pv) && !IsWindowVisible(tip) && Above(app, dock) && focus_intact() &&
              WindowFromPoint(card) == app, "dismissal restores app hit with no visible hover layer or focus change");
        DestroyWindow(app);
        return failures ? 1 : 0;
    }
};
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const auto original = GetThreadDesktop(GetCurrentThreadId());
    const auto name = L"PulseDockLayerQA-" + std::to_wstring(GetCurrentProcessId());
    const auto desk = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desk || !SetThreadDesktop(desk)) { std::printf("private desktop error=%lu\n", GetLastError()); return 2; }
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 3;
    const int result = DesktopPreviewHostTestPeer::Run();
    CoUninitialize();
    SetThreadDesktop(original); CloseDesktop(desk);
    return result;
}
