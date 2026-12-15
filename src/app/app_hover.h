#pragma once
#include <windows.h>

namespace pulse {
struct AppState;
namespace ui { struct HitTestResult; struct WindowViewModel; }

struct HoverPointerApi {
    BOOL (WINAPI* cursor_position)(LPPOINT) = GetCursorPos;
    HWND (WINAPI* window_at_point)(POINT) = WindowFromPoint;
    BOOL (WINAPI* to_client)(HWND, LPPOINT) = ScreenToClient;
    HWND (WINAPI* capture)() = GetCapture;
};

// Unified single-dispatch hit-test cache across WM_NCHITTEST -> WM_SETCURSOR ->
// WM_MOUSEMOVE / WM_NCMOUSEMOVE (all regions & split panes; never retains a VM).
void BeginPointerDispatch() noexcept;
void InvalidateCursorHit() noexcept;
void RememberCursorHit(HWND hwnd, POINT point, const ui::HitTestResult& hit, bool multi_pane = false);
bool ConsumeCursorHit(HWND hwnd, POINT point, ui::HitTestResult& hit,
                      bool* multi_pane = nullptr, bool ui_dirty = false);

void UpdatePaneHoverActivation(AppState& s, const ui::WindowViewModel& vm,
                               const ui::HitTestResult& hit, POINT point, WPARAM buttons);
void CancelPaneHoverActivation(HWND hwnd);

// Applies hover only: never selects an item or changes keyboard/pane focus.
bool UpdatePointerHover(AppState& s, const ui::HitTestResult& hit, POINT point);
// Defers RefreshScrolledHover during Render()'s UpdateSmoothScroll so Render()
// reuses its single BuildVm(s) instead of calling BuildVm twice per scroll frame.
struct ScopedDeferScrolledHover {
    bool triggered = false;
    ScopedDeferScrolledHover() noexcept;
    ~ScopedDeferScrolledHover() noexcept;
    ScopedDeferScrolledHover(const ScopedDeferScrolledHover&) = delete;
    ScopedDeferScrolledHover& operator=(const ScopedDeferScrolledHover&) = delete;
};
// Re-hit-test the displayed layout, not the animation's final scroll target.
bool RefreshScrolledHover(AppState& s, const HoverPointerApi& api = {});
bool RefreshScrolledHover(AppState& s, const ui::WindowViewModel* existing_vm,
                          const HoverPointerApi& api = {});
} // namespace pulse
