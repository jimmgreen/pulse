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
    bool EnsureWindow() noexcept;
    bool CanPrepare() const noexcept;
    bool WantsPreparedTip() const noexcept;
    void Prepare(HWND notify, UINT message, RECT icon, RECT work, UINT dpi, uint8_t side, const std::wstring& title);
    bool Show(RECT icon_screen_px, RECT work_area_px, UINT dpi, uint8_t dock_position,
              const std::wstring& title, float opacity);
    bool MatchesVisible(RECT icon_screen_px, UINT dpi, uint8_t dock_position,
                        const std::wstring& title, float opacity) const noexcept;
    void Hide() noexcept;
    HWND Hwnd() const noexcept;
private:
    friend struct DockNameTipTestAccess;
    HBITMAP SurfaceBitmap() const noexcept;
    bool PreparationReady() const noexcept;
    HWND hwnd_{};
    struct Impl;
    std::unique_ptr<Impl> impl_;
    struct Preparation;
    std::shared_ptr<Preparation> pending_;
};

} // namespace pulse::desktop::overlays
