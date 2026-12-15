#include "double_ctrl.h"
#include <shellapi.h>
#include <algorithm>
#include <system_error>

namespace pulse {
namespace {
constexpr UINT kTrigger = WM_APP + 1;
constexpr DWORD kHookRetryMs = 2000;
constexpr DWORD kHookRenewMs = 30000;
constexpr DWORD kDeliveryRetryMs = 16;
constexpr DWORD kDeliveryTimeoutMs = 250;
bool IsCtrl(UINT key) { return key == VK_LCONTROL || key == VK_RCONTROL; }
}
bool DoubleCtrlDetector::Blocked(UINT except) const {
    for (UINT key = 0; key < pressed_.size(); ++key)
        if ((key != except && pressed_[key]) || injected_[key] || primed_[key]) return true;
    return false;
}

bool DoubleCtrlDetector::PhysicalKey(UINT key, bool down, uint32_t now, bool injected) {
    if (key >= pressed_.size()) { Interrupt(); return false; }
    last_event_[key] = now;
    // Either source can release an unclassified startup hold. Never clear a
    // known hold from the other source. Repeated downs remain blocked.
    if (!down) primed_[key] = false;
    if (injected) {
        injected_[key] = down;
        Interrupt();
        return false;
    }
    const bool was_down = pressed_[key];
    pressed_[key] = down;
    if (!IsCtrl(key)) { Interrupt(); return false; }
    if (down) {
        if (Blocked(key)) { Interrupt(); return false; }
        if (was_down) {
            if (now - down_at_ > kHoldMs) Interrupt();
            return false;
        }
        // A different side starts a new pair; two overlapping Ctrl keys spoil it.
        phase_ = phase_ == Phase::FirstUp && tap_key_ == key && now - up_at_ <= gap_ ? Phase::SecondDown : Phase::FirstDown;
        tap_key_ = key;
        down_at_ = now;
        return false;
    }
    if (!was_down) return false;
    if (Blocked(key)) { Interrupt(); return false; }
    const bool tap = now - down_at_ <= kHoldMs;
    if (phase_ == Phase::FirstDown && tap) {
        phase_ = Phase::FirstUp;
        up_at_ = now;
        return false;
    }
    const bool fired = phase_ == Phase::SecondDown && tap;
    phase_ = Phase::Idle;
    return fired;
}

void DoubleCtrlDetector::Interrupt() {
    phase_ = pressed_[VK_LCONTROL] || pressed_[VK_RCONTROL] ? Phase::Spoiled : Phase::Idle;
}

void DoubleCtrlDetector::DiscardReleasedKeys(uint32_t now) {
    // A missed release can belong to the initial snapshot too. Age each hold
    // independently so typing, scrolling or retrying Ctrl cannot keep it alive.
    for (UINT key = 1; key < pressed_.size(); ++key) {
        if (!primed_[key] && !pressed_[key] && !injected_[key]) continue;
        if (now - last_event_[key] <= kHoldMs + gap_) continue;
        if (GetAsyncKeyState(static_cast<int>(key)) & 0x8000) continue;
        primed_[key] = pressed_[key] = injected_[key] = false;
        Interrupt();
    }
}

bool DoubleCtrlWatcher::PresentationActive() {
    QUERY_USER_NOTIFICATION_STATE state{};
    if (FAILED(SHQueryUserNotificationState(&state))) return false;
    return state == QUNS_RUNNING_D3D_FULL_SCREEN || state == QUNS_PRESENTATION_MODE;
}

void DoubleCtrlWatcher::Update(HWND target, UINT message, bool enabled, uint32_t gap_ms) {
    std::lock_guard lock(lifecycle_);
    if (enabled && target && thread_.joinable() && target_ == target && message_ == message && gap_ == gap_ms &&
        WaitForSingleObject(thread_.native_handle(), 0) == WAIT_TIMEOUT) return;
    StopLocked();
    target_ = target;
    message_ = message;
    gap_ = gap_ms;
    error_ = ERROR_SUCCESS;
    if (!enabled || !target) return;
    ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ready_) {
        error_ = GetLastError();
        StopLocked();
        return;
    }
    stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_) {
        error_ = GetLastError();
        StopLocked();
        return;
    }
    try { thread_ = std::thread([this] { Run(); }); }
    catch (const std::system_error&) {
        error_ = ERROR_NOT_ENOUGH_MEMORY;
        StopLocked();
        return;
    }
    // Run publishes readiness on both success and failure. No thread-ID polling.
    WaitForSingleObject(ready_, INFINITE);
}

void DoubleCtrlWatcher::Stop() {
    std::lock_guard lock(lifecycle_);
    StopLocked();
}

void DoubleCtrlWatcher::StopLocked() {
    running_ = false;
    if (++generation_ == 0) ++generation_;
    if (stop_) SetEvent(stop_);
    if (thread_.joinable()) thread_.join();
    if (ready_) CloseHandle(ready_);
    if (stop_) CloseHandle(stop_);
    ready_ = stop_ = nullptr;
}

thread_local DoubleCtrlWatcher* DoubleCtrlWatcher::current_ = nullptr;

