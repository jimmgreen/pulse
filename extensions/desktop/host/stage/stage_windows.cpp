// stage_windows.cpp - see stage_windows.h.
#include "host/stage/stage_windows.h"

#include "host/render/liquid_dock_bar.h"
#include "host/window_restore.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <algorithm>
#include <cwctype>

namespace pulse::desktop::stage {
namespace {

DWORD IntegrityOf(HANDLE token) noexcept {
    DWORD size = 0;
    GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &size);
    if (!size || size > 256) return 0;
    alignas(TOKEN_MANDATORY_LABEL) unsigned char buf[256];
    if (!GetTokenInformation(token, TokenIntegrityLevel, buf, size, &size)) return 0;
    const auto* label = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf);
    const DWORD count = *GetSidSubAuthorityCount(label->Label.Sid);
    return count ? *GetSidSubAuthority(label->Label.Sid, count - 1) : 0;
}

DWORD OwnIntegrity() noexcept {
    static const DWORD level = [] {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return DWORD{SECURITY_MANDATORY_MEDIUM_RID};
        const DWORD l = IntegrityOf(token);
        CloseHandle(token);
        return l ? l : DWORD{SECURITY_MANDATORY_MEDIUM_RID};
    }();
    return level;
}

HMONITOR MonitorOfWindow(HWND w) noexcept {
    if (!IsIconic(w)) return MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST);
    // A minimised window sits at -32000: where it comes back decides its monitor.
    WINDOWPLACEMENT wp{sizeof(wp)};
    if (!GetWindowPlacement(w, &wp)) return nullptr;
    return MonitorFromRect(&wp.rcNormalPosition, MONITOR_DEFAULTTONEAREST);
}

}  // namespace

bool WindowCatalog::Elevated(DWORD pid) {
    if (auto it = elevated_.find(pid); it != elevated_.end()) return it->second;
    bool higher = true;   // cannot even look: leave it alone
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        HANDLE token = nullptr;
        if (OpenProcessToken(p, TOKEN_QUERY, &token)) {
            higher = IntegrityOf(token) > OwnIntegrity();
            CloseHandle(token);
        }
        CloseHandle(p);
    }
    elevated_[pid] = higher;
    return higher;
}

std::vector<LiveWindow> WindowCatalog::List(const RECT& monitor, DWORD own_pid) {
    struct Ctx {
        WindowCatalog* self;
        DWORD own_pid;
        RECT monitor;
        HMONITOR hmon;
        std::vector<LiveWindow> out;
    } ctx{this, own_pid, monitor, MonitorFromRect(&monitor, MONITOR_DEFAULTTOPRIMARY), {}};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOPMOST) return TRUE;
        const auto app = render::LiquidDockBarState::ResolveWindowApp(h, c->own_pid);
        if (!app.ok) return TRUE;
        const auto& ex = c->self->excluded_;
        if (std::find(ex.begin(), ex.end(), app.key) != ex.end()) return TRUE;
        if (!c->self->only_.empty()) {
            const size_t slash = app.exe.find_last_of(L"\\/");
            std::wstring file = app.exe.substr(slash == std::wstring::npos ? 0 : slash + 1);
            for (auto& ch : file) ch = static_cast<wchar_t>(std::towlower(ch));
            if (std::find(c->self->only_.begin(), c->self->only_.end(), file) == c->self->only_.end()) return TRUE;
        }
        if (MonitorOfWindow(h) != c->hmon) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (c->self->Elevated(pid)) return TRUE;
        const bool minimized = IsIconic(h) != FALSE;
        c->out.push_back(LiveWindow{reinterpret_cast<WinId>(h), app.key, minimized,
                                    !minimized && IsFullscreenWindow(h, c->monitor)});
        if (!c->self->apps_.count(app.key))
            c->self->apps_.emplace(app.key, AppIdentity{app.launch_path, app.exe, app.aumid, app.title});
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return std::move(ctx.out);
}

bool FillsMonitor(HWND w, const RECT& m) noexcept {
    RECT frame{};
    if (!w || IsIconic(w) || !IsWindowVisible(w)) return false;
    if (FAILED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))) && !GetWindowRect(w, &frame))
        return false;
    return frame.left <= m.left + 1 && frame.top <= m.top + 1 && frame.right >= m.right - 1 && frame.bottom >= m.bottom - 1;
}

bool IsFullscreenWindow(HWND w, const RECT& m) noexcept {
    if (!FillsMonitor(w, m) || IsZoomed(w)) return false;
    return (GetWindowLongPtrW(w, GWL_STYLE) & WS_CAPTION) != WS_CAPTION;
}

ForegroundKind ClassifyForeground(HWND fg, const RECT& monitor, DWORD own_pid) noexcept {
    QUERY_USER_NOTIFICATION_STATE q{};
    if (SUCCEEDED(SHQueryUserNotificationState(&q)) && (q == QUNS_RUNNING_D3D_FULL_SCREEN || q == QUNS_PRESENTATION_MODE))
        return ForegroundKind::Exclusive;
    // A ribbon popup or floating palette can become the foreground HWND. Follow
    // its owners on this monitor so the menu inherits the main window's gate.
    const HMONITOR target = MonitorFromRect(&monitor, MONITOR_DEFAULTTOPRIMARY);
    for (int depth = 0; fg && depth < 8; ++depth, fg = GetWindow(fg, GW_OWNER)) {
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        if (pid == own_pid) break;
        wchar_t cls[32]{};
        GetClassNameW(fg, cls, ARRAYSIZE(cls));
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) break;
        if (IsIconic(fg) || !IsWindowVisible(fg) || MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST) != target)
            continue;
        const bool zoomed = IsZoomed(fg) != FALSE;
        if (!zoomed && !FillsMonitor(fg, monitor)) continue;
        if (!zoomed && (GetWindowLongPtrW(fg, GWL_STYLE) & WS_CAPTION) != WS_CAPTION)
            return ForegroundKind::Fullscreen;
        return ForegroundKind::Covering;
    }
    return ForegroundKind::Normal;
}

