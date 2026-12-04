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

// WM_SETCURSOR precedes the client mouse move. Only a plain single-pane row hit
// can transfer to the immediately following dispatch; never retain a view model.
void BeginPointerDispatch() noexcept;
void RememberCursorRow(HWND hwnd, POINT point, const ui::HitTestResult& hit);
bool ConsumeCursorRow(HWND hwnd, POINT point, ui::HitTestResult& hit);

void UpdatePaneHoverActivation(AppState& s, const ui::WindowViewModel& vm,
                               const ui::HitTestResult& hit, POINT point, WPARAM buttons);

// Applies hover only: never selects an item or changes keyboard/pane focus.
bool UpdatePointerHover(AppState& s, const ui::HitTestResult& hit, POINT point);
// Re-hit-test the displayed layout, not the animation's final scroll target.
bool RefreshScrolledHover(AppState& s, const HoverPointerApi& api = {});
} // namespace pulse
