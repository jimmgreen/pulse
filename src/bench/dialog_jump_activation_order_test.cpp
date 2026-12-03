// Run on a non-input desktop. Only the foreground reading is controlled;
// the hook callback, timer handler, HWND visibility and detach path are real.
#include <windows.h>
#include <cstdio>
static HWND test_foreground;
static HWND CurrentTestForeground() { return test_foreground; }
#define GetForegroundWindow CurrentTestForeground
#include "../app/dialog_jump.cpp"
#undef GetForegroundWindow

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 2;
    wchar_t name[256]{};
    DWORD bytes = 0;
    if (!GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, name, sizeof(name), &bytes) ||
        wcsncmp(name, L"Pulse.Matrix.", 13) != 0) return 2;
    FILE* log = nullptr;
    if (_wfopen_s(&log, argv[1], L"w") || !log) return 2;
    using namespace pulse::app;
    int failures = 0;
    auto check = [&](bool ok, const char* label) {
        std::fprintf(log, "[%s] %s\n", ok ? "PASS" : "FAIL", label);
        failures += !ok;
    };
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 2;
    {
        DialogJump::Impl f;
        t_impl = &f;
        f.instance = GetModuleHandleW(nullptr);
        auto window = [&] {
            return CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"",
                WS_POPUP, 50, 50, 480, 200, nullptr, nullptr, f.instance, nullptr);
        };
        f.bar.hwnd = window();
        f.list.hwnd = window();
        const HWND dialog = window();
        if (!dialog || !f.bar.hwnd || !f.list.hwnd) return 2;
        ShowWindow(dialog, SW_SHOWNOACTIVATE);
        ShowWindow(f.bar.hwnd, SW_SHOWNOACTIVATE);
        f.dlg.dialog = dialog;
        test_foreground = f.bar.hwnd;
        DialogJump::Impl::OnForeground(nullptr, EVENT_SYSTEM_FOREGROUND, GetDesktopWindow(),
            OBJID_WINDOW, CHILDID_SELF, 0, 0);
        check(f.dlg.dialog == dialog && IsWindowVisible(f.bar.hwnd),
            "stale foreground event preserves current jump bar and attachment");
        f.dlg.dialog = dialog;
        f.hotkey = true; // Do not register a system hotkey in this fixture.
        ShowWindow(f.bar.hwnd, SW_HIDE);
        test_foreground = dialog;
        f.HandleBar(f.bar.hwnd, WM_TIMER, 9, 0);
        check(f.dlg.dialog == dialog && IsWindowVisible(f.bar.hwnd),
            "hidden attached bar is restored when its dialog is current");
        ShowWindow(f.bar.hwnd, SW_SHOWNOACTIVATE);
        test_foreground = GetDesktopWindow();
        // Timer 9 is the reconciliation tick; timer 8 belongs to classic navigation.
        f.HandleBar(f.bar.hwnd, WM_TIMER, 9, 0);
        check(!f.dlg.dialog && !IsWindowVisible(f.bar.hwnd),
            "missed switch-away is reconciled without another foreground notification");
        f.Detach();
        if (f.field_brush) DeleteObject(f.field_brush);
        if (f.edit_font) DeleteObject(f.edit_font);
        f.bar.comp.reset();
        DestroyWindow(dialog);
        DestroyWindow(f.list.hwnd);
        DestroyWindow(f.bar.hwnd);
        t_impl = nullptr;
    }
    CoUninitialize();
    std::fclose(log);
    return failures ? 1 : 0;
}
