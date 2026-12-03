#pragma once
// Shared view-model types and pure layout geometry for the multi-plugin
// extension dock container and its Fluent Tab Strip.
// Intentionally free of Win32/D2D headers so both renderer code and headless
// unit tests can consume it directly.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace pulse::ui {

inline constexpr size_t kMaxExtensionDockPanels = 8;
inline constexpr float kExtensionDockTabStripHeightDip = 32.0f;
inline constexpr float kExtensionDockTabCloseSizeDip = 18.0f;
inline constexpr float kExtensionDockTabCloseInsetDip = 6.0f;
inline constexpr float kExtensionDockTabMaxWidthDip = 180.0f;
inline constexpr float kExtensionDockTabGapDip = 2.0f;
inline constexpr float kExtensionDockTabPadDip = 4.0f;

struct ExtensionDockRectF {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;

    constexpr bool Empty() const noexcept { return right <= left || bottom <= top; }
    constexpr float Width() const noexcept { return right > left ? right - left : 0.0f; }
    constexpr float Height() const noexcept { return bottom > top ? bottom - top : 0.0f; }
    constexpr bool Contains(float x, float y) const noexcept {
        return !Empty() && x >= left && x < right && y >= top && y < bottom;
    }
};

struct ExtensionDockTab {
    uint64_t panel_id = 0;        // Stable panel identifier in DockContainer.
    std::string package_id;       // Optional owning package id.
    std::wstring title;           // Tab caption (from CreateModel title).
    uint32_t icon_id = 0;         // Optional PulseIconId (0 = none/default).
    uint32_t placement = 1;       // PULSE_UI_MOUNT_SIDEBAR / SIDEBAR_RIGHT / BOTTOM.
    bool active = false;
};

struct ExtensionDockView {
    std::vector<ExtensionDockTab> tabs;
    int active_index = -1;
    int dock_override = -1;       // -1 follow user preference, 0 right, 1 bottom.
    uint64_t revision = 0;

    bool Visible() const noexcept { return !tabs.empty() && active_index >= 0; }
    bool ShowTabStrip() const noexcept { return tabs.size() >= 2; }
    float TabStripHeightDip() const noexcept {
        return ShowTabStrip() ? kExtensionDockTabStripHeightDip : 0.0f;
    }
};

struct ExtensionDockTabRects {
    ExtensionDockRectF tab{};
    ExtensionDockRectF close{};
};

struct ExtensionDockGeometry {
    ExtensionDockRectF strip{};
    ExtensionDockRectF content{};
    std::vector<ExtensionDockTabRects> tabs;
};

// Single panel (<=1): tab strip height is 0 (pixel-identical to legacy layout).
// Multi-panel (>=2): reserves a 32 DIP Fluent Tab Strip at the top of the dock.
inline float ExtensionDockTabStripHeightPx(size_t tab_count, float scale) noexcept {
    if (tab_count < 2 || !(scale > 0.0f) || !std::isfinite(scale)) return 0.0f;
    return std::round(kExtensionDockTabStripHeightDip * scale);
}

inline ExtensionDockGeometry ComputeExtensionDockGeometry(
    const ExtensionDockRectF& dock_rect, size_t tab_count, float scale) {
    ExtensionDockGeometry geom;
    if (dock_rect.Empty()) return geom;
    const float safe_scale = (scale > 0.0f && std::isfinite(scale)) ? scale : 1.0f;
    if (tab_count < 2) {
        geom.content = dock_rect;
        return geom;
    }
    const float strip_h = (std::min)(ExtensionDockTabStripHeightPx(tab_count, safe_scale),
                                     dock_rect.Height());
    geom.strip = {dock_rect.left, dock_rect.top, dock_rect.right, dock_rect.top + strip_h};
    geom.content = {dock_rect.left, dock_rect.top + strip_h, dock_rect.right, dock_rect.bottom};

    const float pad = kExtensionDockTabPadDip * safe_scale;
    const float gap = kExtensionDockTabGapDip * safe_scale;
    const float avail_w = (std::max)(0.0f, geom.strip.Width() - 2.0f * pad);
    const float total_gaps = gap * static_cast<float>(tab_count - 1);
    const float raw_w = (avail_w - total_gaps) / static_cast<float>(tab_count);
    const float tab_w = (std::max)(1.0f, (std::min)(raw_w, kExtensionDockTabMaxWidthDip * safe_scale));
    const float close_sz = kExtensionDockTabCloseSizeDip * safe_scale;
    const float close_inset = kExtensionDockTabCloseInsetDip * safe_scale;
    const float tab_top = geom.strip.top + 3.0f * safe_scale;
    const float tab_bottom = geom.strip.bottom - 3.0f * safe_scale;

    geom.tabs.reserve(tab_count);
    float x = geom.strip.left + pad;
    for (size_t i = 0; i < tab_count; ++i) {
        ExtensionDockTabRects item;
        const float right = (std::min)(x + tab_w, geom.strip.right - pad);
        item.tab = {x, tab_top, (std::max)(x, right), (std::max)(tab_top, tab_bottom)};
        if (item.tab.Width() >= close_sz + close_inset * 2.0f + 8.0f * safe_scale) {
            const float cy = 0.5f * (item.tab.top + item.tab.bottom);
            item.close = {
                item.tab.right - close_inset - close_sz,
                cy - 0.5f * close_sz,
                item.tab.right - close_inset,
                cy + 0.5f * close_sz,
            };
        }
        geom.tabs.push_back(item);
        x = right + gap;
    }
    return geom;
}

// Hit-testing helper matching ComputeExtensionDockGeometry.
// Returns tab index [0..N-1], or -1 when outside the tab strip.
inline int HitTestExtensionDockTabStrip(const ExtensionDockGeometry& geom, float x, float y,
                                        bool* is_close = nullptr) noexcept {
    if (is_close) *is_close = false;
    if (!geom.strip.Contains(x, y)) return -1;
    for (size_t i = 0; i < geom.tabs.size(); ++i) {
        if (!geom.tabs[i].tab.Contains(x, y)) continue;
        if (is_close) *is_close = geom.tabs[i].close.Contains(x, y);
        return static_cast<int>(i);
    }
    return -1;
}

} // namespace pulse::ui
