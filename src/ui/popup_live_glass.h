#pragma once
#include "fluent_menu.h"
#include "../common/windows_compat.h"
#include "main_live_glass.h"

namespace pulse::ui {
inline void BindNativeMenuGlass(FluentMenu& menu, const WindowGlassSettings& settings, bool dark) {
    menu.SetNativeAcrylic(true, [settings, dark](HWND hwnd) -> std::unique_ptr<NativeMenuBackdrop> {
        struct Lens final : NativeMenuBackdrop {
            HWND hwnd;
            bool dark;
            WindowGlassSettings settings;
            WindowLiveGlass optics;
            Lens(HWND w, bool d, const WindowGlassSettings& s) : hwnd(w), dark(d), settings(s) {}
            bool Update(UINT, UINT, float radius) noexcept override {
                const float dpi = static_cast<float>(compat::WindowDpi(hwnd)) / 96.0f;
                auto options = LiveGlassOptions(settings, dpi);
                options.corner_radius_px = radius;
                return optics.Apply(hwnd, options, dark);
            }
            bool PaintForeground(ID2D1DeviceContext*, const D2D1_RECT_F&, float, bool) noexcept override {
                // DWM samples the z-ordered scene on every compositor tick; only glyphs live here.
                return true;
            }
        };
        auto lens = std::make_unique<Lens>(hwnd, dark, settings);
        if (!lens->Update(0, 0, 0)) return {};
        return lens;
    });
}
}
