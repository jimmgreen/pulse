#include <windows.h>
#include <string>

namespace {
WNDPROC native_proc = nullptr;
LRESULT CALLBACK FixtureProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    // Arrange each case on the window's own GUI queue, after preceding asynchronous SW_RESTORE / Z requests.
    if (msg == WM_APP + 150) {
        return SetWindowPos(w, reinterpret_cast<HWND>(wp), 0, 0, 0, 0,
                            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    return CallWindowProcW(native_proc, w, msg, wp, lp);
}
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR args, int) {
    // Even a Shell/Explorer-brokered launch must join the test desktop before showing any UI.
    wchar_t exe[32768]{};
    GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
    const std::wstring path(exe);
    const bool cover = args && *args;
    const auto dash = path.rfind(L'-');
    if (!cover && dash == std::wstring::npos) return 2;
    const DWORD id = wcstoul(cover ? args : path.c_str() + dash + 1, nullptr, 10);
    if (!id) return 2;
    auto name = L"PulseDockFrontTest-" + std::to_wstring(id);
    auto desktop = OpenDesktopW(name.c_str(), 0, FALSE, GENERIC_READ | GENERIC_WRITE | DESKTOP_CREATEWINDOW);
    if (!desktop || !SetThreadDesktop(desktop)) return 3;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint({0,0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    auto r = mi.rcMonitor;
    if (!cover) { Sleep(350); InflateRect(&r, -100, -100); }
    HWND hwnd = CreateWindowExW(cover ? WS_EX_TOPMOST : WS_EX_APPWINDOW, L"STATIC",
        cover ? L"Pulse Dock previous app" : L"Pulse Dock selected app", WS_POPUP | WS_CAPTION,
        r.left,r.top,r.right-r.left,r.bottom-r.top,nullptr,nullptr,nullptr,nullptr);
    if (!hwnd) return 4;
    native_proc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(FixtureProc)));
    if (cover) CreateWindowExW(0, L"STATIC", L"Pulse Dock other app", WS_POPUP,
        20,20,200,180,nullptr,nullptr,nullptr,nullptr);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    const auto end = GetTickCount64()+45000;
    while (IsWindow(hwnd) && GetTickCount64()<end) {
        MSG msg{};
        while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) DispatchMessageW(&msg);
        MsgWaitForMultipleObjects(0,nullptr,FALSE,50,QS_ALLINPUT);
    }
    return 0;
}
