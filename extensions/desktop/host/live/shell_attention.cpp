#include "host/live/shell_attention.h"

#include <algorithm>

namespace pulse::desktop::live {

namespace {
HWND RootOf(HWND h) noexcept {
    HWND r = h ? GetAncestor(h, GA_ROOTOWNER) : nullptr;
    return r ? r : h;
}
bool SameExe(const std::wstring& a, const std::wstring& b) noexcept {
    return !a.empty() && !b.empty() && _wcsicmp(a.c_str(), b.c_str()) == 0;
}
} // namespace

bool ResolveWindowProcess(HWND hwnd, DWORD& pid, std::wstring& exe_path) noexcept {
    pid = 0;
    exe_path.clear();
    if (!hwnd) return false;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return false;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return true; // pid alone still matches a tray icon of the same process
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = ARRAYSIZE(buf);
    if (QueryFullProcessImageNameW(p, 0, buf, &n)) exe_path.assign(buf, n);
    CloseHandle(p);
    return true;
}

bool ShellAttentionTracker::Erase(HWND hwnd, DWORD pid) {
    const size_t before = entries_.size();
    std::erase_if(entries_, [&](const Entry& e) { return e.hwnd == hwnd || (pid && e.pid == pid); });
    return entries_.size() != before;
}

bool ShellAttentionTracker::OnShellHook(UINT code, HWND hwnd, uint64_t now_ms, DWORD pid,
                                        const std::wstring& exe_path) {
    if (!hwnd) return false;
    switch (code) {
    case kShellHookFlash: {
        for (auto& e : entries_) {
            if (e.hwnd == hwnd) {
                e.lit = true;
                e.last_ms = now_ms;
                return false;
            }
        }
        if (!pid) return false;
        entries_.push_back({hwnd, pid, exe_path, true, now_ms});
        return true;
    }
    case HSHELL_REDRAW:
        // The off half of a flash (also sent for title changes, which never start attention).
        for (auto& e : entries_) {
            if (e.hwnd == hwnd) {
                e.lit = false;
                e.last_ms = now_ms;
            }
        }
        return false;
    case HSHELL_WINDOWACTIVATED:
    case HSHELL_RUDEAPPACTIVATED:
    case HSHELL_WINDOWDESTROYED: {
        // Answering one window of an app answers the app (QQ and 微信 run several processes).
        DWORD owner = 0;
        for (const auto& e : entries_) {
            if (e.hwnd == hwnd) owner = e.pid;
        }
        return Erase(hwnd, code == HSHELL_WINDOWDESTROYED ? 0 : owner);
    }
    default:
        return false;
    }
}

bool ShellAttentionTracker::Prune(uint64_t now_ms, HWND foreground) {
    const HWND fg_root = RootOf(foreground);
    DWORD fg_pid = 0;
    if (foreground) GetWindowThreadProcessId(foreground, &fg_pid);
    const size_t before = entries_.size();
    std::erase_if(entries_, [&](const Entry& e) {
        if (!IsWindow(e.hwnd)) return true;
        if (fg_root && (RootOf(e.hwnd) == fg_root || (fg_pid && fg_pid == e.pid))) return true;
        return !e.lit && now_ms >= e.last_ms + kSettleMs;
    });
    return entries_.size() != before;
}

bool ShellAttentionTracker::Matches(const DockTrayApp& app) const {
    for (const auto& e : entries_) {
        if ((app.pid && app.pid == e.pid) || SameExe(app.exe_path, e.exe_path)) return true;
    }
    return false;
}

bool ShellAttentionTracker::ClearApp(const DockTrayApp& app) {
    const size_t before = entries_.size();
    std::erase_if(entries_, [&](const Entry& e) {
        return (app.pid && app.pid == e.pid) || SameExe(app.exe_path, e.exe_path);
    });
    return entries_.size() != before;
}

namespace {
bool EntryOnWindows(const ShellAttentionTracker::Entry& e, const std::vector<HWND>& windows,
                    const std::vector<DWORD>& pids) noexcept {
    const HWND root = RootOf(e.hwnd);
    for (HWND w : windows) {
        if (w == e.hwnd || w == root) return true;
    }
    return e.pid && std::find(pids.begin(), pids.end(), e.pid) != pids.end();
}
std::vector<DWORD> PidsOf(const std::vector<HWND>& windows) {
    std::vector<DWORD> pids;
    for (HWND w : windows) {
        DWORD pid = 0;
        if (w && GetWindowThreadProcessId(w, &pid) && pid &&
            std::find(pids.begin(), pids.end(), pid) == pids.end()) {
            pids.push_back(pid);
        }
    }
    return pids;
}
} // namespace

bool ShellAttentionTracker::MatchesWindows(const std::vector<HWND>& windows) const {
    if (windows.empty() || entries_.empty()) return false;
    const std::vector<DWORD> pids = PidsOf(windows);
    for (const auto& e : entries_) {
        if (EntryOnWindows(e, windows, pids)) return true;
    }
    return false;
}

bool ShellAttentionTracker::ClearWindows(const std::vector<HWND>& windows) {
    if (windows.empty() || entries_.empty()) return false;
    const std::vector<DWORD> pids = PidsOf(windows);
    const size_t before = entries_.size();
    std::erase_if(entries_, [&](const Entry& e) { return EntryOnWindows(e, windows, pids); });
    return entries_.size() != before;
}

bool ShellHookWindow::Start(Callback cb) {
    if (hwnd_) return true;
    static const wchar_t kClass[] = L"PulseDesktopShellHook";
    WNDCLASSW wc{};
    wc.lpfnWndProc = &ShellHookWindow::Proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClass;
    RegisterClassW(&wc); // fails harmlessly when already registered
    // A hidden top-level tool window: message-only windows cannot receive shell hook messages.
    hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kClass, L"", WS_POPUP, 0, 0, 0, 0,
                            nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd_) return false;
    SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    shell_msg_ = RegisterWindowMessageW(L"SHELLHOOK");
    cb_ = std::move(cb);
    if (!shell_msg_ || !RegisterShellHookWindow(hwnd_)) {
        Stop();
        return false;
    }
    return true;
}

void ShellHookWindow::Stop() noexcept {
    if (!hwnd_) return;
    DeregisterShellHookWindow(hwnd_);
    SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
    cb_ = nullptr;
}

LRESULT CALLBACK ShellHookWindow::Proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<ShellHookWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (self && m == self->shell_msg_ && self->cb_) {
        self->cb_(static_cast<UINT>(wp), reinterpret_cast<HWND>(lp));
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

} // namespace pulse::desktop::live
