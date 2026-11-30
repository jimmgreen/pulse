// shell_actions_test.cpp - Real windows, a real clipboard and a real Explorer paste for the desktop's
// window restore (Dock / taskbar click on a minimized app) and file copy / cut.
#include "host/file_clipboard.h"
#include "host/window_restore.h"
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
namespace {
int g_total = 0, g_failed = 0;
void Check(bool ok, const char* name) {
    ++g_total;
    g_failed += !ok;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
}

template <class F> bool WaitUntil(F f, int ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        if (f()) return true;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        Sleep(10);
    }
    return f();
}

// An app window on its own thread with its own message loop, like any other process's window.
// `busy_ms` delays the loop each time a restore request arrives, like a busy CAD application.
struct AppWindow {
    HWND hwnd = nullptr;
    std::thread thread;
    std::atomic<int> sc_restores{0};
    int busy_ms = 0;
    static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
        auto* self = reinterpret_cast<AppWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (m == WM_NCCREATE) {
            self = static_cast<AppWindow*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (self && m == WM_SYSCOMMAND && (w & 0xFFF0) == SC_RESTORE) self->sc_restores.fetch_add(1);
        if (self && m == WM_WINDOWPOSCHANGING && self->busy_ms) Sleep(self->busy_ms);
        if (m == WM_CLOSE) { DestroyWindow(h); return 0; }
        if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
        return DefWindowProcW(h, m, w, l);
    }
    bool Start(int show, int busy = 0) {
        busy_ms = busy;
        std::atomic<bool> ready{false};
        thread = std::thread([&] {
            WNDCLASSW wc{};
            wc.lpfnWndProc = Proc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"PulseDesktopShellActionsTestApp";
            wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
            RegisterClassW(&wc);
            hwnd = CreateWindowExW(0, wc.lpszClassName, L"Pulse restore test", WS_OVERLAPPEDWINDOW, 200, 160, 640, 420,
                                   nullptr, nullptr, wc.hInstance, this);
            ShowWindow(hwnd, show);
            UpdateWindow(hwnd);
            ready = true;
            MSG msg;
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
        });
        return WaitUntil([&] { return ready.load(); }, 5000) && hwnd;
    }
    void Stop() {
        if (hwnd) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        if (thread.joinable()) thread.join();
    }
};

void RestoreCase(int show, int busy_ms, const char* name_state, const char* name_once) {
    AppWindow app;
    if (!app.Start(show, busy_ms)) { Check(false, "test window created"); return; }
    const bool was_zoomed = IsZoomed(app.hwnd) != FALSE;
    RECT normal_before{};
    WINDOWPLACEMENT wp{sizeof(wp)};
    GetWindowPlacement(app.hwnd, &wp);
    normal_before = wp.rcNormalPosition;
    ShowWindowAsync(app.hwnd, SW_MINIMIZE);
    std::printf("    . minimizing\n");
    const bool minimized = WaitUntil([&] { return IsIconic(app.hwnd) != FALSE; }, 3000);
    app.sc_restores = 0;
    const bool started = pulse::desktop::RestoreMinimizedWindow(app.hwnd);
    WaitUntil([&] { return !IsIconic(app.hwnd); }, 3000);
    Sleep(400 + busy_ms * 2); // anything still queued for the window arrives now
    WINDOWPLACEMENT after{sizeof(after)};
    GetWindowPlacement(app.hwnd, &after);
    const bool state_ok = minimized && started && !IsIconic(app.hwnd) && (IsZoomed(app.hwnd) != FALSE) == was_zoomed &&
                          EqualRect(&after.rcNormalPosition, &normal_before);
    std::printf("    zoomed before=%d after=%d iconic=%d sc_restore=%d\n", was_zoomed ? 1 : 0, IsZoomed(app.hwnd) ? 1 : 0,
                IsIconic(app.hwnd) ? 1 : 0, app.sc_restores.load());
    Check(state_ok, name_state);
    Check(app.sc_restores.load() == 0, name_once);
    app.Stop();
}

