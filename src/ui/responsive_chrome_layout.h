#pragma once
#include <d2d1.h>
#include <algorithm>
#include <array>

namespace pulse::ui {
enum class NavigationTier { Full, Compact, Narrow, Merged };
struct ResponsiveNavigation {
    std::array<D2D1_RECT_F, 4> navigation{};
    D2D1_RECT_F address{}, search{}, address_text{};
    NavigationTier tier = NavigationTier::Full;
    bool refresh_inside = false, merged = false;
    int breadcrumb_limit = 99;
};
// bar_dip: the row's height (工具栏行高). Buttons are min(32, bar - 8) tall and
// the fields min(36, bar - 8), centred, as the mockup's .tb / .crumbs.
inline ResponsiveNavigation MakeResponsiveNavigation(float width, float left, float top,
    float margin, float scale, bool can_forward, float search_min_dip, float search_pref_dip = 0.0f,
    float bar_dip = 44.0f) {
    ResponsiveNavigation out;
    const float button_h = (std::min)(32.0f, bar_dip - 8.0f), field_h = (std::min)(36.0f, bar_dip - 8.0f);
    const float button_top = top + (bar_dip - button_h) * 0.5f * scale;
    const float available = (width - left) / scale;
    out.tier = available >= 760 ? NavigationTier::Full : available >= 600 ? NavigationTier::Compact :
        available >= 460 ? NavigationTier::Narrow : NavigationTier::Merged;
    out.refresh_inside = out.tier != NavigationTier::Full;
    out.merged = out.tier == NavigationTier::Merged;
    out.breadcrumb_limit = out.merged ? 1 : out.tier == NavigationTier::Narrow ? 2 : 99;
    const bool hidden = search_min_dip < 0, editing = search_min_dip >= 500;
    const float step = (available < 500 ? 26.0f : 34.0f) * scale;
    float x = left + margin;
    for (int i = 0; i < 3; ++i) {
        if (i == 1 && !can_forward && available < 600) continue;
        out.navigation[i] = {x, button_top, x + step - 4 * scale, button_top + button_h * scale};
        x += step;
    }
    const float field_left = x + margin, right = width - margin;
    const float y = top + (bar_dip - field_h) * 0.5f * scale, bottom = y + field_h * scale;
    out.address = {field_left, y, right, bottom};
    out.search = {right, y, right, bottom};
    if (out.merged && editing && !hidden) {
        out.search = out.address;
        out.address.right = out.address.left;
        out.address_text = out.address;
        return out;
    }
    if (!hidden && !out.merged) {
        float search_width = out.tier == NavigationTier::Narrow ? 112 * scale :
            out.tier == NavigationTier::Compact ? std::clamp(available * 0.27f, 180.0f, 260.0f) * scale :
            std::clamp(available * 0.27f, 140.0f, 360.0f) * scale;
        // 尺寸 › 搜索框宽度: the chosen width on a full row; a compact row keeps
        // its 260 DIP cap and a narrow one never grows.
        if (search_pref_dip > 0) {
            const float pref = search_pref_dip * scale;
            search_width = out.tier == NavigationTier::Narrow ? (std::min)(search_width, pref) :
                out.tier == NavigationTier::Compact ? (std::min)(pref, 260.0f * scale) : pref;
        }
        if (search_min_dip > 0)
            search_width = (std::max)(search_width, (std::min)(search_min_dip * scale,
                right - field_left - 120 * scale - margin - (out.refresh_inside ? 0 : step)));
        out.search.left = right - search_width;
        out.address.right = out.search.left - margin;
    } else if (!hidden) {
        out.search.left = right - 32 * scale;
    }
    const float refresh_right = out.merged && !hidden ? out.search.left : out.address.right;
    out.navigation[3] = {refresh_right - 32 * scale, button_top, refresh_right, button_top + button_h * scale};
    if (!out.refresh_inside) {
        out.navigation[3].left = out.address.right - step;
        out.navigation[3].right = out.navigation[3].left + step - 4 * scale;
        out.address.right = out.navigation[3].left - margin;
    }
    out.address_text = out.address;
    if (out.refresh_inside) out.address_text.right = out.navigation[3].left - 4 * scale;
    out.address_text.right = (std::max)(out.address_text.left, out.address_text.right);
    return out;
}
}
