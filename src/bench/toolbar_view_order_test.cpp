#include "../app/chrome_layout.h"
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

    // 更多 is a pin in the last zone (more_pin names it, no nameless
    // cell). Regression: the entry-to-pin mapping used to read pins[-1] on
    // this path, which the real app only hits — the tests all ran the legacy
    // rows and stayed green while it corrupted the stack.
    for (float scale : {1.0f, 1.5f, 2.0f}) for (int count : {1, 3, 6, 12}) for (int hidden_more : {0, 1}) {
        ui::ToolbarPinOptions options;
        options.view_right_mask = (uint64_t{1} << count) - 1;
        options.more_pin = count - 1;
        options.more_shown = true;
        if (hidden_more) options.hidden = uint64_t{1} << options.more_pin;
        const auto layout = ui::MakeToolbarLayout(1400*scale, scale, 0, 10*scale, 88*scale, 0,
            0, 0, 88*scale, 88*scale, 88*scale, count, 0, options);
        ++cases;
        float previous_right = -1;
        bool finite = true, ordered = true;
        for (int i = 0; i < count; ++i) {
            const auto& r = layout.pins[static_cast<size_t>(i)];
            finite = finite && std::isfinite(r.left) && r.right >= r.left;
            if (r.right > r.left) {
                if (previous_right >= 0 && r.left < previous_right) ordered = false;
                previous_right = r.right;
            }
        }
        check(finite, "every pin on the named-more row has a finite slot");
        check(ordered, "the named-more row never overlaps");
        if (hidden_more) {
            check(!(layout.overflow.right > layout.overflow.left) && !layout.overflow_shown,
                "a hidden more pin leaves no fold entry");
        } else {
            check(layout.overflow_shown && layout.overflow_pin == options.more_pin &&
                  layout.overflow.left == layout.pins[static_cast<size_t>(options.more_pin)].left &&
                  layout.overflow.right == layout.pins[static_cast<size_t>(options.more_pin)].right,
                "the fold entry is the more pin's own slot");
        }
    }

    // the customize pin gone means the delete drop is gone.
    // The row keeps a non-empty fallback rect at its right end no matter what,
    // so the drag code cannot read "a cell exists" from the rect alone — it
    // must read overflow_shown, which is false once no pin owns the fold
    // (the runtime passes more_pin -1 / shown false when the pin was removed).
    for (float scale : {1.0f, 1.5f, 2.0f}) for (int count : {1, 3, 6, 12}) {
        ui::ToolbarPinOptions options;
        options.view_right_mask = (uint64_t{1} << count) - 1;
        // The runtime: SetToolbarMore(more_pin, more_pin >= 0) — the pin was
        // removed from toolbar_tools, so both fields say "no fold pin".
        options.more_pin = -1;
        options.more_shown = false;
        const auto layout = ui::MakeToolbarLayout(1400*scale, scale, 0, 10*scale, 88*scale, 0,
            0, 0, 88*scale, 88*scale, 88*scale, count, 0, options);
        ++cases;
        check(!layout.overflow_shown,
            "a removed customize pin reports no delete region");
        // The legacy row (no pin, but the fold wanted) keeps its nameless cell.
        options.more_shown = true;
        const auto legacy = ui::MakeToolbarLayout(1400*scale, scale, 0, 10*scale, 88*scale, 0,
            0, 0, 88*scale, 88*scale, 88*scale, count, 0, options);
        ++cases;
        check(legacy.overflow_shown && legacy.overflow.right > legacy.overflow.left,
            "the legacy nameless fold cell still takes the delete drop");
    }

    // 收藏栏上移：命令行整体下移一行的高度，地址行不动；命令行左缘可单独内收，
    // 与整行铺满的地址行左缘相互独立。
    for (float scale : {1.0f, 1.5f, 2.0f}) {
        const float w = 1400*scale, margin = 12*scale, fav = 34*scale;
        const auto base = ui::MakeToolbarLayout(w, scale, 0, margin, 84*scale, 0*scale);
        const auto raised = ui::MakeToolbarLayout(w, scale, 0, margin, 84*scale, 0*scale,
            0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0, 0.0f, {}, true, fav, 160*scale);
        ++cases;
        check(std::fabs(raised.create.top - (base.create.top + fav)) < 0.01f &&
              std::fabs(raised.create.bottom - (base.create.bottom + fav)) < 0.01f,
            "command row drops by the favorites band height");
        ++cases;
        check(std::fabs(raised.address.top - base.address.top) < 0.01f &&
              std::fabs(raised.navigation[0].top - base.navigation[0].top) < 0.01f,
            "address row stays put when command row drops");
        ++cases;
        check(std::fabs(raised.create.left - (base.create.left + 160*scale)) < 0.01f &&
              std::fabs(raised.navigation[0].left - base.navigation[0].left) < 0.01f,
            "command left is independent from full-width address left");
        ++cases;
        check(raised.create.top >= raised.address.bottom &&
              raised.overflow.top >= raised.address.bottom,
            "address and command rows never overlap");
    }

    // 四块带区的顺序与让位开关。旧配置只有三行, 标签条补回顶部。
    const std::vector<std::wstring> saved_rows{L"command", L"invalid", L"command"};
    const std::vector<int> expected_rows{3, 2, 0, 1};
    check(app::NormalizeChromeBandOrder(saved_rows) == expected_rows,
        "old three-row configs get tabs back at the top");
    check(app::NormalizeChromeBandYield({3, 0, 1, 2}, 1 << 0 | 1 << 2) == (1 << 2),
        "a non-yielding lower row turns off every row above it");
    check(app::NormalizeChromeBandYield({3, 2, 1, 0}, 1 << 2) == 0,
        "reordering re-normalizes yields against the new bottom row");
    check(app::NormalizeChromeBandYield({3, 1, 2, 0}, 1 << 0 | 1 << 1 | 1 << 2) == (1 << 0 | 1 << 1 | 1 << 2),
        "a fully yielding stack stays fully yielding");
    check(app::NormalizeChromeBandYield({3, 0, 1, 2}, (1 << 4) - 1) == (1 << 0 | 1 << 1 | 1 << 2),
        "the top band (tabs by default) never yields");
    check(app::NormalizeChromeBandYield({0, 3, 1, 2}, (1 << 4) - 1) == (1 << 3 | 1 << 1 | 1 << 2),
        "a tab strip below the title band can yield with the rows beneath it");
    check(app::NormalizeChromeBandYield({0, 3, 1, 2}, 1 << 3) == 0,
        "a yielding tab strip still needs every lower row to yield");

    std::printf("[%s] toolbar order: %zu layout cases, failures=%d\n", failures ? "FAIL" : "PASS", cases, failures);
    return failures ? 1 : 0;
}
