// panel_metrics.h — Window-relative limits for the sidebar and the details panel.
#pragma once
#include <algorithm>

namespace pulse::ui {

// File Explorer sizes its panes against the window instead of using fixed caps:
// dragging a splitter stops only once the file list reaches its minimum width, so
// either side panel can take most of a wide window while the list stays usable.
//
// Measured on Windows 11 at 100% scale with build-selftest\measure-explorer-panes.ps1:
//   navigation pane: 64 px rail, otherwise up to  window - 144 px   with no details
//                                                  window - 144 px - details otherwise
//   details pane   : 307 px minimum, up to window - panel - 144 px
// There is no ratio cap and no absolute cap: at a 3000 px window the navigation pane
// still reaches 2856 px. Pulse reserves a little less than Explorer does so either
// panel can grow further; the list keeps one readable column instead of a full row.
inline constexpr float kListMinWidthDip = 112.0f;
inline constexpr float kSidebarMinWidthDip = 160.0f;
inline constexpr float kSidebarRailWidthDip = 48.0f;
inline constexpr float kDetailsMinWidthDip = 300.0f;
// 详情窗格位置 底部: the dock's height, and the list height it always leaves.
inline constexpr float kDetailsMinHeightDip = 140.0f;
inline constexpr float kDetailsDefaultHeightDip = 240.0f;
inline constexpr float kListMinHeightDip = 160.0f;
// 扩展面板 (PULSE_UI_MOUNT_SIDEBAR): a 320 DIP column beside the panes, or
// with 扩展面板位置 底部 a band this tall under them.
inline constexpr float kExtensionDockWidthDip = 320.0f;
inline constexpr float kExtensionDockHeightDip = 260.0f;
// Sanity bound for stored preferences; the window decides the effective limit.
inline constexpr float kPanelWidthMaxDip = 4000.0f;

// 设置 › 界面布局 › 尺寸: 0 侧边栏宽度, 1 列表行高, 2 搜索框宽度 (DIP). The search
// slider's left end means 自动 (stored as 0: the field follows the window).
// 编辑布局 › 尺寸 adds 3 圆角 (DIP added to the control, flyout and window radii;
// 0 标准), 4 间距 (the gap around and between the panes, 4 as before) and
// 5 工具栏行高 (the address and command rows, 44 as before).
inline constexpr int kUiMetricCount = 6;
inline constexpr int kUiMetricMin[kUiMetricCount] = {160, 24, 130, 0, 0, 36};
inline constexpr int kUiMetricMax[kUiMetricCount] = {420, 48, 360, 12, 8, 52};
inline constexpr int kUiMetricStep[kUiMetricCount] = {4, 2, 10, 4, 2, 4};
inline constexpr int kUiSpacingDefault = 4;
inline constexpr int kUiBarHeightDefault = 44;
inline int SnapUiMetric(int k, int value) noexcept {
    k = std::clamp(k, 0, kUiMetricCount - 1);
    const int lo = kUiMetricMin[k], step = kUiMetricStep[k];
    value = std::clamp(value, lo, kUiMetricMax[k]);
    value = (std::min)(kUiMetricMax[k], lo + (value - lo + step / 2) / step * step);
    return k == 2 && value <= lo ? 0 : value;
}

// Below these window widths the sidebar folds into its rail and the details panel
// gives way entirely.
inline constexpr float kSidebarRailWindowDip = 900.0f;
// A sidebar this narrow is the icon rail: the layout, hit-testing, and the rail
// tooltips all ask here instead of open-coding the threshold. Slightly above
// kSidebarRailWidthDip so a rail drawn at a fractional scale still counts.
inline constexpr float kSidebarRailLayoutDip = 60.0f;
inline constexpr bool SidebarRailLayout(float sidebar_width_px, float scale) {
    return sidebar_width_px <= kSidebarRailLayoutDip * scale;
}
inline constexpr float kDetailsVisibleWindowDip = 1000.0f;
inline constexpr float DetailsVisibleWindowDip(bool picker, bool forced_picker = false, float custom_picker_min_dip = -1.0f) {
    if (!picker) return kDetailsVisibleWindowDip;
    if (forced_picker) return 0.0f;
    return custom_picker_min_dip >= 0.0f ? custom_picker_min_dip : 760.0f;
}

// Widest the sidebar may become: window minus the open details panel, minus the
// window chrome (margins) and the file-list minimum.
inline float MaxSidebarWidthDip(float window_dip, float details_dip, bool details_visible,
                                float chrome_dip) {
    const float reserved = (details_visible ? details_dip : 0.0f) + chrome_dip + kListMinWidthDip;
    return (std::max)(kSidebarMinWidthDip, (std::min)(window_dip - reserved, window_dip - 360.0f));
}

// Widest the details panel may become: window minus the sidebar (or its rail),
// minus the window chrome and the file-list minimum.
inline float MaxDetailsWidthDip(float window_dip, float sidebar_dip, bool sidebar_railed,
                                float chrome_dip) {
    const float reserved = (sidebar_railed ? kSidebarRailWidthDip : sidebar_dip)
        + chrome_dip + kListMinWidthDip;
    return (std::max)(kDetailsMinWidthDip, window_dip - reserved);
}

// Tallest the bottom details dock may become in a pane column this tall: the
// column minus the gap above the dock and the file-list minimum. Below
// kDetailsMinHeightDip the column is too short and the dock gives way.
inline float MaxDetailsHeightDip(float column_dip, float gap_dip) {
    return column_dip - gap_dip - kListMinHeightDip;
}

} // namespace pulse::ui
