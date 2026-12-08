#pragma once

#include <windows.h>
#include <dwmapi.h>
#include <atomic>
#include <memory>
#include <string>
#include <vector>
#include <algorithm>
#include "host/window_restore.h"

namespace pulse::desktop::host {

// A worker can report a Shell launch after the Dock has closed. Never retain the host on that worker.
struct DockLaunchReceipt {
    std::wstring exe;
    HANDLE process = nullptr;
    bool launched = false;
    std::atomic<bool> ready{false};
    ~DockLaunchReceipt() { if (process) CloseHandle(process); }
};

class DockAppHandoff {
public:
    DockAppHandoff() = default;
    DockAppHandoff(const DockAppHandoff&) = delete;
    ~DockAppHandoff() { Reset(); }

    static DWORD Pid(HWND w) noexcept {
        DWORD pid = 0;
        if (w) GetWindowThreadProcessId(w, &pid);
        return pid;
    }

    // Use a taskbar-style handoff: request normal activation first. A genuine topmost fullscreen
    // window is in another Z band. Only bridge that band while the chosen app is in use.
    void Select(HWND target, HWND previous, ULONGLONG now) {
        pending_.reset();
        if (!target || !IsWindow(target)) return;
        if (!IsWindowEnabled(target)) {
            HWND dialog = GetLastActivePopup(target);
            if (IsWindowVisible(dialog) && IsWindowEnabled(dialog)) target = dialog;
        }
        if (leased_ != target) ReleaseLift();
        pulse::desktop::RestoreMinimizedWindow(target);
        if (IsHungAppWindow(target)) return;
        constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS;
        SetWindowPos(target, HWND_TOP, 0, 0, 0, 0, flags);
        SetForegroundWindow(target);
        RECT src{}, dst{}, intersection{};
        if (previous == target || !Cover(previous, src) || !GetWindowRect(target, &dst)) return;
        // A queued SW_RESTORE may still report the minimized offscreen rectangle here.
        if (!IsIconic(target) && !IntersectRect(&intersection, &src, &dst)) return;
        bool behind = false;
        for (HWND w = GetWindow(target, GW_HWNDPREV); w; w = GetWindow(w, GW_HWNDPREV))
            if (w == previous) { behind = true; break; }
        if (!behind) return;
        if (Topmost(target)) { SetWindowPos(target, HWND_TOPMOST, 0, 0, 0, 0, flags); return; }
        if (GetPropW(target, kLease) || !SetPropW(target, kLease, reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(GetCurrentProcessId())))) return;
        if (!SetWindowPos(target, HWND_TOPMOST, 0, 0, 0, 0, flags)) { RemovePropW(target, kLease); return; }
        leased_ = target;
        blocker_ = previous;
        blocker_pid_ = Pid(previous);
        grace_ = now + 450;
    }

    std::shared_ptr<DockLaunchReceipt> Begin(HWND previous, ULONGLONG now) {
        pending_ = std::make_shared<DockLaunchReceipt>();
        previous_ = previous;
        previous_pid_ = Pid(previous);
        until_ = now + 6000;
        next_ = now;
        before_.clear();
        EnumWindows([](HWND w, LPARAM l) -> BOOL {
            if (IsWindowVisible(w)) reinterpret_cast<std::vector<HWND>*>(l)->push_back(w);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&before_));
        return pending_;
    }

