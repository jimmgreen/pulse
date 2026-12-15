#pragma once

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <memory>
#include <vector>

namespace pulse::desktop::live {

// Explorer owns the maximized work area. Use a separate, non-activating AppBar per
// screen because the painted desktop is much larger than the strip it reserves.
class FlowWorkAreas {
public:
    using Message = decltype(&SHAppBarMessage);

    ~FlowWorkAreas() { Clear(); }

    void Clear() noexcept {
        for (auto& bar : bars_) bar->Unregister();
        bars_.clear();
    }

    // The desktop and the Dock still need the strip. Undo only our own inset,
    // leaving Explorer's taskbar and other AppBars in the layout.
    void IncludeStrip(const RECT& monitor, RECT& work) const noexcept {
        if (const RECT* strip = Strip(monitor); strip && work.bottom == strip->top)
            work.bottom = strip->bottom;
    }

    const RECT* Strip(const RECT& monitor) const noexcept {
        for (const auto& bar : bars_) {
            if (EqualRect(&monitor, &bar->monitor) && !IsRectEmpty(&bar->strip)) return &bar->strip;
        }
        return nullptr;
    }

    void Begin() noexcept {
        for (auto& bar : bars_) bar->wanted = false;
    }

    void Reserve(const RECT& monitor, LONG height, Message send = SHAppBarMessage) {
        if (IsRectEmpty(&monitor) || height <= 0 || height >= monitor.bottom - monitor.top) return;
        const auto it = std::find_if(bars_.begin(), bars_.end(),
            [&](const auto& bar) { return EqualRect(&monitor, &bar->monitor); });
        Bar* bar = it == bars_.end() ? bars_.emplace_back(std::make_unique<Bar>(monitor, send)).get() : it->get();
        bar->wanted = true;
        bar->height_px = height;
    }

    void End() noexcept {
        // Changing Explorer's work area can synchronously rebuild the host's
        // display list. Finish reading all display layouts before entering Shell.
        for (auto& bar : bars_) if (!bar->wanted) bar->Unregister();
        std::erase_if(bars_, [](const auto& bar) { return !bar->wanted; });
        for (auto& bar : bars_) bar->Place(bar->height_px);
    }

private:
    struct Bar {
        const RECT monitor;
        const Message send;
        HWND window = nullptr;
        RECT strip{};
        bool registered = false;
        bool dirty = true;
        bool wanted = false;
        LONG height_px = 0;
        LONG requested = 0;
        ULONGLONG retry_after = 0;
        const UINT taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
        static constexpr UINT kNotify = WM_APP + 1;

        Bar(const RECT& bounds, Message fn) : monitor(bounds), send(fn) {}
        Bar(const Bar&) = delete;
        Bar& operator=(const Bar&) = delete;
        ~Bar() {
            Unregister();
            if (window) DestroyWindow(window);
        }

        static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
            if (msg == WM_NCCREATE) {
                auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            }
            auto* bar = reinterpret_cast<Bar*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (bar && msg == kNotify) {
                // Never re-enter Explorer while it is negotiating another bar's position.
                if (wp == ABN_POSCHANGED || wp == ABN_STATECHANGE) bar->dirty = true;
                return 0;
            }
            if (bar && bar->taskbar_created && msg == bar->taskbar_created) {
                bar->registered = false;
                bar->dirty = true;
                bar->retry_after = 0;
                return 0;
            }
            if (msg == WM_CLOSE) return 0;
            return DefWindowProcW(hwnd, msg, wp, lp);
        }

        void Unregister() noexcept {
            if (registered) {
                registered = false;
                APPBARDATA data{};
                data.cbSize = sizeof(data);
                data.hWnd = window;
                send(ABM_REMOVE, &data);
            }
            strip = {};
        }

        void Place(LONG height) noexcept {
            if (registered && !dirty && height == requested) return;
            if (retry_after && GetTickCount64() < retry_after) return;
            if (!TryPlace(height)) {
                Unregister();
                retry_after = GetTickCount64() + 2000;
            }
        }

        bool TryPlace(LONG height) noexcept {
            if (!window) {
                WNDCLASSW wc{};
                wc.lpfnWndProc = Proc;
                wc.hInstance = GetModuleHandleW(nullptr);
                wc.lpszClassName = L"PulseDesktopFlowWorkArea";
                if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
                window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"", WS_POPUP,
                                         monitor.left, monitor.bottom - height, monitor.right - monitor.left, height,
                                         nullptr, nullptr, wc.hInstance, this);
                if (!window) return false;
            }
            APPBARDATA data{};
            data.cbSize = sizeof(data);
            data.hWnd = window;
            data.uCallbackMessage = kNotify;
            const bool fresh = !registered;
            if (fresh && !send(ABM_NEW, &data)) return false;
            registered = true;
            dirty = false;
            data.uEdge = ABE_BOTTOM;
            data.rc = monitor;
            data.rc.top = monitor.bottom - height;
            if (!send(ABM_QUERYPOS, &data)) return false;
            data.rc.top = data.rc.bottom - height;
            if (data.rc.top < monitor.top || data.rc.bottom > monitor.bottom || IsRectEmpty(&data.rc)) return false;
            requested = height;
            if (!fresh && EqualRect(&strip, &data.rc)) return true;
            // ABM_SETPOS can synchronously send SPI_SETWORKAREA to the desktop.
            strip = data.rc;
            if (!send(ABM_SETPOS, &data) || IsRectEmpty(&data.rc)) return false;
            strip = data.rc;
            if (!SetWindowPos(window, nullptr, strip.left, strip.top, strip.right - strip.left,
                              strip.bottom - strip.top, SWP_NOACTIVATE | SWP_NOZORDER)) return false;
            send(ABM_WINDOWPOSCHANGED, &data);
            return true;
        }
    };
    std::vector<std::unique_ptr<Bar>> bars_;
};

} // namespace pulse::desktop::live
