#pragma once

#include "fluent_components.h"
#include "ui_motion.h"
#include "ui_view_model.h"

namespace pulse::ui {

// All timing belongs to the renderer, not to an individual widget instance:
// LiquidGlassUI reuses one physical switch for all rows in a frame.
struct SettingsGlassControls {
    fluent::Painter& painter;
    const WindowViewModel& vm;
    std::unordered_map<int, motion::RectMotion>& motions;
    uint64_t frame;
    uint64_t now;
    bool& wants_frame;

    // Negative keys are disjoint from the settings segmented controls.
    enum class Rail { Store, Categories, Detail, Native };
    enum class Group { Toggle, Integration, Dialog, Index, Title, Pack, Store, Installed, Layout, Appearance, Effects, Presets };

    // MixColor intentionally returns opaque RGB; the idle edge is translucent.
    static D2D1_COLOR_F Edge(D2D1_COLOR_F idle, D2D1_COLOR_F selected, float phase) {
        return WithAlpha(MixColor(idle, selected, phase), idle.a + (selected.a - idle.a) * phase);
    }

    float Fraction(Group group, int index, bool on, bool enabled = true, uint64_t identity = 0) const {
        const float x = on ? 1.0f : 0.0f;
        if (!painter.Glass().Active() || index < 0 || index >= 200000) return x;
        auto& glide = motions[-200000 * (1 + static_cast<int>(group)) - index];
        if (!enabled) {
            glide = {};
            return x;
        }
        // Use a unit-space thumb so scrolling and DPI changes never change the
        // fraction or restart a transition. RectMotion handles reduced motion.
        const uint64_t context = (identity << 8) | static_cast<uint64_t>(vm.settings_page);
        const float fraction = glide.Update(context, on, {x, 0, x + 1, 1}, frame, now, 155).left;
        if (glide.Active(now)) wants_frame = true;
        return fraction;
    }

    void Switch(fluent::ControlState& state, Group group, int index, uint64_t identity = 0) const {
        state.pressed = state.enabled && state.hovered && vm.button_pressed;
        if (painter.Glass().Active())
            state.check_progress = Fraction(group, index, state.checked, state.enabled, identity);
    }

    D2D1_RECT_F Glide(Rail rail, const D2D1_RECT_F* slots, int index, D2D1_RECT_F target) const {
        // Wrapped tabs must not sweep diagonally over a different row.
        int first = index;
        while (first > 0 && slots[first - 1].top == slots[index].top) --first;
        auto& glide = motions[-1 - static_cast<int>(rail)];
        const auto bounds = glide.Update(static_cast<uint64_t>(first), index, target, frame, now, 185);
        if (glide.Active(now)) wants_frame = true;
        return bounds;
    }

    // Underlay only. Keep localized captions, icons and hit slots in their
    // original positions even mid-transition or when the store changes pages.
    bool Tabs(Rail rail, const D2D1_RECT_F* slots, int count, int index) const {
        if (!painter.Glass().Active() || index < 0 || index >= count) return false;
        const auto r = slots[index];
        const float inset = 3 * painter.Scale();
        if (r.right - r.left <= 2 * inset || r.bottom - r.top <= 2 * inset) return false;
        for (int start = 0; start < count;) {
            int end = start;
            while (end + 1 < count && slots[end + 1].top == slots[start].top) ++end;
            painter.DrawSegmentedTrack({slots[start].left, slots[start].top, slots[end].right, slots[start].bottom});
            start = end + 1;
        }
        const auto plate = Glide(rail, slots, index,
            {r.left + inset, r.top + inset, r.right - inset, r.bottom - inset});
        return painter.Glass().Widget(GlassWidget::Segment, plate, {.checked = true});
    }

    void HoverTab(D2D1_RECT_F r) const {
        const float inset = 3 * painter.Scale();
        painter.Glass().Widget(GlassWidget::Quiet,
            {r.left + inset, r.top + inset, r.right - inset, r.bottom - inset},
            {.hovered = true, .pressed = vm.button_pressed});
    }
};

} // namespace pulse::ui
