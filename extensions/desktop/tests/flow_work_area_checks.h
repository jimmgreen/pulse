// Private-desktop fixture. Replace only the Explorer AppBar transport: a real
// ABM_SETPOS on the input desktop would resize the user's running applications.
struct FlowShell {
    static inline HWND window = nullptr;
    static inline UINT callback = 0;
    static inline RECT assigned{};
    static inline int adds = 0, removes = 0, sets = 0, queries = 0;
    static inline LONG taskbar = 0;
    static inline bool fail_set = false;

    static UINT_PTR WINAPI Send(DWORD msg, APPBARDATA* data) {
        if (!data || data->cbSize != sizeof(*data) || !IsWindow(data->hWnd)) return 0;
        switch (msg) {
        case ABM_NEW:
            ++adds;
            window = data->hWnd;
            callback = data->uCallbackMessage;
            return 1;
        case ABM_QUERYPOS:
            if (data->uEdge != ABE_BOTTOM) return 0;
            ++queries;
            data->rc.bottom -= taskbar;
            return 1;
        case ABM_SETPOS:
            if (fail_set) return 0;
            assigned = data->rc;
            ++sets;
            SendMessageW(data->hWnd, callback, ABN_POSCHANGED, 0);
            return 1;
        case ABM_REMOVE:
            ++removes;
            return 1;
        default:
            return 1;
        }
    }

    static LRESULT CALLBACK AppProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_GETMINMAXINFO && !IsRectEmpty(&assigned)) {
            auto& mm = *reinterpret_cast<MINMAXINFO*>(lp);
            // Apply the negotiated work area to a normal framed application's
            // maximize bounds, preserving the invisible non-client frame.
            mm.ptMaxSize.y = assigned.top - 2 * mm.ptMaxPosition.y;
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
};

