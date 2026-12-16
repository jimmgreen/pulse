#pragma once
#include <d2d1_1.h>
#include <functional>

namespace pulse::ui {

// Liquid glass pieces a preview view (table, markdown) asks its host to draw
// with LiquidGlassUI: the host owns the glass style, the view keeps layout and
// hit testing. The drawer returns false to keep the view's own drawing.
enum class PreviewGlassPart { ScrollThumb, SelectedTab, HoverTab, QuietButton };
struct PreviewGlassState {
    bool hovered = false;
    bool pressed = false;
    bool enabled = true;
};
using PreviewGlassDrawer =
    std::function<bool(ID2D1DeviceContext*, PreviewGlassPart, const D2D1_RECT_F&, PreviewGlassState)>;

} // namespace pulse::ui
