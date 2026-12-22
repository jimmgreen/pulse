#pragma once
#include "window_glass_settings.h"
#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>
namespace pulse::ui {
class Compositor;
class FluentMenu;
class PickerWindowGlass {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    enum class Mode { Solid, Live, Static };
    struct SampledLuma {
        static constexpr size_t kGrid32Side = 32;
        static constexpr size_t kGrid32Pixels = kGrid32Side * kGrid32Side;
        static constexpr size_t kGrid16Side = 16;
        static constexpr size_t kGrid16Pixels = kGrid16Side * kGrid16Side;
        uint32_t grid32[kGrid32Pixels]{};
        uint32_t grid16[kGrid16Pixels]{};
        RECT sampled_rect{};
        RECT window_rect{};
        uint64_t generation = 0;
        bool resolved_light_ink = false;
        bool valid = false;
    };
    PickerWindowGlass();
    ~PickerWindowGlass();
    Mode Draw(Compositor&, const WindowGlassSettings&, const std::wstring& image,
              float scale, bool dark, bool high_contrast, bool above_children);
    void ConfigureMenu(FluentMenu&, Compositor&, const WindowGlassSettings&, bool dark) const;
    void SetLumaReadyMessage(UINT msg) noexcept;
    void LumaNotificationConsumed() noexcept;
    void PrimeInitialSample(HWND hwnd, const WindowGlassSettings& s, bool dark, bool high_contrast) noexcept;
    bool WaitForInitialSample(DWORD timeout_ms) noexcept;
    void NotifyWindowMoved(HWND hwnd) noexcept;
    void NotifyVisibilityChanged(HWND hwnd) noexcept;
    void SetInteractiveDrag(bool dragging) noexcept;
    bool CopySampledLuma(SampledLuma& out) const noexcept;
    void Reset(Compositor&);
};
}
