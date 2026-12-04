#pragma once
#include <windows.h>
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
    float frost_px = 0, dispersion_px = 0;
    float saturation = 1.0f;
    float inset_left = 0, inset_top = 0, inset_right = 0, inset_bottom = 0, corner_radius_px = 0;
    bool pointer = false;
    bool operator==(const WindowLiveGlassOptions&) const = default;
};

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
}