std::vector<std::wstring> ClipboardFiles(DWORD& effect) {
    std::vector<std::wstring> out;
    effect = 0;
    bool opened = false;
    for (int i = 0; i < 40 && !(opened = OpenClipboard(nullptr) != FALSE); ++i) Sleep(5);
    if (!opened) return out;
    if (HANDLE h = GetClipboardData(CF_HDROP)) {
        auto drop = static_cast<HDROP>(h);
        const UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < n; ++i) {
            wchar_t buf[MAX_PATH * 4]{};
            DragQueryFileW(drop, i, buf, ARRAYSIZE(buf));
            out.push_back(buf);
        }
    }
    if (HANDLE h = GetClipboardData(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT))) {
        if (auto* p = static_cast<DWORD*>(GlobalLock(h))) { effect = *p; GlobalUnlock(h); }
    }
    CloseClipboard();
    return out;
}

// Explorer's own paste (the folder's "paste" verb), from a separate process like any other app.
// `probe` is a path that exists once the paste has landed; the helper waits for it before exiting,
// because the shell copies on a background thread of the pasting process.
bool ShellPaste(const fs::path& folder, const fs::path& probe) {
    std::wstring cmd = L"powershell.exe -NoProfile -STA -ExecutionPolicy Bypass -Command \"$d='" + folder.wstring() +
                       L"'; $p='" + probe.wstring() +
                       L"'; (New-Object -ComObject Shell.Application).NameSpace($d).Self.InvokeVerb('paste'); "
                       L"for ($i = 0; $i -lt 150 -and -not (Test-Path -LiteralPath $p); $i++) { Start-Sleep -Milliseconds 100 }; "
                       L"Start-Sleep -Milliseconds 500\"";
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return false;
    // Keep this thread's messages moving while the other process reads the clipboard.
    const bool exited = WaitUntil([&] { return WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0; }, 30000);
    if (!exited) TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return exited;
}

void Write(const fs::path& p, const std::string& text) { std::ofstream(p, std::ios::binary) << text; }
std::string Read(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

struct SavedText {
    bool had = false;
    std::wstring text;
    SavedText() {
        if (!OpenClipboard(nullptr)) return;
        if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
            if (auto* p = static_cast<const wchar_t*>(GlobalLock(h))) { text = p; had = true; GlobalUnlock(h); }
        }
        CloseClipboard();
    }
    ~SavedText() {
        if (!had || !OpenClipboard(nullptr)) return;
        EmptyClipboard();
        if (HGLOBAL m = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t))) {
            std::memcpy(GlobalLock(m), text.c_str(), (text.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(m);
            if (!SetClipboardData(CF_UNICODETEXT, m)) GlobalFree(m);
        }
        CloseClipboard();
    }
};
} // namespace