    void Tick(HWND fg, ULONGLONG now) {
        RECT bounds{};
        if (leased_ && (!IsWindowVisible(leased_) || IsIconic(leased_) || Pid(blocker_) != blocker_pid_ ||
            !Cover(blocker_, bounds) ||
            (now >= grace_ && fg != leased_ && (!fg || GetAncestor(fg, GA_ROOTOWNER) != GetAncestor(leased_, GA_ROOTOWNER)))))
            ReleaseLift();
        if (!pending_) return;
        if (now >= until_) { pending_.reset(); return; }
        if (!pending_->ready.load(std::memory_order_acquire) || now < next_) return;
        if (!pending_->launched) { pending_.reset(); return; }
        next_ = now + 180;
        HWND cover = previous_pid_ && Pid(previous_) == previous_pid_ ? previous_ : nullptr;
        // A switch to an unrelated app supersedes the click, even when the requested program starts slowly.
        if (fg && fg != cover && Pid(fg) != GetCurrentProcessId() && !Matches(fg)) {
            pending_.reset();
            return;
        }
        if (fg && fg != cover && Eligible(fg) && Matches(fg)) { Select(fg, cover, now); return; }
        HWND found = nullptr;
        struct Search { DockAppHandoff* self; HWND* result; } ctx{this, &found};
        EnumWindows([](HWND w, LPARAM l) -> BOOL {
            auto& s = *reinterpret_cast<Search*>(l);
            if (!Eligible(w) || std::find(s.self->before_.begin(), s.self->before_.end(), w) != s.self->before_.end() ||
                !s.self->Matches(w)) return TRUE;
            *s.result = w;
            return FALSE;
        }, reinterpret_cast<LPARAM>(&ctx));
        if (found) Select(found, cover, now);
    }

    void Reset() { pending_.reset(); ReleaseLift(); }
private:
    static constexpr wchar_t kLease[] = L"Pulse.Desktop.Dock.TransientFront";
    static bool Topmost(HWND w) { return w && (GetWindowLongPtrW(w, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0; }
    static bool Cover(HWND w, RECT& frame) {
        if (!Topmost(w) || !IsWindowVisible(w) || IsIconic(w) || !GetWindowRect(w, &frame)) return false;
        MONITORINFO mi{sizeof(mi)};
        return GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONULL), &mi) &&
               frame.left <= mi.rcWork.left + 1 && frame.top <= mi.rcWork.top + 1 &&
               frame.right >= mi.rcWork.right - 1 && frame.bottom >= mi.rcWork.bottom - 1;
    }
    static bool Eligible(HWND w) {
        if (!IsWindowVisible(w) || GetWindow(w, GW_OWNER) || (GetWindowLongPtrW(w, GWL_EXSTYLE) & WS_EX_TOOLWINDOW))
            return false;
        wchar_t cls[64]{};
        GetClassNameW(w, cls, ARRAYSIZE(cls));
        if (!_wcsicmp(cls, L"Progman") || !_wcsicmp(cls, L"WorkerW") || !_wcsicmp(cls, L"Shell_TrayWnd") ||
            !_wcsicmp(cls, L"Shell_SecondaryTrayWnd")) return false;
        BOOL cloaked = FALSE;
        DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
        return !cloaked;
    }
    bool Matches(HWND w) const {
        const DWORD pid = Pid(w);
        if (!pid || pid == GetCurrentProcessId()) return false;
        if (pending_->process && pid == GetProcessId(pending_->process)) return true;
        if (pending_->exe.empty()) return false;
        HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!p) return false;
        wchar_t image[4096];
        DWORD len = ARRAYSIZE(image);
        const bool same = QueryFullProcessImageNameW(p, 0, image, &len) && _wcsicmp(image, pending_->exe.c_str()) == 0;
        CloseHandle(p);
        return same;
    }
    void ReleaseLift() {
        if (leased_ && GetPropW(leased_, kLease) == reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(GetCurrentProcessId()))) {
            SetWindowPos(leased_, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE |
                         SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
            RemovePropW(leased_, kLease);
        }
        leased_ = blocker_ = nullptr;
    }
    std::shared_ptr<DockLaunchReceipt> pending_;
    std::vector<HWND> before_;
    HWND previous_ = nullptr, leased_ = nullptr, blocker_ = nullptr;
    DWORD previous_pid_ = 0, blocker_pid_ = 0;
    ULONGLONG until_ = 0, next_ = 0, grace_ = 0;
};

} // namespace pulse::desktop::host
