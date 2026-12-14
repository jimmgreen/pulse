#pragma once

#include "ui_compositor.h"
#include <chrono>
#include <cmath>

namespace pulse::ui {

// A flip buffer need not contain the last frame. Keep the pixels *before*
// the transparent editor is composited so erasing a caret cannot accumulate
// text, selection or glass alpha from an earlier blink.
struct CaretBlink {
    struct Shortcut {
        uint64_t frame = 0;
        D2D1_RECT_F ink{};
        D2D1_COLOR_F color{};
        DWORD epoch = 0;
        UINT interval = 0;
    } shortcut;

    HWND owner = nullptr; // the main window for a drawn caret, otherwise its EDIT
    RECT rect{};
    D2D1_COLOR_F foreground{};
    uint64_t frame = 0;
    std::chrono::steady_clock::time_point previous_frame{};
    bool presenting = false;
    bool enabled = true;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> underlay;

    bool Save(Compositor& compositor, HWND window, uint64_t serial, const D2D1_RECT_F& bounds) {
        owner = nullptr;
        RECT r{static_cast<LONG>(std::floor(bounds.left)), static_cast<LONG>(std::floor(bounds.top)),
               static_cast<LONG>(std::ceil(bounds.right)), static_cast<LONG>(std::ceil(bounds.bottom))};
        if (IsRectEmpty(&r) || r.left < 0 || r.top < 0 || r.right > compositor.Width() ||
            r.bottom > compositor.Height() || (r.right-r.left) * int64_t(r.bottom-r.top) > 512 * 1024)
            return false;
        if (!compositor.CopyTargetRegionToBitmap(r, underlay)) return false;
        rect = r;
        frame = serial;
        owner = window;
        return true;
    }

    template<class Paint, class Observe>
    bool Present(Compositor& compositor, Paint paint, Observe observe) {
        if (presenting || !underlay || !compositor.Dc() || !compositor.CanPresentPartial() ||
            compositor.LastPresent() != S_OK)
            return false;
        presenting = true;
        struct Guard { bool& flag; ~Guard() { flag = false; } } guard{presenting};
        auto* dc = compositor.Dc();
        const auto bounds = D2D1::RectF(static_cast<float>(rect.left), static_cast<float>(rect.top),
                                        static_cast<float>(rect.right), static_cast<float>(rect.bottom));
        dc->BeginDraw();
        dc->PushAxisAlignedClip(bounds, D2D1_ANTIALIAS_MODE_ALIASED);
        dc->Clear(D2D1::ColorF(0, 0, 0, 0));
        dc->DrawBitmap(underlay.Get(), &bounds, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, nullptr, nullptr);
        const bool painted = paint(bounds);
        dc->PopAxisAlignedClip();
        const HRESULT hr = dc->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET || hr == DXGI_ERROR_DEVICE_REMOVED ||
            hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR)
            compositor.NotifyDeviceLost(hr);
        if (painted && SUCCEEDED(hr) && compositor.CanPresentPartial()) {
            observe();
            if (compositor.Present(&rect) == S_OK) return true;
        }
        owner = nullptr;
        compositor.ForceFullFrame();
        return false;
    }
};

} // namespace pulse::ui