static int RunFlowWorkArea() {
    int failed = 0;
    const auto check = [&](bool ok, const char* name) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
        failed += !ok;
    };
    DesktopHostSession host({}, 0);
    if (!mount::DesktopMountTestAccess::Create(host.mount_)) return 2;
    host.state_.monitors = host.MonitorsInDip();
    host.RefreshDockDisplays();
    auto& settings = host.state_.settings;
    settings.dock_enabled = true;
    settings.dock_style = 1;
    settings.dock_hide_mode = settings.dock_position = 0;
    settings.dock_display_mode = live::kDockDisplayPrimary;
    settings.dock_icon_size = 48;
    auto& dock = host.live_data_.dock;
    dock.BuildDemoItems();
    const auto wa = host.DockWorkAreaClient();
    const RECT monitor = host.DockMonitorPx();
    const auto layout = [&] {
        dock.ComputeGeometry(wa, settings, -1, 0, NowAnimMs(), nullptr, 0.016f, 1.0f);
        const double height = (wa.bottom() - static_cast<double>(dock.pill_rect.top)) * host.mount_.CurrentDpi() / 96.0;
        return host.mount_.SurfaceBounds().bottom() - static_cast<LONG>(std::ceil(height));
    };
    const auto sync = [&] { host.SyncFlowWorkAreas(&FlowShell::Send); };
    const auto top = layout();
    FlowShell::taskbar = monitor.bottom - host.mount_.SurfaceBounds().bottom();
    sync();
    check(FlowShell::adds == 0, "headless or inactive sessions leave Explorer alone");
    host.taskbar_control_allowed_ = true;
    sync();
    RECT reserved{};
    check(FlowShell::adds == 1 && FlowShell::sets == 1 && FlowShell::callback &&
          GetWindowRect(FlowShell::window, &reserved) && EqualRect(&reserved, &FlowShell::assigned) &&
          reserved.top == top && reserved.bottom == monitor.bottom - FlowShell::taskbar,
          "the AppBar occupies the actual Flow Bar height and bottom inset at the current DPI");
    std::printf("monitor=%ldx%ld dpi=%u pill_top=%ld shell_work_bottom=%ld reserved=%ld\n",
                monitor.right, monitor.bottom, host.mount_.CurrentDpi(), top, reserved.top, reserved.bottom - reserved.top);
    WNDCLASSW wc{};
    wc.lpfnWndProc = FlowShell::AppProc;
    wc.lpszClassName = L"PulseFlowMaximizedFixture";
    wc.hInstance = GetModuleHandleW(nullptr);
    if (!RegisterClassW(&wc)) return 2;
    const HWND app = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"Maximize test", WS_OVERLAPPEDWINDOW,
                                     20, 20, 720, 580, nullptr, nullptr, wc.hInstance, nullptr);
    if (!app) return 2;
    const auto bottom = [app] {
        RECT rc{};
        GetClientRect(app, &rc);
        POINT pt{0, rc.bottom};
        ClientToScreen(app, &pt);
        return pt.y;
    };
    const RECT saved = FlowShell::assigned;
    FlowShell::assigned = {};
    ShowWindow(app, SW_SHOWMAXIMIZED);
    const LONG before = bottom();
    check(IsZoomed(app) && before > top, "unreserved maximize covers the Flow Bar strip");
    ShowWindow(app, SW_RESTORE);
    FlowShell::assigned = saved;
    ShowWindow(app, SW_SHOWMAXIMIZED);
    const LONG after = bottom();
    std::printf("maximized client bottom before=%ld after=%ld\n", before, after);
    check(IsZoomed(app) && after <= top && after >= top - 2 && host.FlowBarExposed(app, monitor),
          "a maximized window using the negotiated area leaves its bottom controls unobscured");
    DestroyWindow(app);
    RECT work = monitor;
    work.bottom = reserved.top;
    host.flow_work_areas_.IncludeStrip(monitor, work);
    check(work.bottom == reserved.bottom, "desktop geometry adds back its own strip exactly once");
    work.bottom -= 150;
    const auto other = work.bottom;
    host.flow_work_areas_.IncludeStrip(monitor, work);
    check(work.bottom == other, "a different work-area inset is not consumed");
    for (int i = 0; i < 24; ++i) sync();
    check(FlowShell::queries == 2 && FlowShell::sets == 1, "position notifications settle without an AppBar resize loop");
    dock.ComputeGeometry(wa, settings, -1, 0, NowAnimMs(), nullptr, 0.016f, 0.0f);
    sync();
    check(dock.pill_rect.top > wa.bottom() && FlowShell::sets == 1 && FlowShell::assigned.top == top,
          "collapsed animation does not move the reserved work edge");
    settings.dock_icon_size = 64;
    const auto taller = layout();
    host.dock_bar_resizing_ = true;
    sync();
    check(FlowShell::sets == 1, "a live divider drag does not repeatedly resize maximized programs");
    host.dock_bar_resizing_ = false;
    dock.ComputeGeometry(wa, settings, -1, 0, NowAnimMs(), nullptr, 0.016f, 0.35f);
    sync();
    check(taller < top && FlowShell::assigned.top == taller && FlowShell::sets == 2,
          "changing icon size moves the work edge to the new resting top");
    layout();
    sync();
    check(FlowShell::sets == 2 && FlowShell::assigned.top == taller,
          "finishing the animation does not resize applications again");
    const LONG height = FlowShell::assigned.bottom - FlowShell::assigned.top;
    FlowShell::taskbar = 72;
    SendMessageW(FlowShell::window, FlowShell::callback, ABN_POSCHANGED, 0);
    sync();
    check(FlowShell::assigned.bottom == monitor.bottom - 72 && FlowShell::assigned.top == monitor.bottom - 72 - height,
          "a visible taskbar keeps its own space below the Flow Bar");
    SendMessageW(FlowShell::window, RegisterWindowMessageW(L"TaskbarCreated"), 0, 0);
    sync();
    check(FlowShell::adds == 2 && FlowShell::sets == 4, "Explorer restart registers the reservation again");
    settings.dock_hide_mode = 1;
    sync();
    settings.dock_hide_mode = 2;
    sync();
    check(FlowShell::removes == 1 && !host.flow_work_areas_.Strip(monitor) && !IsWindow(FlowShell::window),
          "smart hide and auto hide return the reserved strip");
    settings.dock_hide_mode = 0;
    settings.dock_style = 0;
    sync();
    check(FlowShell::adds == 2, "classic Dock does not reserve Flow Bar space");
    settings.dock_style = 1;
    FlowShell::fail_set = true;
    sync();
    check(!host.flow_work_areas_.Strip(monitor) && FlowShell::removes == 2, "failed negotiation does not leave a phantom inset");
    settings.dock_enabled = false;
    sync();
    FlowShell::fail_set = false;
    settings.dock_enabled = true;
    sync();
    check(host.flow_work_areas_.Strip(monitor) != nullptr, "a re-enabled bar recovers after a failed negotiation");
    settings.active_scene = model::DesktopScene::Present;
    sync();
    check(!host.flow_work_areas_.Strip(monitor), "presentation mode restores the app work area");
    live::FlowWorkAreas screens;
    const RECT left{-1920, 0, 0, 1080};
    FlowShell::taskbar = 0;
    screens.Begin();
    screens.Reserve(left, 60, FlowShell::Send);
    screens.Reserve(monitor, 90, FlowShell::Send);
    screens.End();
    check(screens.Strip(left) && screens.Strip(left)->top == 1020 && screens.Strip(monitor) &&
          screens.Strip(monitor)->top == monitor.bottom - 90, "two screens keep independent physical insets");
    screens.Begin();
    screens.Reserve(left, 60, FlowShell::Send);
    screens.End();
    check(screens.Strip(left) && !screens.Strip(monitor), "changing screens releases the old monitor");
    screens.Clear();
    check(!screens.Strip(left) && !screens.Strip(monitor), "shutdown restores all work areas");
    return failed ? 1 : 0;
}
