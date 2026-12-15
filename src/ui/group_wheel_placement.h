#pragma once

#include <algorithm>
#include <d2d1.h>

namespace pulse::ui {

// The wheel is painted inside the main client area. A bottom command bar
// therefore opens upward; minimum preferred dimensions never push text off
// the render target when the window or monitor is small.
inline D2D1_RECT_F PlaceGroupWheel(const D2D1_RECT_F& anchor,
                                  const D2D1_RECT_F& client,
                                  float scale) noexcept {
    const float width = (std::max)(0.0f, client.right - client.left);
    const float height = (std::max)(0.0f, client.bottom - client.top);
    const float gap = 6.0f * scale;
    const float margin_x = (std::min)(12.0f * scale, width * 0.25f);
    const float margin_y = (std::min)(12.0f * scale, height * 0.25f);
    const float min_y = client.top + margin_y;
    const float max_y = client.bottom - margin_y;
    const float w = (std::min)(480.0f * scale, width - 2.0f * margin_x);
    const float best_h = (std::min)(312.0f * scale, height - 2.0f * margin_y);
    if (w <= 0.0f || best_h <= 0.0f) return {client.left, client.top, client.left, client.top};
    const float preferred_min_h = (std::min)(232.0f * scale, best_h);
    const float below_y = std::clamp(anchor.bottom + gap, min_y, max_y);
    const float above_y = std::clamp(anchor.top - gap, min_y, max_y);
    const float below = max_y - below_y;
    const float above = above_y - min_y;
    const bool open_above = below < preferred_min_h && above > below;
    // If neither side can fit, slide a minimum-height panel into the client
    // rather than showing an empty/clipped panel below the toolbar.
    const float h = std::clamp(open_above ? above : below, preferred_min_h, best_h);
    const float top = std::clamp(open_above ? above_y - h : below_y, min_y,
                                 (std::max)(min_y, max_y - h));
    const float min_x = client.left + margin_x;
    const float left = std::clamp(anchor.left, min_x, (std::max)(min_x, client.right - margin_x - w));
    return {left, top, left + w, top + h};
}
}