int wmain() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    std::printf("== restore a minimized window once\n");
    RestoreCase(SW_SHOWMAXIMIZED, 0, "maximized window comes back maximized", "maximized window gets no second SC_RESTORE");
    RestoreCase(SW_SHOWMAXIMIZED, 120, "busy maximized window comes back maximized", "busy maximized window gets no second SC_RESTORE");
    RestoreCase(SW_SHOWNORMAL, 0, "normal window comes back at its normal size", "normal window gets no second SC_RESTORE");
    {
        AppWindow app;
        app.Start(SW_SHOWMAXIMIZED);
        Check(!pulse::desktop::RestoreMinimizedWindow(app.hwnd) && IsZoomed(app.hwnd), "a window that is not minimized is left alone");
        app.Stop();
        Check(!pulse::desktop::RestoreMinimizedWindow(nullptr), "no window: nothing to restore");
    }

    {
        // For the record: what the previous ShowWindowAsync + "still iconic" SC_RESTORE pair did.
        AppWindow app;
        app.Start(SW_SHOWMAXIMIZED, 120);
        ShowWindowAsync(app.hwnd, SW_MINIMIZE);
        WaitUntil([&] { return IsIconic(app.hwnd) != FALSE; }, 3000);
        ShowWindowAsync(app.hwnd, SW_RESTORE);
        const bool still_iconic = IsIconic(app.hwnd) != FALSE;
        if (still_iconic) PostMessageW(app.hwnd, WM_SYSCOMMAND, SC_RESTORE, 0);
        WaitUntil([&] { return !IsIconic(app.hwnd) && app.sc_restores.load() > 0; }, 3000);
        Sleep(600);
        std::printf("[INFO] old double restore: iconic right after ShowWindowAsync=%d, second SC_RESTORE sent=%d, maximized afterwards=%d\n",
                    still_iconic ? 1 : 0, app.sc_restores.load(), IsZoomed(app.hwnd) ? 1 : 0);
        app.Stop();
    }

    std::printf("== files on the clipboard\n");
    SavedText saved;
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    const fs::path base = fs::path(tmp) / (L"pulse-desk-clip-" + std::to_wstring(GetCurrentProcessId()));
    fs::remove_all(base);
    const fs::path src = base / L"桌面 src", dst = base / L"dst", dst2 = base / L"dst2";
    fs::create_directories(src / L"文件夹 a");
    fs::create_directories(dst);
    fs::create_directories(dst2);
    Write(src / L"报告 1.txt", "report-1");
    Write(src / L"文件夹 a" / L"inner.txt", "inner");
    HWND owner = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);

    const std::vector<std::wstring> items{(src / L"报告 1.txt").wstring(), (src / L"文件夹 a").wstring()};
    Check(!pulse::desktop::WriteFilesToClipboard(nullptr, items, false), "no owner window: refused instead of a failing write");
    Check(!pulse::desktop::WriteFilesToClipboard(owner, {}, false), "nothing selected: clipboard untouched");
    Check(pulse::desktop::WriteFilesToClipboard(owner, items, false), "copy writes the clipboard");
    DWORD effect = 0;
    auto files = ClipboardFiles(effect);
    Check(files == items, "CF_HDROP lists the file and the folder (Unicode names kept)");
    Check(effect == DROPEFFECT_COPY, "copy publishes DROPEFFECT_COPY");
    std::printf("    . shell paste (copy)\n");
    Check(ShellPaste(dst, dst / L"文件夹 a" / L"inner.txt") && WaitUntil([&] { return fs::exists(dst / L"报告 1.txt") && fs::exists(dst / L"文件夹 a" / L"inner.txt"); }, 15000),
          "Explorer paste copies the file and the folder");
    Check(Read(dst / L"报告 1.txt") == "report-1" && Read(dst / L"文件夹 a" / L"inner.txt") == "inner", "pasted contents match");
    Check(fs::exists(src / L"报告 1.txt") && fs::exists(src / L"文件夹 a"), "copy keeps the originals");

    Check(pulse::desktop::WriteFilesToClipboard(owner, {items[0]}, true), "cut writes the clipboard");
    files = ClipboardFiles(effect);
    Check(files.size() == 1 && files[0] == items[0] && effect == DROPEFFECT_MOVE, "cut publishes DROPEFFECT_MOVE");
    std::printf("    . shell paste (move)\n");
    Check(ShellPaste(dst2, dst2 / L"报告 1.txt") && WaitUntil([&] { return fs::exists(dst2 / L"报告 1.txt") && !fs::exists(src / L"报告 1.txt"); }, 15000),
          "Explorer paste of a cut moves the file");
    Check(Read(dst2 / L"报告 1.txt") == "report-1", "moved contents match");

    DestroyWindow(owner);
    fs::remove_all(base);
    std::printf("Shell actions: %d cases, %d failures\n", g_total, g_failed);
    return g_failed ? 1 : 0;
}
