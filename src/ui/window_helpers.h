#pragma once

#include "GlassTokens.h"
#include "dialog_lifecycle.h"
#include "glass_painter.h"
#include "ui_compositor.h"
#include "window_effect_support.h"

#include <d2d1.h>
#include <windows.h>

#include <functional>
#include <string>
#include <string_view>

namespace pulse::ui {

float ScaleDip(float scale, float value);
D2D1_RECT_F DipRect(float scale, float x, float y, float width, float height);
bool ContainsRect(const D2D1_RECT_F& rect, float x, float y);

LRESULT BorderlessHitTest(HWND hwnd, LPARAM lparam, float title_height,
                          const D2D1_RECT_F& client_buttons);
// True when the screen point of a WM_NCHITTEST on `child` is on its top-level window's resize
// border (that window answers HTLEFT..HTBOTTOMRIGHT there): the child then returns HTTRANSPARENT
// so a page docked against the window's edge never hides its resize cursor.
bool InRootResizeBorder(HWND child, LPARAM lparam);
// System acrylic for dialogs (Mica Alt / Mica before 22H2); false = paint solid
// (unsupported, transparency effects off, high contrast, Windows 10).
bool DialogTransparencyEnabled();
bool ApplyBackdrop(HWND hwnd, bool dark);
// The same frame with `effect` as the preferred material (None: solid). Mica Alt
// falls back to Mica, Acrylic to Mica Alt then Mica, as the main window does.
bool ApplyBackdrop(HWND hwnd, bool dark, WindowEffect effect);
bool IsAcrylicBackdrop(HWND hwnd);
// See-through cards and footer bands for dialogs over acrylic.
D2D1_COLOR_F GlassCard(bool dark);
D2D1_COLOR_F GlassSheet(bool dark);
void ApplyGlass(Theme& theme, bool dark);
// Windows 10 (or PULSE_TEST_OWN_CORNERS=1): BeginSurface clips the card to
// 8 px corners and ApplyBackdrop gives the window a shadow window of its own.
bool DrawsOwnCorners();
// 窗口大圆角（液态玻璃主窗口、文件对话框）：关掉 DWM 的 8 px 圆角、边线和阴影，
// 换成 Pulse 自己的 24 DIP 阴影窗口；内容由合成器的圆角裁剪裁出。Clear 交还 DWM。
void UseOwnWindowCorners(HWND hwnd, bool dark);
void ClearOwnWindowCorners(HWND hwnd);
bool HasOwnWindowCorners(HWND hwnd);
// 窗口外形圆角（DIP）：最大化 0；自绘圆角 24；否则 Win11 的 8、Win10 的 0。
float WindowCornerRadiusDip(HWND hwnd);
// 自绘圆角窗口的外沿（对话框 EndSurface 用的同一条边）：`edge` 是离窗口边 0.5 px 的圆角矩形。
// liquid：极淡的暗线 + 上亮下暗的亮边 + 几圈向内变淡的白光；否则一根 1 px 的 `color` 线。
// 调用方负责把画面裁成同一个圆角（图层或合成器的 SetCornerClip）。
void DrawOwnCornerEdge(ID2D1DeviceContext* dc, const D2D1_ROUNDED_RECT& edge, const D2D1_COLOR_F& color,
                       bool liquid, bool light_ink, float scale);
// Hides that shadow until the window is next hidden: for exit animations
// that shrink the card.
void SuppressWindowShadow(HWND hwnd);
// Longest prefix of `text` that fits `width` with a trailing ellipsis.
std::wstring FitTextEnd(const std::wstring& text, float width,
                        const std::function<float(std::wstring_view)>& measure);
// A path that fits `width`: keeps the drive (or UNC server) and as many last
// segments as fit ("C:\\…\\fx\\notes.txt"); non-paths get a trailing ellipsis.
std::wstring FitPathMiddle(const std::wstring& text, float width,
                           const std::function<float(std::wstring_view)>& measure);
// Modal loops: keyboard input aimed at a disabled window (the owner forced to
// the foreground) goes to `dialog` instead, which is brought back to the
// front. Plain keys arrive as WM_SYSKEY* in that state.
void RedirectStrayModalKey(MSG& message, HWND dialog);
void CenterOwnedWindow(HWND hwnd, HWND owner, int width, int height,
                       bool clamp_to_work_area = true);
// Top-left at which CenterOwnedWindow would put a width x height window. Pass
// it to CreateWindowExW instead of CW_USEDEFAULT: a popup created at
// CW_USEDEFAULT is born at (0,0) on the primary monitor, and when the owner
// sits on a monitor with another scale (100% next to 150%) the later move
// fires WM_DPICHANGED, whose suggested rect rescales a pixel size that was
// already right for the owner - the dialog ends up clipped or oversized.
POINT OwnedWindowOrigin(HWND owner, int width, int height,
                        bool clamp_to_work_area = true);
// CenterOwnedWindow for a DIP size: re-sizes for the DPI of the monitor the
// window actually lands on. Returns that DPI so the caller can sync its scale.
UINT CenterOwnedWindowDip(HWND hwnd, HWND owner, float width_dip, float height_dip,
                          bool clamp_to_work_area = true);

enum class DialogOpticalPlate { Adaptive, Stable };
void BeginSurface(Compositor& compositor, glass::Painter& painter,
                  Theme& theme, bool dark,
                  bool backdrop_enabled, float scale,
                  DialogOpticalPlate optical_plate = DialogOpticalPlate::Adaptive);
void EndSurface(Compositor& compositor);

} // namespace pulse::ui
