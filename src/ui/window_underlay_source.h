#pragma once
#include <windows.h>
#include <memory>
struct ID3D11Device;
struct ID2D1DeviceContext;
struct ID2D1Bitmap1;

namespace pulse::ui {
class WindowUnderlaySource {
public:
    WindowUnderlaySource();
    ~WindowUnderlaySource();
    // Paint-thread only; a non-null borrowed bitmap corresponds exactly to screen_rect.
    // On hidden/minimized/detached transitions call Reset, even if no paint is scheduled.
    ID2D1Bitmap1* Update(HWND owner, ID3D11Device*, ID2D1DeviceContext*, UINT frame_msg,
        unsigned fps, bool visible_active, RECT& screen_rect) noexcept;
    bool LightInk(unsigned region, RECT screen, bool theme_dark, bool& mixed) noexcept;
    bool PollChanged(HWND owner) noexcept;
    void Reset() noexcept;
private:
    HWND failed_window_{};
    RECT failed_source_{}, failed_crop_{};
    ULONGLONG retry_at_{};
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
