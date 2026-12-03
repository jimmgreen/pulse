#pragma once
#include "app_model.h"

namespace pulse::app {
// 间距 (ui_spacing) sets the gap between split panes too: twice the gap
// around them (4 -> 8 DIP, the old fixed gap), at least 2 DIP so two pane
// cards never merge. One value for every window, as the preference is;
// layout, hit testing and splitter drags all read it.
inline float g_split_gap_dip = 8.0f;
inline void SetSplitGapFromSpacing(int spacing_dip) {
    g_split_gap_dip = spacing_dip * 2.0f < 2.0f ? 2.0f : spacing_dip * 2.0f;
}
inline float SplitGapPx(float scale) { return g_split_gap_dip * scale; }

inline void LayoutWindowPanes(const SplitContainer& root, const D2D1_RECT_F& bounds,
                              float scale, std::vector<std::pair<Pane*, D2D1_RECT_F>>& out,
                              std::vector<SplitterLayout>* splitters = nullptr) {
    LayoutSplitTree(root, bounds, SplitGapPx(scale), out, splitters);
}

inline D2D1_RECT_F FocusedWindowPaneRect(const SplitContainer* root, Pane* pane,
                                       const D2D1_RECT_F& bounds, float scale) {
    if (!root || !pane) return bounds;
    std::vector<std::pair<Pane*, D2D1_RECT_F>> laid;
    // Input must use the rendered split gap: even a few pixels can change
    // the grid's column count at a wrapping boundary.
    LayoutWindowPanes(*root, bounds, scale, laid);
    for (const auto& item : laid) if (item.first == pane) return item.second;
    return laid.empty() ? bounds : laid.front().second;
}
}
