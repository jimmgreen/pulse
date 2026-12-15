// shell_attention.h - Windows' own "this app wants your attention" signal for the Dock tray area.
// An app that calls FlashWindowEx (QQ, 微信 and most IM clients on a new message) reaches every
// shell-hook window as HSHELL_FLASH, even while the Windows taskbar is hidden by the Dock. The tray
// icon's own blink frames are not readable on Windows 11 (the XAML tray keeps them inside Explorer).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "host/live/dock_system_provider.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace pulse::desktop::live {

inline constexpr UINT kShellHookFlash = HSHELL_REDRAW | 0x8000; // HSHELL_FLASH

class ShellAttentionTracker {
public:
    struct Entry {
        HWND hwnd = nullptr;
        DWORD pid = 0;
        std::wstring exe_path;
        bool lit = false;     // last shell-hook state: flashing on (taskbar button highlighted)
        uint64_t last_ms = 0; // last flash on/off edge
    };

    // `code` is the shell hook wParam. Returns true when the set of windows asking for attention changed.
    bool OnShellHook(UINT code, HWND hwnd, uint64_t now_ms, DWORD pid, const std::wstring& exe_path);
    // Drops windows that closed, came to the foreground, or stopped flashing. Returns true on change.
    bool Prune(uint64_t now_ms, HWND foreground);
    // The user opened the app from the Dock: its attention is answered.
    bool ClearApp(const DockTrayApp& app);
    bool Matches(const DockTrayApp& app) const;
    // A Dock icon's app: one of its windows (or another window of the same process) is flashing.
    bool MatchesWindows(const std::vector<HWND>& windows) const;
    // The user opened that app from the Dock.
    bool ClearWindows(const std::vector<HWND>& windows);
    bool Empty() const noexcept { return entries_.empty(); }
    const std::vector<Entry>& Entries() const noexcept { return entries_; }

    static constexpr uint64_t kSettleMs = 1600; // a flash that went dark this long ago has stopped

private:
    bool Erase(HWND hwnd, DWORD pid);
    std::vector<Entry> entries_;
};

// The process behind a window (pid and full image path); false when it cannot be read.
bool ResolveWindowProcess(HWND hwnd, DWORD& pid, std::wstring& exe_path) noexcept;

// A hidden top-level window registered with RegisterShellHookWindow. Its callback runs on the thread
// that called Start (the host UI thread) for every shell hook message.
class ShellHookWindow {
public:
    using Callback = std::function<void(UINT code, HWND hwnd)>;
    ShellHookWindow() = default;
    ShellHookWindow(const ShellHookWindow&) = delete;
    ShellHookWindow& operator=(const ShellHookWindow&) = delete;
    ~ShellHookWindow() { Stop(); }

    bool Start(Callback cb);
    void Stop() noexcept;
    bool Running() const noexcept { return hwnd_ != nullptr; }

private:
    static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM wp, LPARAM lp);
    HWND hwnd_ = nullptr;
    UINT shell_msg_ = 0;
    Callback cb_;
};

} // namespace pulse::desktop::live
