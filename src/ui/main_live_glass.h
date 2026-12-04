#pragma once
#include "ui_compositor.h"
#include "window_live_glass.h"
#include "window_glass_settings.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <vector>

namespace pulse::ui {

// Builds WacOS Path B live WUC HostBackdrop glass options (real Gaussian blur +
// vibrancy saturation + convex bezel + theme-synchronized crystal tint) so neither
// the MainLiveGlass fallback nor MenuLiveGlass ever degrades into a zero-blur hole.
// Default Clear preset (preset == 5) stays airy and luminous (~7 DIP blur, ~0.12 tint)
// while Balanced/Frosted/Custom smoothly deepen blur and tint.
inline WindowLiveGlassOptions LiveGlassOptions(const WindowGlassSettings& settings, float scale) {
    auto s = settings;
    s.Normalize();
    const float safe_scale = std::clamp(scale, 0.75f, 2.5f);
    const float frost_norm = std::clamp(static_cast<float>(s.frost) / 100.0f, 0.0f, 1.0f);
    const float op_norm = std::clamp(static_cast<float>(s.opacity) / 100.0f, 0.0f, 1.0f);

    WindowLiveGlassOptions o;
    float frost_dip = 7.0f + 12.0f * frost_norm;
    float tint_base = 0.07f;
    float tint_span = 0.10f;
    if (!s.custom) {
        switch (s.preset) {
        case 2: // Prism: crispest crystal optical glass
            frost_dip = 6.2f;
            tint_base = 0.06f;
            tint_span = 0.09f;
            break;
        case 1: // Balanced Tahoe
            frost_dip = 12.5f;
            tint_base = 0.12f;
            tint_span = 0.14f;
            break;
        case 3: // Frosted velvet
            frost_dip = 18.0f;
            tint_base = 0.18f;
            tint_span = 0.18f;
            break;
        case 5: // Default Ultra-Clear Crystal Liquid Glass ("清透水滴")
        default:
            frost_dip = 7.0f;
            tint_base = 0.07f;
            tint_span = 0.09f;
            break;
        }
    } else {
        frost_dip = 6.0f + 14.0f * frost_norm;
        tint_base = 0.06f + 0.12f * frost_norm;
        tint_span = 0.09f + 0.10f * frost_norm;
    }
    const float high_op = (op_norm > 0.60f) ? ((op_norm - 0.60f) / 0.40f) : 0.0f;
    o.frost_px = std::clamp(frost_dip * safe_scale, 5.5f, 28.0f);
    o.saturation = 1.65f;
    o.edge_px = std::clamp(static_cast<float>(s.thickness) * 0.55f * safe_scale, 6.0f * safe_scale, 20.0f * safe_scale);
    o.displacement_px = o.edge_px * static_cast<float>(1.0 - 1.0 / std::max(1.05, s.ior)) * 0.85f;
    o.dispersion_px = static_cast<float>(s.dispersion) * 0.12f * safe_scale;
    o.tint_opacity = std::clamp(tint_base + tint_span * op_norm + high_op * 0.16f, 0.06f, 0.46f);
    o.glare = std::clamp(static_cast<float>(s.glare) * 0.0028f, 0.0f, 0.34f);
    o.angle_degrees = static_cast<float>(s.angle);
    o.pointer = s.pointer;
    return o;
}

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