void MinAnimateGuard::Hold(uint64_t until_ms) noexcept {
    until_ = std::max(until_, until_ms);
    if (held_) return;
    ANIMATIONINFO ai{sizeof(ai), 0};
    if (!SystemParametersInfoW(SPI_GETANIMATION, sizeof(ai), &ai, 0) || !ai.iMinAnimate) return;   // already off
    saved_ = ai.iMinAnimate;
    ai.iMinAnimate = 0;
    held_ = SystemParametersInfoW(SPI_SETANIMATION, sizeof(ai), &ai, 0) != FALSE;
}

void MinAnimateGuard::Tick(uint64_t now_ms) noexcept {
    if (held_ && now_ms >= until_) Release();
}

void MinAnimateGuard::Release() noexcept {
    if (!held_) return;
    ANIMATIONINFO ai{sizeof(ai), saved_};
    SystemParametersInfoW(SPI_SETANIMATION, sizeof(ai), &ai, 0);
    held_ = false;
    until_ = 0;
}

void MinAnimateGuard::RepairAfterCrash() noexcept {
    wchar_t value[8]{};
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Control Panel\\Desktop\\WindowMetrics", L"MinAnimate", RRF_RT_REG_SZ, nullptr,
                     value, &size) != ERROR_SUCCESS || value[0] != L'1')
        return;
    ANIMATIONINFO ai{sizeof(ai), 0};
    if (SystemParametersInfoW(SPI_GETANIMATION, sizeof(ai), &ai, 0) && !ai.iMinAnimate) {
        ai.iMinAnimate = 1;
        SystemParametersInfoW(SPI_SETANIMATION, sizeof(ai), &ai, 0);
    }
}

void StageSwitcher::Apply(const Plan& plan, uint64_t now_ms, const std::vector<WinId>& later, uint64_t later_at) {
    if (plan.Empty()) return;
    const bool defer = !later.empty() && later_at > now_ms;
    if (use_guard_ && (!plan.stash.empty() || !plan.bring.empty())) guard_.Hold(std::max(now_ms + 700, defer ? later_at + 600 : 0));
    auto drop_later = [&](HWND h) {
        later_.erase(std::remove_if(later_.begin(), later_.end(), [h](const auto& e) { return e.first == h; }), later_.end());
    };
    for (const WinId id : plan.stash) {
        HWND h = reinterpret_cast<HWND>(id);
        restoring_.erase(h);
        drop_later(h);   // picked again before it came back
        if (IsWindow(h) && !IsIconic(h)) ShowWindowAsync(h, SW_SHOWMINNOACTIVE);
    }
    const HWND focus = reinterpret_cast<HWND>(plan.focus);
    constexpr UINT raise = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS;
    for (const WinId id : plan.bring) {
        HWND h = reinterpret_cast<HWND>(id);
        if (!IsWindow(h)) continue;
        if (IsIconic(h)) {
            auto it = restoring_.find(h);
            if (it != restoring_.end() && now_ms - it->second < 1000) continue;   // already on its way back
            if (std::any_of(later_.begin(), later_.end(), [h](const auto& e) { return e.first == h; })) {
                if (defer) continue;
                drop_later(h);   // asked for now (a quick second pick): no more waiting for its picture
            }
            if (defer && std::find(later.begin(), later.end(), id) != later.end()) {
                later_.emplace_back(h, later_at);
                continue;
            }
            if (RestoreMinimizedWindow(h)) restoring_[h] = now_ms;   // exactly once
        } else if (h != focus) {
            SetWindowPos(h, HWND_TOP, 0, 0, 0, 0, raise);
        }
    }
    focus_pending_ = nullptr;
    if (focus && IsWindow(focus)) {
        if (IsIconic(focus)) {
            focus_pending_ = focus;          // activated by Tick once it is up
            focus_deadline_ = (defer ? later_at : now_ms) + 1500;
        } else if (activate_) {
            activate_(focus);
        }
    }
}

void StageSwitcher::Tick(uint64_t now_ms) noexcept {
    for (auto it = later_.begin(); it != later_.end();) {
        if (now_ms < it->second) { ++it; continue; }
        const HWND h = it->first;
        it = later_.erase(it);
        if (IsWindow(h) && IsIconic(h) && RestoreMinimizedWindow(h)) restoring_[h] = now_ms;
    }
    if (focus_pending_) {
        const HWND f = focus_pending_;
        if (!IsWindow(f) || now_ms >= focus_deadline_) {
            focus_pending_ = nullptr;   // never came back (hung): leave the focus where it is
        } else if (!IsIconic(f)) {
            focus_pending_ = nullptr;
            if (activate_) {
                try { activate_(f); } catch (...) {}
            }
        }
    }
    for (auto it = restoring_.begin(); it != restoring_.end();) {
        if (!IsWindow(it->first) || !IsIconic(it->first) || now_ms - it->second >= 1000) it = restoring_.erase(it);
        else ++it;
    }
    guard_.Tick(now_ms);
}

}  // namespace pulse::desktop::stage
