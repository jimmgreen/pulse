// stage_windows.h - the Win32 side of 台前调度: which windows it manages, what kind of window is in front,
// and carrying out a stage_model Plan without the system's minimise / restore animation.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "host/stage/stage_model.h"
#include "host/stage/stage_reveal.h"

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace pulse::desktop::stage {

// Every window 台前调度 manages on `monitor`, front to back, minimised ones included. On top of the Dock's
// rules (taskbar app windows, grouped by app key): no always-on-top windows (pins, sticky notes, picture in
// picture), no windows of an elevated process (a medium-integrity host cannot minimise them, so they could
// never leave the stage), and only windows on `monitor`.
class WindowCatalog {
public:
    // What the strip needs to name an app and find its icon (the first window seen of it).
    struct AppIdentity {
        std::wstring launch_path, exe, aumid, title;
    };
    std::vector<LiveWindow> List(const RECT& monitor, DWORD own_pid);
    void ForgetProcesses() { elevated_.clear(); }
    // Apps the user left out of 台前调度 (app keys): never managed, always where the user put them.
    void SetExcluded(std::vector<std::wstring> keys) { excluded_ = std::move(keys); }
    // Diagnostics only: manage nothing but these programs (lower-case exe file names), so a check on the
    // real desktop never touches the user's own windows.
    void SetOnly(std::vector<std::wstring> exe_names) { only_ = std::move(exe_names); }
    const AppIdentity* App(const std::wstring& key) const {
        auto it = apps_.find(key);
        return it == apps_.end() ? nullptr : &it->second;
    }

private:
    bool Elevated(DWORD pid);
    std::unordered_map<DWORD, bool> elevated_;
    std::unordered_map<std::wstring, AppIdentity> apps_;
    std::vector<std::wstring> excluded_;
    std::vector<std::wstring> only_;
};

bool FillsMonitor(HWND window, const RECT& monitor) noexcept;
// A real fullscreen window: over the whole monitor, not maximised, without a title bar. Never minimised.
bool IsFullscreenWindow(HWND window, const RECT& monitor) noexcept;
// Exclusive: the shell reports a D3D exclusive fullscreen app or presentation mode. Fullscreen: the
// foreground window covers the whole monitor (borderless AutoCAD, a video player, a game in a window).
ForegroundKind ClassifyForeground(HWND foreground, const RECT& monitor, DWORD own_pid) noexcept;

// "Animate windows when minimising and maximising" off while windows go down and come up, back on once
// they settled. Only undoes what it changed itself, and never writes the user's profile.
class MinAnimateGuard {
public:
    ~MinAnimateGuard() { Release(); }
    void Hold(uint64_t until_ms) noexcept;
    void Tick(uint64_t now_ms) noexcept;
    void Release() noexcept;
    bool Held() const noexcept { return held_; }
    // A host that died while holding it left the setting off for the session: the profile still says on.
    static void RepairAfterCrash() noexcept;

private:
    bool held_ = false;
    int saved_ = 0;
    uint64_t until_ = 0;
};

// Carries out plans. Minimising is queued to each window's own thread (ShowWindowAsync), so a hung app
// never blocks the host; restoring goes through the host's activation path for the focused window.
class StageSwitcher {
public:
    using ActivateFn = std::function<void(HWND)>;
    explicit StageSwitcher(ActivateFn activate) : activate_(std::move(activate)) {}
    // `later`: windows of `plan.bring` that come back only at `later_at`, when the picture flying out of their
    // card has nearly landed (restored at once, the whole window would stand there while its picture grows).
    void Apply(const Plan& plan, uint64_t now_ms, const std::vector<WinId>& later = {}, uint64_t later_at = 0);
    void Tick(uint64_t now_ms) noexcept;     // lets the animation setting go once windows settled
    void Release() noexcept { guard_.Release(); }
    bool Settling() const noexcept { return guard_.Held() || !restoring_.empty() || focus_pending_ || !later_.empty(); }
    // Tests on a private desktop must not touch the user's session-wide animation setting.
    void SetSystemAnimationGuard(bool on) noexcept { use_guard_ = on; if (!on) guard_.Release(); }

private:
    ActivateFn activate_;
    MinAnimateGuard guard_;
    bool use_guard_ = true;
    std::unordered_map<HWND, uint64_t> restoring_;   // one SW_RESTORE per window until it arrived
    std::vector<std::pair<HWND, uint64_t>> later_;   // restored at that time
    // The window to activate once it is back up (activating a minimised one would restore it a second time,
    // and SC_RESTORE on a window that has just come back maximised makes it normal-sized).
    HWND focus_pending_ = nullptr;
    uint64_t focus_deadline_ = 0;
};

}  // namespace pulse::desktop::stage
