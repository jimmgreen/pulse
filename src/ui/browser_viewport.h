#pragma once

#include "ui_renderer.h"

namespace pulse::ui::browser {

inline constexpr float kListWheelDip = 220.0f;

inline float WheelDistance(float row_height, const D2D1_RECT_F& viewport) {
    UINT lines = 3;
    SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
    return lines == WHEEL_PAGESCROLL ? (viewport.bottom - viewport.top) * 0.9f
                                     : row_height * static_cast<float>(lines);
}

inline bool RowRegion(int region) noexcept {
    using R = ui::HitTestResult;
    switch (static_cast<R::Region>(region)) {
    case R::Row: case R::RowStar: case R::RowTagDot: case R::RowFolderSize:
    case R::RowNewTab: case R::ChangeBadge: case R::RowMore: case R::RowCheck:
        return true;
    default:
        return false;
    }
}

// Use the same geometry as hit testing. Keep the start of an oversized
// item in view and account for pinned parent rows above the viewport.
inline void RevealRow(MainRenderer& renderer, const PaneViewModel& pane, const D2D1_RECT_F& bounds,
                      int view_row, float& y, float& x, bool horizontal) {
    const auto list = renderer.PaneListRect(pane, bounds);
    const auto item = renderer.ItemRectInPane(pane, bounds, view_row);
    const float top = renderer.StickyTreeRows(pane, list).Bottom();
    if (item.top < top) y += item.top - top;
    else if (item.bottom > list.bottom) y += item.bottom - list.bottom;
    if (!horizontal) return;
    if (item.left < list.left) x += item.left - list.left;
    else if (item.right > list.right) x += (std::min)(item.right - list.right, item.left - list.left);
}

} // namespace pulse::ui::browser