LRESULT CALLBACK DoubleCtrlWatcher::KeyboardProc(int code, WPARAM wparam, LPARAM lparam) {
    if (code == HC_ACTION && current_) {
        const auto& event = *reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
        UINT key = event.vkCode;
        if (key == VK_CONTROL) key = (event.flags & LLKHF_EXTENDED) ? VK_RCONTROL : VK_LCONTROL;
        const bool down = wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN;
        const bool injected = (event.flags & (LLKHF_INJECTED | LLKHF_LOWER_IL_INJECTED)) != 0;
        // Async state in this callback still precedes the current keydown.
        if (down && IsCtrl(key) && !injected)
            current_->detector_.DiscardReleasedKeys(event.time);
        if (current_->detector_.PhysicalKey(key, down, event.time, injected) &&
            !PostThreadMessageW(GetCurrentThreadId(), kTrigger, current_->generation_.load(), 0) &&
            GetLastError() == ERROR_NOT_ENOUGH_QUOTA) {
            // A full hook queue already wakes Run. Keep the notification off the callback stack.
            current_->pending_until_ = GetTickCount64() + kDeliveryTimeoutMs;
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}

LRESULT CALLBACK DoubleCtrlWatcher::MouseProc(int code, WPARAM wparam, LPARAM lparam) {
    if (code == HC_ACTION && current_ && wparam != WM_MOUSEMOVE) {
        UINT key = 0;
        bool down = false;
        switch (wparam) {
        case WM_LBUTTONDOWN: down = true; [[fallthrough]];
        case WM_LBUTTONUP: key = VK_LBUTTON; break;
        case WM_RBUTTONDOWN: down = true; [[fallthrough]];
        case WM_RBUTTONUP: key = VK_RBUTTON; break;
        case WM_MBUTTONDOWN: down = true; [[fallthrough]];
        case WM_MBUTTONUP: key = VK_MBUTTON; break;
        case WM_XBUTTONDOWN: down = true; [[fallthrough]];
        case WM_XBUTTONUP:
            key = HIWORD(reinterpret_cast<const MSLLHOOKSTRUCT*>(lparam)->mouseData) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2;
            break;
        default: break;
        }
        // Track buttons outside a gesture too: an already held button blocks Ctrl.
        // Injected mouse input contaminates, but can never create a Ctrl tap.
        const auto& event = *reinterpret_cast<const MSLLHOOKSTRUCT*>(lparam);
        if (key) current_->detector_.PhysicalKey(key, down, event.time,
            (event.flags & (LLMHF_INJECTED | LLMHF_LOWER_IL_INJECTED)) != 0);
        else current_->detector_.Interrupt();
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}

bool DoubleCtrlWatcher::RenewHooks(HHOOK& keyboard, HHOOK& mouse) {
    const auto module = GetModuleHandleW(nullptr);
    const HHOOK new_keyboard = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardProc, module, 0);
    if (!new_keyboard) {
        error_ = GetLastError();
        return false;
    }
    const HHOOK new_mouse = SetWindowsHookExW(WH_MOUSE_LL, MouseProc, module, 0);
    if (!new_mouse) {
        error_ = GetLastError();
        UnhookWindowsHookEx(new_keyboard);
        return false;
    }
    if (mouse) UnhookWindowsHookEx(mouse);
    if (keyboard) UnhookWindowsHookEx(keyboard);
    keyboard = new_keyboard;
    mouse = new_mouse;
    detector_ = {};
    detector_.SetGap(gap_);
    const auto now = GetTickCount();
    for (UINT key = 1; key < 256; ++key) {
        if (key == VK_CONTROL || key == VK_SHIFT || key == VK_MENU) continue;
        if (GetAsyncKeyState(static_cast<int>(key)) & 0x8000) detector_.Prime(key, now);
    }
    error_ = ERROR_SUCCESS;
    running_ = true;
    return true;
}

void DoubleCtrlWatcher::Run() {
    current_ = this;
    pending_until_ = 0;
    MSG msg{};
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    HHOOK keyboard = nullptr, mouse = nullptr;
    auto next_renew = GetTickCount64() + (RenewHooks(keyboard, mouse) ? kHookRenewMs : kHookRetryMs);
    SetEvent(ready_);
    const auto generation = generation_.load();
    ULONGLONG retry_at = 0;
    // Keep at most one undelivered summon while the UI queue is full. Never
    // wait inside a hook, repeat a successful toggle or replay a stale request.
    const auto deliver = [&](ULONGLONG now) {
        if (now < pending_until_ && IsCurrentTrigger(generation) &&
            !PostMessageW(target_, message_, generation, 0) && GetLastError() == ERROR_NOT_ENOUGH_QUOTA) {
            retry_at = (std::min)(now + kDeliveryRetryMs, pending_until_);
        } else {
            pending_until_ = retry_at = 0;
        }
    };
    bool done = false;
    while (!done) {
        const auto before = GetTickCount64();
        const auto wake = pending_until_ ? (std::min)(next_renew, retry_at) : next_renew;
        const DWORD remaining = before < wake ? static_cast<DWORD>(wake - before) : 0;
        const DWORD wait = MsgWaitForMultipleObjectsEx(1, &stop_, remaining, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (wait == WAIT_OBJECT_0) break;
        if (wait == WAIT_FAILED) { error_ = GetLastError(); break; }
        for (int count = 0; count < 64 && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE); ++count) {
            if (msg.message == WM_QUIT) { done = true; break; }
            if (msg.message == kTrigger && !msg.hwnd) {
                if (msg.wParam == generation) {
                    const auto now = GetTickCount64();
                    pending_until_ = now + kDeliveryTimeoutMs;
                    deliver(now);
                }
            } else {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        const auto now = GetTickCount64();
        if (!done && pending_until_ && now >= retry_at) deliver(now);
        if (done || now < next_renew) continue;
        // Windows can silently remove a low-level hook. Replace it on the
        // hook thread between gestures, and retry transient registration failures.
        if (detector_.Pending(static_cast<uint32_t>(now))) next_renew = now + 100;
        else next_renew = now + (RenewHooks(keyboard, mouse) ? kHookRenewMs : kHookRetryMs);
    }
    running_ = false;
    if (mouse) UnhookWindowsHookEx(mouse);
    if (keyboard) UnhookWindowsHookEx(keyboard);
    current_ = nullptr;
    detector_ = {};
}
}
