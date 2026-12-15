// win_key.h - The Windows key for the Dock: Win + 1..9 opens or switches to the Dock's n-th app (as the taskbar's
// own shortcut does), and the Windows key pressed alone (the Start menu opening) brings an auto-hidden Dock up.
//
// One low-level keyboard hook on its own thread (the UI thread being busy never delays typing). Win + digit
// swallows the digit, and masks the Windows key's release so the Start menu does not open as well. Every other
// combination, and any key while an elevated window has the focus, passes through untouched.
//
// After Atrium Desktop's native/core/shell/win_key.{h,cpp} and keyboard_hook.cpp (MIT, wynter-yaxley and
// contributors).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <string_view>
#include <thread>

namespace pulse::desktop::live {

enum class WinKeyUse : uint8_t { Alone, Forwarded, Digit };

struct WinKeyState {
    DWORD key = 0;     // the Windows key held (VK_LWIN / VK_RWIN), 0 when none
    DWORD digit = 0;   // the digit swallowed while it is held
    WinKeyUse use = WinKeyUse::Alone;
};

struct WinKeyAction {
    bool swallow = false;      // the event never reaches anyone else
    bool mask_release = false; // send a placeholder key before this Windows key release (no Start menu)
    int notify = -1;           // -1 nothing, 0 the Windows key alone, 1..9 Win + that digit
};

inline bool IsWindowsKey(DWORD vk) noexcept { return vk == VK_LWIN || vk == VK_RWIN; }

// One keyboard event. `win_async_down`: the Windows key is still down as far as the system knows (a release missed
// while the hook was not called resets the state). `pass_through`: the Windows key went down over a window this
// hook must leave alone (elevated, or the Start menu itself). `modified`: Shift, Ctrl or Alt is down.
// `numbers`: Win + digit is ours; `alone`: report the Windows key pressed alone.
WinKeyAction StepWinKey(WinKeyState& s, DWORD vk, bool down, bool win_async_down, bool pass_through, bool modified,
                        bool injected, bool numbers, bool alone) noexcept;

// The Dock's n-th app (1-based) for Win + n: apps only, left to right, as the taskbar counts them.
struct DockNumberItem {
    bool app = false;      // an app icon (not a folder, the trash, a divider, the widgets switch or a special:*)
    bool ghost = false;    // closing slot animating away
};
int DockItemForNumber(const DockNumberItem* items, size_t count, int number) noexcept;  // index, or -1

bool IsSystemStartMenuProcessName(std::wstring_view exe_name) noexcept;
bool IsSystemStartMenuWindow(HWND w) noexcept;  // Windows' Start menu or its search
bool WindowHasHigherIntegrity(HWND w) noexcept;
// Our own unassigned key tapped once (marked, so the hook lets it by): Windows then counts us as the source of the
// last input and lets the switch to another app happen while someone else's app is in front.
void TapForegroundKey() noexcept;

class WinKeyHook {
public:
    // Posts `msg` to `notify`: wParam 0 for the Windows key alone (when `alone`), 1..9 for Win + 1..9 (when
    // `numbers`).
    // `accept_injected`: test instances only, so a smoke test's synthetic keys count as typed ones.
    WinKeyHook(HWND notify, UINT msg, bool numbers, bool alone, bool accept_injected = false);
    ~WinKeyHook();
    WinKeyHook(const WinKeyHook&) = delete;
    WinKeyHook& operator=(const WinKeyHook&) = delete;
    bool Numbers() const noexcept { return numbers_; }
    bool Alone() const noexcept { return alone_; }
    bool Installed() const noexcept { return installed_.load(); }

private:
    void Run();
    static LRESULT CALLBACK Proc(int code, WPARAM wp, LPARAM lp);
    bool OnKey(const KBDLLHOOKSTRUCT& k, bool down);
    HWND notify_;
    UINT msg_;
    bool numbers_, alone_, accept_injected_;
    WinKeyState state_{};
    std::thread thread_;
    std::atomic<DWORD> thread_id_{0};
    std::atomic<bool> installed_{false};
};

} // namespace pulse::desktop::live
