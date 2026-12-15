#pragma once
#include <algorithm>
#include <cmath>

namespace pulse::ui {

struct WindowGlassSettings {
    int preset = 5;
    static constexpr int kFollowDisplay = -1;
    int rate = kFollowDisplay;
    static constexpr int LoadRate(int stored, bool has_explicit_mode) {
        if (stored == 0 || stored == 30 || (stored == 60 && has_explicit_mode)) return stored;
        return kFollowDisplay;
    }
    int opacity = 60;
    bool menus = true, pointer = true, battery = true, sync = true, custom = false;
    int thickness = 20;
    double ior = 1.40;
    int dispersion = 7, glare = 90, angle = -45, frost = 4;

    bool operator==(const WindowGlassSettings&) const = default;

    void ApplyPreset(int id) {
        struct Optics { int id, thickness, ior100, dispersion, glare, angle, frost; };
        static constexpr Optics options[] = {
            {5, 20, 140, 7, 90, -45, 4}, {1, 24, 146, 7, 84, -45, 24},
            {3, 20, 136, 4, 72, -45, 58}, {2, 44, 188, 22, 108, -38, 0}
        };
        const Optics* selected = &options[0];
        for (const auto& o : options) if (o.id == id) selected = &o;
        preset = selected->id;
        thickness = selected->thickness;
        ior = selected->ior100 / 100.0;
        dispersion = selected->dispersion;
        glare = selected->glare;
        angle = selected->angle;
        frost = selected->frost;
        custom = false;
    }

    void Normalize() {
        rate = LoadRate(rate, true);
        opacity = ((std::clamp(opacity, 0, 100) + 2) / 5) * 5;
        if (!custom) { ApplyPreset(preset); return; }
        if (preset != 5 && preset != 1 && preset != 3 && preset != 2) preset = 5;
        thickness = std::clamp(thickness, 6, 64);
        ior = std::isfinite(ior) ? std::round(std::clamp(ior, 1.05, 2.40) * 100) / 100 : 1.40;
        dispersion = std::clamp(dispersion, 0, 50);
        glare = std::clamp(glare, 0, 120);
        angle = std::clamp(angle, -180, 180);
        frost = std::clamp(frost, 0, 100);
    }
};

// Popups, context menus, flyouts, and dialogs stacked above a Liquid Glass window
// always use frosted Liquid Glass so underlying window text blurs cleanly instead of
// double-exposing through two clear glass layers.
inline WindowGlassSettings FrostedPopupGlassSettings(const WindowGlassSettings& base) noexcept {
    WindowGlassSettings s = base;
    s.Normalize();
    constexpr int kMinPopupCustomFrost = 76; // maps to ~10.6 DIP WUC blur, slightly stronger than preset 3 (10 DIP)
    constexpr int kMinPopupOpacity = 70;     // gives ~28% light / ~41% dark frosted veil
    if (!s.custom) {
        const int keep_opacity = s.opacity;
        if (s.preset != 3) s.ApplyPreset(3);
        s.opacity = std::max(keep_opacity, kMinPopupOpacity);
    } else {
        s.frost = std::max(s.frost, kMinPopupCustomFrost);
        s.opacity = std::max(s.opacity, kMinPopupOpacity);
    }
    return s;
}

} // namespace pulse::ui
