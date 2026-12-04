#pragma once
#include "ui_compositor.h"
#include "window_live_glass.h"
#include "window_glass_optics.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <vector>

namespace pulse::ui {

class MainLiveGlass {
    WindowLiveGlass glass_;
    IDXGISwapChain1* foreground_ = nullptr; // owned by Compositor while attached
    POINT previous_pointer_{LONG_MIN,LONG_MIN};
    bool failed_ = false;
    std::vector<WindowGlassOverlay> overlays_;
public:
    void BeginOverlays() { overlays_.clear(); }
    void AddOverlay(D2D1_RECT_F r, float radius, float opacity) {
        overlays_.push_back({r.left, r.top, r.right, r.bottom, radius, opacity});
    }
    void FinishOverlays() { glass_.SetOverlays(overlays_); }
    bool Attached() const { return foreground_ != nullptr; }
    bool Refracting() const { return foreground_ && glass_.Refracting(); }
    static bool IsBatteryStatic(bool enabled) noexcept {
        if (!enabled) return false;
        static std::atomic<ULONGLONG> s_power_at{0};
        static std::atomic<bool> s_on_battery{false};
        const ULONGLONG now = GetTickCount64();
        const ULONGLONG prev = s_power_at.load(std::memory_order_relaxed);
        if (!prev || now - prev > 3000u) {
            SYSTEM_POWER_STATUS status{};
            const bool batt = GetSystemPowerStatus(&status) && status.ACLineStatus == 0;
            s_on_battery.store(batt, std::memory_order_relaxed);
            s_power_at.store(now, std::memory_order_relaxed);
            return batt;
        }
        return s_on_battery.load(std::memory_order_relaxed);
    }
    bool BatteryStatic(bool enabled) noexcept { return IsBatteryStatic(enabled); }
    void Detach(Compositor& c) {
        if (foreground_) {
            glass_.Reset();
            c.RestoreForeground();
            foreground_ = nullptr;
        }
        failed_ = false;
    }
    bool Update(Compositor& c, const WindowGlassSettings& s, float scale, bool dark,
                const D2D1_RECT_F* area = nullptr, float radius_px = 0) {
        if (foreground_ && !c.IsCurrentForeground(foreground_)) {
            // The existing graph still owns the old swapchain after a device recovery.
            glass_.Reset();
            foreground_ = nullptr;
            failed_ = false;
        }
        if (failed_) return false;
        if (!foreground_) foreground_ = c.DetachForeground();
        auto options = LiveGlassOptions(s, scale);
        options.corner_radius_px = radius_px;
        if (area) {
            options.inset_left = area->left;
            options.inset_top = area->top;
            options.inset_right = static_cast<float>(c.Width()) - area->right;
            options.inset_bottom = static_cast<float>(c.Height()) - area->bottom;
        }
        if (!foreground_ || !glass_.Apply(c.Hwnd(), options, dark, foreground_)) {
            Detach(c);
            failed_ = true;
            return false;
        }
        // Already called by the window paint. Submit only changed coordinates;
        // a second millisecond clock would alias against high-refresh monitors.
        if (s.pointer) {
            POINT pt{};
            if (GetCursorPos(&pt) && ScreenToClient(c.Hwnd(), &pt) &&
                (pt.x != previous_pointer_.x || pt.y != previous_pointer_.y)) {
                glass_.SetPointer(static_cast<float>(pt.x), static_cast<float>(pt.y));
                previous_pointer_ = pt;
            }
        }
        return true;
    }
};

} // namespace pulse::ui
