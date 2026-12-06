#include "../app/toolbar_view_order.h"
#include "../ui/toolbar_layout.h"
#include <cstdio>
#include <cmath>

int main() {
    using namespace pulse;
    int failures = 0;
    auto check = [&](bool ok, const char* label) {
        if (!ok) { std::printf("[FAIL] %s\n", label); ++failures; }
    };
    check(app::NormalizeToolbarViewOrder({}) == std::vector<std::wstring>{L"sort", L"filter", L"group"},
        "older preferences keep default order");
    check(app::NormalizeToolbarViewOrder({L"group", L"invalid", L"group", L"filter"}) ==
        std::vector<std::wstring>{L"group", L"filter", L"sort"}, "unknown duplicates and missing ids normalize");
    check(app::ReorderVisibleToolbarViews({L"sort", L"filter", L"group"}, {L"filter", L"group"}) ==
        std::vector<std::wstring>{L"sort", L"filter", L"group"}, "hiding a control preserves its saved position");
    check(app::ReorderVisibleToolbarViews({L"sort", L"filter", L"group"}, {L"group", L"filter"}) ==
        std::vector<std::wstring>{L"sort", L"group", L"filter"}, "visible drag reorders around hidden saved slot");
    std::array<int, 3> permutation{0, 1, 2};
    size_t cases = 0;
    do {
        std::vector<std::wstring> ids;
        for (int i : permutation) ids.emplace_back(app::kToolbarViewIds[i]);
        check(app::ToolbarViewLayoutOrder(ids) == permutation, "saved ids preserve requested order");
        for (float scale : {1.0f, 1.5f, 2.0f}) for (float width : {480.0f, 900.0f, 1400.0f})
        for (int mask = 0; mask < 8; ++mask) for (float expanded : {0.0f, 1.0f}) {
            ui::ToolbarPinOptions pins;
            pins.view_order = app::ToolbarViewLayoutOrder(ids);
            const auto layout = ui::MakeToolbarLayout(width*scale, scale, 0, 12*scale, 80*scale, 0,
                expanded, 0, mask & 4 ? 90*scale : 0, mask & 1 ? 90*scale : -1,
                mask & 2 ? 90*scale : -1, 0, ui::SelectionChipSpan(scale, 80*scale, 4), pins);
            const std::array<D2D1_RECT_F, 3> rects{layout.sort, layout.filter, layout.group};
            float previous_right = -1;
            for (int i : permutation) {
                const auto& rect = rects[i];
                check(std::isfinite(rect.left) && rect.right >= rect.left, "finite nonnegative rectangles");
                if (rect.right <= rect.left) continue;
                check(previous_right < 0 || rect.left >= previous_right + 5.9f*scale, "visible controls honor saved order without overlap");
                previous_right = rect.right;
            }
            check((layout.sort.right > layout.sort.left) == !!(mask & 1), "hidden sort has no target");
            check((layout.filter.right > layout.filter.left) == (!!(mask & 2) || expanded > 0), "active filter remains available");
            check((layout.group.right > layout.group.left) == !!(mask & 4), "hidden group has no target");
            const auto chip = ui::MakeToolbarSelectionChip(layout, scale, 80*scale, 4);
            // The chip lives in the right cluster: it stops before the first
            // *visible* control (a hidden one has no position to clear).
            float first_control = 1e9f;
            for (const auto& rect : rects)
                if (rect.right > rect.left) first_control = std::min(first_control, rect.left);
            if (chip.chip.right > chip.chip.left && first_control < 1e8f)
                check(chip.chip.right <= first_control - 7.9f*scale,
                    "selection chip stops before first reordered control");
            ++cases;
        }
    } while (std::next_permutation(permutation.begin(), permutation.end()));

    // drop areas: two blocks of icons, each one icon wider than the icons
    // it holds, and the empty stretch between them accepts nothing. Sampled one
    // DIP at a time, because the bug this replaces was a 10 DIP strip at a seam
    // that no other check covered.
    for (float scale : {1.0f, 1.5f}) for (int pins : {0, 3, 6, 12}) {
        ui::ToolbarPinOptions options;
        const auto layout = ui::MakeToolbarLayout(1400*scale, scale, 0, 10*scale, 88*scale, 0,
            0, 0, 88*scale, 88*scale, 88*scale, pins, 0, options);
        const auto area = ui::MakeToolbarDropArea(layout, scale);
        check(area.left_end < area.right_start, "an empty stretch separates the two drop areas");
        check(area.left_end >= layout.create.right, "the left area starts right of 新建");
        check(area.right_start <= area.views_left, "the right area reaches the view controls");
        bool left_ok = true, right_ok = true, gap_ok = true;
        for (float x = 0.0f; x <= 1400*scale; x += 1.0f) {
            if (ui::ToolbarDropInLeft(area, x) != (x <= area.left_end)) left_ok = false;
            if (ui::ToolbarDropInRight(area, x) != (x >= area.right_start)) right_ok = false;
            if (x > area.left_end && x < area.right_start &&
                (ui::ToolbarDropInLeft(area, x) || ui::ToolbarDropInRight(area, x))) gap_ok = false;
        }
        check(left_ok, "the left area is one continuous run from the left margin");
        check(right_ok, "the right area is one continuous run to the right margin");
        check(gap_ok, "the empty stretch between them accepts no drop");
        check(!ui::ToolbarDropInRight(area, area.left_end + 1.0f) || area.left_end + 1.0f >= area.right_start,
            "one DIP past the left area is not the right area");
        check(ui::ToolbarDropInRight(area, area.views_right + 1.0f),
            "past the view controls is the right area, with no dead strip");
        if (layout.zone_slots[1].left > 0.0f)
            check(area.right_start >= layout.zone_slots[1].left - 30.0f*scale - 0.5f,
                "the right area reaches one icon left of the right block's first slot");
        if (layout.sort.right > layout.sort.left)
            check(ui::ToolbarDropNeutral(area, (layout.sort.left + layout.sort.right) * 0.5f),
                "the view controls are a neutral strip");
        if (pins > 0)
            check(ui::ToolbarDropInLeft(area, layout.zone_slots[0].left + 2*scale),
                "the free slot after the left block's last icon takes a drop");
    }

    std::printf("[%s] toolbar order: %zu layout cases, failures=%d\n", failures ? "FAIL" : "PASS", cases, failures);
    return failures ? 1 : 0;
}
