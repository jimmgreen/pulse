#pragma once

bool DesktopPreviewHostTestPeer::PreviewReuseChecks(DesktopHostSession& host, HWND one, HWND two) {
    const auto check = [](bool ok, const char* what) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
        return ok;
    };
    const auto calls = [](trace::Stage stage) {
        return (*trace::active)[static_cast<size_t>(stage)].calls;
    };
    const auto registrations = [&] { return calls(trace::Stage::PreviewRegister); };
    const auto updates = [&] { return calls(trace::Stage::PreviewUpdate); };
    auto& preview = host.dock_preview_;
    preview.Close();
    const auto geo = host.BuildDockStackRequest(0);
    overlays::DockWindowPreviewRequest request{};
    request.key = L"sample:reuse";
    request.windows = {one, two};
    request.icon_screen = geo.icon_screen;
    request.work_screen = geo.work_screen;
    request.scale = geo.scale;
    const auto active = GetActiveWindow(), focus = GetFocus();
    const auto show = [&] {
        return preview.Show(request) && preview.IsOpenFor(request.key) && IsWindowVisible(preview.Hwnd()) &&
               preview.Layout().shown == 2 && preview.Windows() == request.windows;
    };
    const auto initial = registrations(), initial_updates = updates();
    if (!check(show() && registrations() == initial + 2 && updates() == initial_updates + 2,
               "two live windows register and display two DWM thumbnails")) return false;
    const auto handle = preview.Hwnd();
    const auto reused = calls(trace::Stage::PreviewReuse);
    preview.HideAfterHover();
    if (!check(!preview.IsOpen() && !IsWindowVisible(handle) && show() && preview.Hwnd() == handle &&
               registrations() == initial + 2 && updates() == initial_updates + 2 &&
               calls(trace::Stage::PreviewReuse) == reused + 1 && GetActiveWindow() == active && GetFocus() == focus,
               "quick return revalidates live thumbnails without registering, uploading or activating")) return false;
    preview.HideAfterHover();
    request.scale = request.scale == 1.f ? 1.5f : 1.f;
    if (!check(show() && registrations() == initial + 2 && updates() == initial_updates + 4,
               "a DPI change updates both preview destinations on reuse")) return false;
    preview.HideAfterHover();
    std::swap(request.windows[0], request.windows[1]);
    if (!check(show() && registrations() == initial + 4,
               "reordered windows cannot reuse the previous card order")) return false;
    preview.HideAfterHover();
    request.key = L"sample:other";
    if (!check(show() && registrations() == initial + 6, "a different app always gets fresh thumbnails")) return false;
    preview.HideAfterHover();
    ShowWindow(one, SW_SHOWMINNOACTIVE);
    const bool minimized = IsIconic(one) && show() && registrations() == initial + 8;
    ShowWindow(one, SW_SHOWNOACTIVATE);
    if (!check(minimized && !IsIconic(one), "minimizing a source invalidates the retained group")) return false;
    preview.HideAfterHover();
    if (!check(show() && registrations() == initial + 10, "a minimized group is never retained")) return false;
    preview.HideAfterHover();
    preview.Close();
    if (!check(show() && registrations() == initial + 12, "explicit close immediately discards retained handles"))
        return false;
    preview.HideAfterHover();
    const auto before_release = calls(trace::Stage::PreviewRelease);
    const auto deadline = GetTickCount64() + 5000;
    while (calls(trace::Stage::PreviewRelease) == before_release && GetTickCount64() < deadline) {
        MSG msg{};
        if (PeekMessageW(&msg, handle, WM_TIMER, WM_TIMER, PM_REMOVE)) DispatchMessageW(&msg);
        else Sleep(10);
    }
    if (!check(calls(trace::Stage::PreviewRelease) == before_release + 1 && !IsWindowVisible(handle) &&
               show() && registrations() == initial + 14, "hidden group expires via the preview timer"))
        return false;
    preview.Close();

    const HWND transient = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"Transient", WS_OVERLAPPEDWINDOW,
                                            48, 48, 320, 240, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!transient) return false;
    ShowWindow(transient, SW_SHOWNOACTIVATE);
    render::DockBarItem item{};
    item.windows = request.windows = {one, transient};
    const bool pair = show();
    preview.HideAfterHover();
    if (!DestroyWindow(transient)) return false;
    request.windows = host.DockPreviewWindows(item);
    const auto prior = registrations();
    if (!check(pair && request.windows == std::vector<HWND>{one} && preview.Show(request) &&
               preview.Windows() == request.windows && preview.Layout().shown == 1 && registrations() == prior + 1,
               "a window closed while hidden leaves no stale thumbnail on return")) return false;
    preview.Close();
    return true;
}
