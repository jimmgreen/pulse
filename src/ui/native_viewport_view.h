#pragma once
#include "ui_compositor.h"
#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>

namespace pulse::ui {

class NativeViewportView {
public:
    NativeViewportView();
    ~NativeViewportView();
    NativeViewportView(const NativeViewportView&) = delete;
    NativeViewportView& operator=(const NativeViewportView&) = delete;

    bool Available(HWND owner, const std::wstring& path);
    bool CanReuseFor(HWND owner, const std::wstring& path) const noexcept;
    bool Sync(HWND owner, HWND notify, Compositor& compositor, const D2D1_RECT_F& bounds,
              const std::wstring& path, uint64_t modified, uint64_t size, uint64_t generation,
              float dpi_scale, bool dark, bool embedded, bool visible);
    void SetVisible(Compositor& compositor, bool visible);
    void Reset(Compositor* compositor = nullptr);

    bool IsActive() const noexcept;
    bool SurfaceReady() const noexcept;
    bool IsFailed() const noexcept;
    bool IsCaptured() const noexcept;
    uint32_t StatusState() const noexcept;
    const std::wstring& StatusMessage() const noexcept;
    const std::wstring& FooterStatus() const noexcept;
    const std::wstring& FooterHint() const noexcept;
    HCURSOR Cursor() const noexcept;

    bool HandlePointer(HWND hwnd, const D2D1_RECT_F& bounds, UINT message,
                       WPARAM wparam, LPARAM lparam, bool& suppress_context_menu);
    bool HandleKey(UINT message, WPARAM wparam, LPARAM lparam);
    void CancelPointer(HWND hwnd = nullptr);

private:
    struct State;
    std::shared_ptr<State> state_;
    uint64_t failed_open_generation_ = 0;
};

} // namespace pulse::ui
