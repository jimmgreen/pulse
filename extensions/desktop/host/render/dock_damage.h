#pragma once

#include "host/render/liquid_dock_bar.h"

#include <algorithm>
#include <cmath>

namespace pulse::desktop::render {

// The name tip is a separate HWND in the live host. Its large travel envelope
// remains in DamageRect for reveal, drag, inline tips and window placement.
struct DockMotionBounds {
    model::RectI rect{};
    bool row_moving = false;

    void Include(float l, float t, float r, float b) noexcept {
        if (!(r > l && b > t)) return;
        int x0 = static_cast<int>(std::floor(l)), y0 = static_cast<int>(std::floor(t));
        int x1 = static_cast<int>(std::ceil(r)), y1 = static_cast<int>(std::ceil(b));
        if (!rect.empty()) {
            x0 = std::min(x0, rect.x);
            y0 = std::min(y0, rect.y);
            x1 = std::max(x1, rect.right());
            y1 = std::max(y1, rect.bottom());
        }
        rect = {x0, y0, x1 - x0, y1 - y0};
    }

    void Add(const LiquidDockBarState& dock) noexcept {
        const auto& p = dock.pill_rect;
        if (!dock.flow_style) {
            // Magnification can resize a regular Dock, including both ends of its shadow.
            Include(p.left - 24, p.top - 24, p.right + 24, p.bottom + 24);
        } else {
            // A flow bar spans the entire screen but the rail stays in place.
            const auto& blob = dock.flow_blob;
            if (blob.alpha > .0f && blob.placed)
                Include(blob.x - .65f * blob.w, p.top, blob.x + .65f * blob.w, p.bottom);
            const auto& row = dock.flow_pills_clip;
            if (row.right > row.left) Include(row.left, row.top, row.right, row.bottom);
        }
        // Flow magnification leaves the other slots fixed. An unfolding row can
        // shift the entire group, including the last tick when it disappears.
        if (dock.flow_style && !dock.flow_open_key.empty()) row_moving = true;
        for (size_t i = 0; i < dock.items.size(); ++i) {
            const auto& item = dock.items[i];
            if (item.draw_size <= 0) continue;
            if (dock.flow_style && !row_moving && item.scale == 1.f && item.slot_factor == 1.f &&
                !item.is_ghost && item.draw_cx == item.rest_cx && !dock.IsNowPlayingItem(item) &&
                static_cast<int>(i) != dock.flow_ripple.index) continue;
            const float extent = .5f * item.draw_size + 16.f;
            Include(item.draw_cx - extent, item.draw_cy - extent, item.draw_cx + extent, item.draw_cy + extent);
        }
    }
};

} // namespace pulse::desktop::render
