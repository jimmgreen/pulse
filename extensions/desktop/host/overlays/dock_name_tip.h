#pragma once
#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>
namespace pulse::desktop::overlays {

class DockNameTip {
public:
    DockNameTip();
    ~DockNameTip();
    bool Show(RECT icon_screen_px, RECT work_area_px, UINT dpi, uint8_t dock_position,
              const std::wstring& title, float opacity);
    void Hide() noexcept;
    HWND Hwnd() const noexcept;
private:
    friend struct DockNameTipTestAccess;
    HBITMAP SurfaceBitmap() const noexcept;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pulse::desktop::overlays
