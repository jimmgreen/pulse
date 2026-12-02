#pragma once
#include "ui_compositor.h"
#include "window_live_glass.h"
#include "window_glass_settings.h"
#include <algorithm>
#include <cmath>

namespace pulse::ui {
inline WindowLiveGlassOptions LiveGlassOptions(const WindowGlassSettings& s, float scale) {
    WindowLiveGlassOptions o;
    o.edge_px = 0.f; // The compositor supplies a backdrop, not a window-shaped lens.
    o.displacement_px = o.edge_px * static_cast<float>(1.0 - 1.0 / s.ior);
    o.tint_opacity = 0.f; // The fallback supplies the backdrop, not a window-wide tint.
    o.glare = s.glare * .002f;
    o.angle_degrees = static_cast<float>(s.angle);
    o.frost_px = s.frost <= 4 ? 0.0f : (s.frost - 4) * .12f * scale;
    o.dispersion_px = s.dispersion * .15f * scale;
    o.pointer = s.pointer;
    return o;
}

class MainLiveGlass {
    WindowLiveGlass glass_;
    IDXGISwapChain1* foreground_ = nullptr; // owned by Compositor while attached
    ULONGLONG power_at_ = 0, pointer_at_ = 0;
    POINT previous_pointer_{LONG_MIN,LONG_MIN};
    bool on_battery_ = false, failed_ = false;
public:
    bool Refracting() const { return foreground_ && glass_.Refracting(); }
    bool BatteryStatic(bool enabled) {
        if (!enabled) return false;
        const auto now = GetTickCount64();
        if (!power_at_ || now - power_at_ > 3000) {
            SYSTEM_POWER_STATUS status{};
            on_battery_ = GetSystemPowerStatus(&status) && status.ACLineStatus == 0;
            power_at_ = now;
        }
        return on_battery_;
    }
    void Detach(Compositor& c) {
        if (foreground_) {
            glass_.Reset();
            c.RestoreForeground();
            foreground_ = nullptr;
        }
        failed_ = false;
    }
    bool Update(Compositor& c, const WindowGlassSettings& s, float scale, bool dark) {
        if (failed_) return false;
        if (!foreground_) foreground_ = c.DetachForeground();
        if (!foreground_ || !glass_.Apply(c.Hwnd(), LiveGlassOptions(s,scale), dark, foreground_)) {
            Detach(c);
            failed_ = true;
            return false;
        }
        const auto now = GetTickCount64();
        if (s.pointer && now - pointer_at_ >= static_cast<ULONGLONG>(1000 / std::max(1,s.rate))) {
            POINT pt{};
            if (GetCursorPos(&pt) && ScreenToClient(c.Hwnd(), &pt) &&
                (pt.x != previous_pointer_.x || pt.y != previous_pointer_.y)) {
                glass_.SetPointer(static_cast<float>(pt.x), static_cast<float>(pt.y));
                previous_pointer_ = pt;
            }
            pointer_at_ = now;
        }
        return true;
    }
};
}
