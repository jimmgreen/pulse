#pragma once

#include "ctx_handlers.h"
#include "../ipc/ctx_menu_util.h"
#include <algorithm>
#include <atomic>

namespace pulse::shell {

inline bool ArchiveProvider(const CtxHandlerDesc& desc) {
    if (ipc::IsArchiveProvider(desc.clsid_text, desc.name)) return true;
    for (const auto& entry : desc.explorer_verbs)
        if (ipc::IsCompressVendorFlyout(entry.verb)) return true;
    return false;
}

inline bool ArchiveRow(const CtxItemOut& item) {
    return ipc::IsArchiveCommand(item.handler, item.verb, item.text);
}

// Never attach an archive provider's modal UI to Pulse's input queue. Some
// providers obtain their HWND from IOleWindow during query, others at invoke.
// Keep the same unowned tool window alive on the provider STA through release.
class ArchiveOwner {
    HWND window_ = nullptr;
public:
    ArchiveOwner() = default;
    ArchiveOwner(const ArchiveOwner&) = delete;
    ArchiveOwner& operator=(const ArchiveOwner&) = delete;
    ~ArchiveOwner() {
        if (window_) DestroyWindow(window_);
    }
    HWND Get() {
        if (!window_) {
            POINT pt{};
            GetCursorPos(&pt);
            window_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP,
                pt.x, pt.y, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        }
        return window_;
    }
};

// A session is an STA too. Deliver synchronous cross-thread calls while
// joining, without re-entering the context command queue.
inline bool WaitForHandler(HANDLE thread, DWORD timeout) {
    const auto start = GetTickCount64();
    for (;;) {
        const auto elapsed = GetTickCount64() - start;
        const DWORD remaining = timeout == INFINITE ? INFINITE :
            elapsed >= timeout ? 0 : timeout - static_cast<DWORD>(elapsed);
        if (!remaining) return WaitForSingleObject(thread, 0) == WAIT_OBJECT_0;
        const DWORD result = MsgWaitForMultipleObjectsEx(1, &thread, remaining, QS_SENDMESSAGE, MWMO_INPUTAVAILABLE);
        if (result != WAIT_OBJECT_0 + 1) return result == WAIT_OBJECT_0;
        MSG msg{};
        PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
    }
}

// An active encoder or an open dialog can legitimately outlive any fixed
// timeout. Only a silent, windowless invocation can expire.
inline bool ArchiveDialogOpen(DWORD tid) {
    bool visible = false;
    EnumThreadWindows(tid, [](HWND window, LPARAM param) -> BOOL {
        const HWND popup = GetLastActivePopup(window);
        if (IsWindowVisible(window) || (popup && popup != window && IsWindowVisible(popup))) {
            *reinterpret_cast<bool*>(param) = true;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&visible));
    return visible;
}

struct ArchiveActivity {
    ULONGLONG cpu = 0;
    ULONGLONG io = 0;
    static ArchiveActivity Read(HANDLE thread) {
        FILETIME created{}, exited{}, kernel{}, user{};
        IO_COUNTERS counters{};
        GetThreadTimes(thread, &created, &exited, &kernel, &user);
        GetProcessIoCounters(GetCurrentProcess(), &counters);
        return {((ULONGLONG{kernel.dwHighDateTime} << 32) | kernel.dwLowDateTime) +
                ((ULONGLONG{user.dwHighDateTime} << 32) | user.dwLowDateTime),
                counters.ReadTransferCount + counters.WriteTransferCount};
    }
};

inline bool WaitForArchive(HANDLE thread, DWORD tid, const std::atomic<uint32_t>& request,
                           DWORD quiet_ms, DWORD teardown_ms) {
    auto activity = ArchiveActivity::Read(thread);
    bool invoking = request.load() != 0;
    auto last_activity = GetTickCount64();
    for (;;) {
        // Sampling only at the deadline charges a whole extra timeout for
        // the initial work of opening the provider and writing its log.
        const DWORD interval = invoking ? quiet_ms : teardown_ms;
        const DWORD sample = (std::clamp<DWORD>)(interval / 4, 1, 1000);
        if (WaitForHandler(thread, sample)) return true;
        const auto next = ArchiveActivity::Read(thread);
        const auto now = GetTickCount64();
        // Replying starts a separate phase. Give the post-invoke message
        // pump and COM release their own full interval even on a quiet STA.
        const bool still_invoking = request.load() != 0;
        if (still_invoking != invoking || next.cpu != activity.cpu || next.io != activity.io ||
            ArchiveDialogOpen(tid)) {
            last_activity = now;
        } else if (now - last_activity >= interval) {
            return WaitForSingleObject(thread, 0) == WAIT_OBJECT_0;
        }
        invoking = still_invoking;
        activity = next;
    }
}

} // namespace pulse::shell
