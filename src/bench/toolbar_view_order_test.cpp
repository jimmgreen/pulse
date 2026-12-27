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
            if (chip.chip.right > chip.chip.left)
                check(chip.chip.right <= std::min({layout.sort.left, layout.filter.left, layout.group.left}) - 9.9f*scale,
                    "selection chip stops before first reordered control");
            ++cases;
        }
    } while (std::next_permutation(permutation.begin(), permutation.end()));
    {
        ui::ToolbarPinOptions pins;
        pins.app_from = 3;
        pins.view_left_mask = 1u << 1;   // one command left of the views
        pins.view_right_mask = 1u << 0;  // one command right of the views
        const auto lay = ui::MakeToolbarLayout(1400, 1, 0, 12, 80, 0, 0, 0, 90, 90, 90, 6, 0, pins);
        check(lay.overflow.right > lay.overflow.left, "customize stays visible");
        check(lay.sort.right > lay.sort.left && lay.pins[0].right > lay.pins[0].left &&
              lay.overflow.left >= lay.group.right && lay.pins[0].left >= lay.overflow.right + 3.9f &&
              std::abs(lay.pins[0].right - 1388) < 0.01f,
            "customize is leftmost in the More zone, with its pins draggable to the right");
        check(lay.pins[1].right > lay.pins[1].left && lay.pins[1].right <= lay.pins[3].left,
            "zone 1 pins pack left of the pinned apps");
        check(lay.apps_left > 0 && std::abs(lay.pins[3].left - lay.apps_left) < 0.01f &&
              lay.pins[5].right <= lay.sort.left - 9.9f,
            "pinned apps dock against the view group");
        const auto plain = ui::MakeToolbarLayout(1400, 1, 0, 12, 80, 0, 0, 0, 90, 90, 90, 6, 0, pins);
        const auto selected = ui::MakeToolbarLayout(1400, 1, 0, 12, 80, 0, 0, 0, 90, 90, 90, 6,
            ui::SelectionChipSpan(1, 80, 4), pins);
        check(selected.chip_edge > 0 && selected.apps_left < plain.apps_left &&
              selected.sort.left == plain.sort.left && selected.filter.left == plain.filter.left &&
              selected.group.left == plain.group.left,
            "selection chip pushes only the apps; the view group stays put");
    }
    // Shrinking the window must be monotonic: collapsing view labels or the
    // narrow tier may free room for pins, but previously folded commands must
    // not reappear just because the row got narrower.
    {
        ui::ToolbarPinOptions pins;
        pins.app_from = 12;
        pins.view_left_mask = (1u << 1) | (1u << 8);
        pins.view_right_mask = (1u << 0) | (1u << 10);
        int previous = 1000;
        bool labels_disappeared = false;
        bool monotonic = true;
        for (int width = 1500; width >= 320; --width) {
            const auto lay = ui::MakeToolbarLayout(static_cast<float>(width), 1, 0, 12, 80, 0,
                0, 0, 90, 90, 90, 15, 0, pins);
            int visible = 0;
            for (const auto& pin : lay.pins) visible += pin.right > pin.left ? 1 : 0;
            const bool labels = lay.sort.right - lay.sort.left > 64.0f;
            if (visible > previous || (labels_disappeared && labels)) {
                if (monotonic) std::printf("    shrink violation at width %d: pins %d -> %d, labels %d\n",
                    width, previous, visible, labels ? 1 : 0);
                monotonic = false;
            }
            if (!labels) labels_disappeared = true;
            previous = visible;
        }
        check(monotonic, "shrinking never restores folded pins or collapsed view labels");
    }
    std::printf("[%s] toolbar order: %zu layout cases, failures=%d\n", failures ? "FAIL" : "PASS", cases, failures);
    return failures ? 1 : 0;
}
