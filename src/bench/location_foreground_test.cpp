// The private desktop has no system foreground window. Supply only that observation;
// the application code still classifies, promotes and unpins actual Win32 windows.
#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <cstdio>
#include <string>


namespace {
HWND observed_foreground = nullptr;
HWND ObservedForeground() { return observed_foreground; }
}
#define GetForegroundWindow ObservedForeground
#include "../app/location_foreground.cpp"
#undef GetForegroundWindow

namespace {
constexpr auto kWindowClass = L"Pulse.Location.OrderProbe";
int failures = 0;
unsigned inactive = 0;

void Check(bool pass, const char* label) {
    std::printf("[%s] %s\n", pass ? "PASS" : "FAIL", label);
    if (!pass) ++failures;
}
LRESULT CALLBACK WindowProc(HWND w, UINT m, WPARAM p, LPARAM l) {
    if (m == WM_ACTIVATE && LOWORD(p) == WA_INACTIVE) ++inactive;
    if (m == WM_DESTROY) return 0;
    return DefWindowProcW(w, m, p, l);
}
bool Register() {
    WNDCLASSW type{};
    type.lpszClassName = kWindowClass;
    type.lpfnWndProc = WindowProc;
    type.hInstance = GetModuleHandleW(nullptr);
    return RegisterClassW(&type) != 0;
}
HWND Window(const wchar_t* title, int x, int y, int width, int height) {
    return CreateWindowExW(0, kWindowClass, title, WS_POPUP | WS_VISIBLE,
        x, y, width, height, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
}
int Child(const wchar_t* title) {
    if (!Register()) return 2;
    HWND window = Window(title, 0, 0, 40, 40);
    if (!window) return 2;
    MSG m{};
    while (IsWindow(window) && GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return 0;
}
struct Caller {
    HWND window = nullptr;
    PROCESS_INFORMATION process{};
    bool Start(std::wstring& desktop, const wchar_t* suffix) {
        wchar_t exe[32768]{};
        if (!GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe))) return false;
        const auto title = desktop + suffix;
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --caller " + title;
        STARTUPINFOW startup{sizeof(startup)};
        startup.lpDesktop = desktop.data();
        if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                nullptr, nullptr, &startup, &process)) return false;
        for (int i = 0; i < 300 && !window; ++i) {
            HWND candidate = FindWindowW(kWindowClass, title.c_str());
            DWORD pid = 0;
            if (candidate && GetWindowThreadProcessId(candidate, &pid) && pid == process.dwProcessId)
                window = candidate;
            if (!window) Sleep(10);
        }
        return window != nullptr;
    }
    ~Caller() {
        if (!process.hProcess) return;
        if (window) PostMessageW(window, WM_CLOSE, 0, 0);
        if (WaitForSingleObject(process.hProcess, 2000) != WAIT_OBJECT_0) {
            TerminateProcess(process.hProcess, 2);
            WaitForSingleObject(process.hProcess, 2000);
        }
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
};
bool Topmost(HWND window) {
    return (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
}
bool Above(HWND first, HWND second) {
    if (!IsWindow(first) || !IsWindow(second)) return false;
    for (HWND w = GetTopWindow(nullptr); w; w = GetWindow(w, GW_HWNDNEXT)) {
        if (w == first) return true;
        if (w == second) return false;
    }
    return false;
}
void PumpFor(DWORD ms) {
    const auto until = GetTickCount64() + ms;
    do {
        MSG m{};
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        Sleep(5);
    } while (GetTickCount64() < until);
}
int Run(std::wstring& desktop) {
    if (!Register()) return 2;
    Caller blocker, other;
    if (!blocker.Start(desktop, L"_caller") || !other.Start(desktop, L"_other")) return 2;
    POINT origin{};
    MONITORINFO info{sizeof(info)};
    if (!GetMonitorInfoW(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY), &info)) return 2;
    const auto screen = info.rcMonitor;
    const int width = screen.right - screen.left, height = screen.bottom - screen.top;
    struct Case {
        const char* name;
        int inset;
        bool small_overlay, top, pinned, changed, denied;
    };
    const Case cases[] = {
        {"fullscreen topmost", 0, false, true, false, false, false},
        {"near-fullscreen topmost", 8, false, true, false, false, false},
        {"ordinary non-topmost", 8, false, false, false, false, false},
        {"small floating topmost", 0, true, true, false, false, false},
        {"pre-pinned target", 0, false, true, true, false, false},
        {"user moved to another application", 0, false, true, false, true, false},
        {"Windows denied activation", 0, false, true, false, false, true},
    };
    for (const auto& c : cases) {
        HWND sink = Window(L"deactivate target", screen.left, screen.top, 50, 50);
        HWND target = Window(L"reveal target", screen.left + width/4, screen.top + height/4,
            width/2, height/2);
        if (!sink || !target) return 2;
        SetActiveWindow(target);
        if (c.pinned) SetWindowPos(target, HWND_TOPMOST, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        // Drop the previous case's band before moving this foreign process's window.
        SetWindowPos(blocker.window, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SetWindowPos(blocker.window, c.top ? HWND_TOPMOST : HWND_TOP,
            screen.left + (c.small_overlay ? width/3 : c.inset), screen.top + (c.small_overlay ? height/3 : c.inset),
            c.small_overlay ? width/6 : width - 2*c.inset, c.small_overlay ? height/6 : height - 2*c.inset,
            SWP_NOACTIVATE | SWP_SHOWWINDOW);
        std::printf("case: %s\n", c.name);
        Check(Above(blocker.window, target) && Topmost(blocker.window) == c.top &&
            Topmost(target) == c.pinned, "real caller initially covers target");
        observed_foreground = blocker.window;
        auto captured = pulse::app::CaptureLocationActivation();
        Check(captured.previous == blocker.window && captured.pid == blocker.process.dwProcessId,
            "production capture records external caller PID");
        observed_foreground = c.changed ? other.window : c.denied ? blocker.window : target;
        pulse::app::FinishLocationActivation(target, captured);
        const bool immediate_above = Above(target, blocker.window);
        PumpFor(200);
        const bool should_be_above = !c.small_overlay && !c.changed && !c.denied;
        const bool should_pin = c.top && should_be_above;
        std::printf("  immediate=%d after=%d target_pin=%d caller_pin=%d expected_above=%d expected_pin=%d\n",
            immediate_above, Above(target, blocker.window), Topmost(target), Topmost(blocker.window),
            should_be_above, should_pin);
        Check(Above(target, blocker.window) == should_be_above && Topmost(target) == should_pin,
            "actual target order and band follow activation and coverage");
        const unsigned before = inactive;
        SetActiveWindow(sink); // Win32 generates WM_ACTIVATE(WA_INACTIVE) for the target.
        PumpFor(20);
        Check(inactive > before && GetActiveWindow() == sink, "real window deactivation delivered");
        Check(Topmost(target) == c.pinned && Topmost(blocker.window) == c.top,
            "temporary pin released; pre-existing pins and foreign style untouched");
        DestroyWindow(target);
        DestroyWindow(sink);
    }
    {
        HWND target = Window(L"delayed activation", screen.left + width / 4,
            screen.top + height / 4, width / 2, height / 2);
        if (!target) return 2;
        SetWindowPos(blocker.window, HWND_TOPMOST, screen.left, screen.top, width, height,
            SWP_NOACTIVATE | SWP_SHOWWINDOW);
        observed_foreground = blocker.window;
        const auto captured = pulse::app::CaptureLocationActivation();
        observed_foreground = nullptr;
        pulse::app::FinishLocationActivation(target, captured);
        PumpFor(125);
        Check(!Topmost(target) && Above(blocker.window, target),
            "a transient null foreground never crosses the topmost band");
        observed_foreground = target;
        PumpFor(150);
        Check(Topmost(target) && Above(target, blocker.window),
            "delayed confirmation promotes using the real UI-thread timer");
        SetWindowPos(blocker.window, nullptr, screen.left, screen.top, width / 8, height / 8,
            SWP_NOACTIVATE | SWP_NOZORDER);
        PumpFor(1250);
        Check(!Topmost(target) && Topmost(blocker.window),
            "when the blocker shrinks the timer unpins the still-active target");
        DestroyWindow(target);
    }
    return failures ? 1 : 0;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    // Available on the project's Win8.1 baseline; all fixture geometry uses
    // the same primary monitor and the same system-DPI coordinate space.
    SetProcessDPIAware();
    if (argc == 3 && std::wstring(argv[1]) == L"--caller") return Child(argv[2]);
    if (argc != 1) return 2;
    std::wstring name = L"PulseLocationOrder_" + std::to_wstring(GetCurrentProcessId());
    HDESK original = GetThreadDesktop(GetCurrentThreadId());
    HDESK desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desktop || !SetThreadDesktop(desktop)) return 2;
    const int result = Run(name);
    SetThreadDesktop(original);
    CloseDesktop(desktop);
    return result;
}
