#pragma once
#include "window_glass_settings.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <span>

struct IDXGISwapChain;
namespace pulse::ui {

struct WindowGlassOverlay {
    float left, top, right, bottom, radius, opacity;
    bool operator==(const WindowGlassOverlay&) const = default;
};

struct WindowLiveGlassOptions {
    float edge_px = 16, displacement_px = 6, tint_opacity = .18f, glare = .12f, angle_degrees = 45;
    float frost_px = 0, dispersion_px = 0, saturation = 1.0f;
    float inset_left = 0, inset_top = 0, inset_right = 0, inset_bottom = 0, corner_radius_px = 0;
    bool pointer = false;
    bool operator==(const WindowLiveGlassOptions&) const = default;
};

// Maps WindowGlassSettings into WUC live-glass options (Clear/Prism set frost_px=0 to avoid DWM fog).
inline WindowLiveGlassOptions LiveGlassOptions(const WindowGlassSettings& settings, float scale) noexcept {
    auto s = settings;
    s.Normalize();
    const float sc = std::isfinite(scale) ? std::clamp(scale, 0.75f, 2.5f) : 1.0f;
    const float fn = std::clamp(static_cast<float>(s.frost) / 100.0f, 0.0f, 1.0f);
    const float op = std::clamp(static_cast<float>(s.opacity) / 60.0f, 0.45f, 1.50f);

    struct PresetParams { float frost_dip, tint, sat, bezel, disp; };
    PresetParams p{0.0f, 0.11f, 1.80f, 0.60f, 1.45f};
    if (!s.custom) {
        if (s.preset == 2) p = {0.0f, 0.09f, 1.96f, 0.40f, 1.35f};
        else if (s.preset == 1) p = {1.50f, 0.18f, 1.86f, 0.85f, 1.45f};
        else if (s.preset == 3) p = {10.0f, 0.24f, 1.78f, 0.90f, 1.20f};
    } else {
        p = {s.frost <= 4 ? 0.0f : (0.50f + 13.50f * (static_cast<float>(s.frost - 4) / 96.0f)),
             0.10f + 0.16f * fn, 1.84f - 0.12f * fn, 0.60f + 0.25f * fn, 1.40f};
    }

    WindowLiveGlassOptions o{};
    o.frost_px = (p.frost_dip <= 0.0f) ? 0.0f : std::clamp(p.frost_dip * sc, 0.5f, 28.0f);
    o.saturation = p.sat;
    o.edge_px = std::floor(std::clamp(static_cast<float>(s.thickness) * p.bezel * sc, 6.0f * sc, 28.0f * sc));
    o.displacement_px = std::min(o.edge_px * 0.55f,
        o.edge_px * static_cast<float>(1.0 - 1.0 / std::max(1.05, s.ior)) * p.disp);
    o.dispersion_px = static_cast<float>(s.dispersion) * 0.12f * sc;
    o.tint_opacity = std::clamp(p.tint * op, 0.04f, 0.40f);
    o.glare = std::clamp(static_cast<float>(s.glare) * 0.0028f, 0.0f, 0.34f);
    o.angle_degrees = static_cast<float>(s.angle);
    o.pointer = s.pointer;
    return o;
}

class WindowLiveGlass {
public:
    WindowLiveGlass();
    ~WindowLiveGlass();
    bool Apply(HWND, const WindowLiveGlassOptions&, bool dark, IDXGISwapChain* foreground = nullptr) noexcept;
    bool SetOverlays(std::span<const WindowGlassOverlay>) noexcept;
    void SetPointer(float client_x_px, float client_y_px) noexcept;
    void Reset() noexcept;
#ifdef PULSE_WUC_CAPTURE_PROBE
    void UseIsolatedCompositionBackdropForProbe() { isolated_backdrop_ = true; }
    HRESULT QuerySceneForProbe(void** scene, void** left = nullptr, void** right = nullptr) const noexcept;
#endif
    bool Active() const noexcept;
    bool HasAnyBackdropSample() const noexcept;
    bool CenterSamplesBackdrop() const noexcept;
    bool Dispersing() const noexcept;
    bool Refracting() const noexcept;
private:
    friend bool UpdateWindowGlassPointer(HWND, POINT) noexcept;
    bool SubmitPointer(float x, float y) noexcept;
#ifdef PULSE_WUC_CAPTURE_PROBE
    bool isolated_backdrop_ = false;
#endif
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pulse::ui
