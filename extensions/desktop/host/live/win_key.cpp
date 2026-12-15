#include "host/live/win_key.h"

#include <condition_variable>
#include <mutex>
#include <string>

namespace pulse::desktop::live {

namespace {

constexpr ULONG_PTR kSyntheticKey = 0x50554C53;  // 'PULS': our own placeholder and release
constexpr DWORD kMenuMaskKey = 0xE8;             // unassigned: tells Windows the Windows key was used
constexpr UINT kRehookMs = 10000;                // Windows drops a hook that once ran slow, silently

std::atomic<WinKeyHook*> g_hook{nullptr};

bool StartsWithI(std::wstring_view s, std::wstring_view prefix) noexcept {
    return s.size() >= prefix.size() && _wcsnicmp(s.data(), prefix.data(), prefix.size()) == 0;
}

INPUT Key(DWORD vk, DWORD scan, bool extended, bool up) noexcept {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = static_cast<WORD>(vk);
    in.ki.wScan = static_cast<WORD>(scan);
    in.ki.dwFlags = (extended ? KEYEVENTF_EXTENDEDKEY : 0u) | (up ? KEYEVENTF_KEYUP : 0u);
    in.ki.dwExtraInfo = kSyntheticKey;
    return in;
}

DWORD IntegrityOf(HANDLE token) noexcept {
    DWORD len = 0;
    GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &len);
    if (!len) return 0;
    std::string buf(len, '\0');
    if (!GetTokenInformation(token, TokenIntegrityLevel, buf.data(), len, &len)) return 0;
    const auto* label = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf.data());
    const DWORD n = *GetSidSubAuthorityCount(label->Label.Sid);
    return n ? *GetSidSubAuthority(label->Label.Sid, n - 1) : 0;
}

} // namespace

WinKeyAction StepWinKey(WinKeyState& s, DWORD vk, bool down, bool win_async_down, bool pass_through, bool modified,
                        bool injected, bool numbers, bool alone) noexcept {
    const bool win = IsWindowsKey(vk);
    if (win && injected) return {};
    // A release we never saw (the hook was skipped): start over. The current event is not in the async state yet.
    if (s.key != 0 && (vk != s.key || down) && !win_async_down) s = {};
    if (s.digit && vk != s.digit && (!s.key || (!win && down))) s.digit = 0;
    if (win && down) {
        if (!s.key) {
            s.key = vk;
            s.use = pass_through || modified ? WinKeyUse::Forwarded : WinKeyUse::Alone;
        } else if (vk != s.key) {
            s.use = WinKeyUse::Forwarded;   // both Windows keys
        }
        return {};
    }
    if (win) {
        if (vk != s.key) return {};
        const WinKeyUse use = s.use;
        s.key = 0;
        WinKeyAction a;
        a.mask_release = use == WinKeyUse::Digit;
        if (alone && use == WinKeyUse::Alone) a.notify = 0;
        return a;
    }
    // The digit's own release (and auto-repeat) after we took its press.
    if (s.digit && vk == s.digit && !injected) {
        if (!down) s.digit = 0;
        WinKeyAction a;
        a.swallow = true;
        return a;
    }
    if (!down || !s.key || s.use == WinKeyUse::Forwarded) return {};
    if (numbers && vk >= '1' && vk <= '9' && !modified && !injected) {
        s.use = WinKeyUse::Digit;
        s.digit = vk;
        WinKeyAction a;
        a.swallow = true;
        a.notify = static_cast<int>(vk - '0');
        return a;
    }
    s.use = WinKeyUse::Forwarded;   // Win + anything else is Windows' (Win + E, Win + D, Win + Shift + S ...)
    return {};
}

int DockItemForNumber(const DockNumberItem* items, size_t count, int number) noexcept {
    if (!items || number < 1) return -1;
    int seen = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!items[i].app || items[i].ghost) continue;
        if (++seen == number) return static_cast<int>(i);
    }
    return -1;
}

bool IsSystemStartMenuProcessName(std::wstring_view name) noexcept {
    const size_t slash = name.find_last_of(L"\\/");
    if (slash != std::wstring_view::npos) name.remove_prefix(slash + 1);
    for (const std::wstring_view n : {std::wstring_view(L"StartMenuExperienceHost.exe"), std::wstring_view(L"SearchHost.exe"),
                                      std::wstring_view(L"SearchApp.exe"), std::wstring_view(L"SearchUI.exe")}) {
        if (name.size() == n.size() && StartsWithI(name, n)) return true;
    }
    return false;
}

bool IsSystemStartMenuWindow(HWND w) noexcept {
    if (!w) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (!pid) return false;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return false;
    wchar_t path[MAX_PATH]{};
    DWORD len = MAX_PATH;
    const bool ok = QueryFullProcessImageNameW(p, 0, path, &len) != FALSE;
    CloseHandle(p);
    return ok && IsSystemStartMenuProcessName(std::wstring_view(path, len));
}

bool WindowHasHigherIntegrity(HWND w) noexcept {
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (!pid || pid == GetCurrentProcessId()) return false;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return true;   // can't even look: treat it as above us
    HANDLE theirs = nullptr, ours = nullptr;
    DWORD them = 0, us = 0;
    if (OpenProcessToken(p, TOKEN_QUERY, &theirs)) {
        them = IntegrityOf(theirs);
        CloseHandle(theirs);
    }
    CloseHandle(p);
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &ours)) {
        us = IntegrityOf(ours);
        CloseHandle(ours);
    }
    return them > us;
}

void TapForegroundKey() noexcept {
    INPUT keys[] = {Key(kMenuMaskKey, 0, false, false), Key(kMenuMaskKey, 0, false, true)};
    SendInput(2, keys, sizeof(INPUT));
}

WinKeyHook::WinKeyHook(HWND notify, UINT msg, bool numbers, bool alone, bool accept_injected)
    : notify_(notify), msg_(msg), numbers_(numbers), alone_(alone), accept_injected_(accept_injected) {
    std::mutex m;
    std::condition_variable cv;
    bool ready = false;
    thread_ = std::thread([&] {
        thread_id_ = GetCurrentThreadId();
        MSG q;
        PeekMessageW(&q, nullptr, 0, 0, PM_NOREMOVE);   // the queue, for WM_QUIT
        {
            std::lock_guard lock(m);
            ready = true;
        }
        cv.notify_all();
        Run();
    });
    std::unique_lock lock(m);
    cv.wait(lock, [&] { return ready; });
}

WinKeyHook::~WinKeyHook() {
    if (const DWORD tid = thread_id_.load()) PostThreadMessageW(tid, WM_QUIT, 0, 0);
    if (thread_.joinable()) thread_.join();
}

void WinKeyHook::Run() {
    g_hook = this;
    HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, Proc, GetModuleHandleW(nullptr), 0);
    installed_ = hook != nullptr;
    const UINT_PTR timer = SetTimer(nullptr, 0, kRehookMs, nullptr);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_TIMER) {
            // Hook again: if Windows dropped it after a stall, this brings it back; otherwise nothing changes.
            if (HHOOK again = SetWindowsHookExW(WH_KEYBOARD_LL, Proc, GetModuleHandleW(nullptr), 0)) {
                if (hook) UnhookWindowsHookEx(hook);
                hook = again;
                installed_ = true;
            }
            continue;
        }
        DispatchMessageW(&msg);
    }
    if (timer) KillTimer(nullptr, timer);
    if (hook) UnhookWindowsHookEx(hook);
    installed_ = false;
    WinKeyHook* self = this;
    g_hook.compare_exchange_strong(self, nullptr);
}

LRESULT CALLBACK WinKeyHook::Proc(int code, WPARAM wp, LPARAM lp) {
    WinKeyHook* self = g_hook.load();
    if (code == HC_ACTION && self) {
        const bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
        const bool up = wp == WM_KEYUP || wp == WM_SYSKEYUP;
        if ((down || up) && self->OnKey(*reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp), down)) return 1;
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

bool WinKeyHook::OnKey(const KBDLLHOOKSTRUCT& k, bool down) {
    const DWORD vk = k.vkCode;
    if (k.dwExtraInfo == kSyntheticKey) return false;
    const bool injected = (k.flags & LLKHF_INJECTED) != 0 && !accept_injected_;
    if (injected && IsWindowsKey(vk)) return false;
    WinKeyState& s = state_;
    const bool win_async = s.key != 0 && (vk != s.key || down) && (GetAsyncKeyState(static_cast<int>(s.key)) & 0x8000) != 0;
    const bool fresh_win = IsWindowsKey(vk) && down && (s.key == 0 || !win_async);
    HWND fg = fresh_win ? GetForegroundWindow() : nullptr;
    const bool pass_through = fg && (WindowHasHigherIntegrity(fg) || IsSystemStartMenuWindow(fg));
    const bool modified = (fresh_win || (down && s.key && vk >= '0' && vk <= '9')) &&
                          ((GetAsyncKeyState(VK_SHIFT) | GetAsyncKeyState(VK_CONTROL) | GetAsyncKeyState(VK_MENU)) & 0x8000) != 0;
    const WinKeyAction a = StepWinKey(s, vk, down, win_async, pass_through, modified, injected, numbers_, alone_);
    if (a.mask_release) {
        // The placeholder and the release in one batch; if Windows refuses it, the physical release goes on.
        INPUT keys[] = {Key(kMenuMaskKey, 0, false, false), Key(kMenuMaskKey, 0, false, true),
                        Key(vk, k.scanCode, (k.flags & LLKHF_EXTENDED) != 0, true)};
        if (SendInput(3, keys, sizeof(INPUT)) != 3) {
            if (a.notify >= 0) PostMessageW(notify_, msg_, static_cast<WPARAM>(a.notify), 0);
            return false;
        }
    }
    if (a.notify >= 0) PostMessageW(notify_, msg_, static_cast<WPARAM>(a.notify), 0);
    return a.swallow || a.mask_release;
}

} // namespace pulse::desktop::live
