#include "../ui/column_strip_layout.h"
#include <cmath>
#include <cstdio>

int main() {
    using namespace pulse::ui;
    int failures = 0;
    auto check = [&](bool ok, const char* label) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
        failures += !ok;
    };
    check(ColumnStripWidthSlot(2, 3) == 1 && ColumnStripWidthSlot(0, 3) == 3 &&
          ColumnStripWidthSlot(kColumnStripChildId, 3) == 0 &&
          ColumnStripWidthSlot(kColumnStripBodyId, 3) == kColumnStripBodySlot,
          "widths follow ancestor depth, child and current-folder identity");
    check(ColumnStripWidthDip({1.0f, 900.0f}, 0) == kColumnStripMinDip &&
          ColumnStripWidthDip({1.0f, 900.0f}, 1) == kColumnStripMaxDip, "stored widths respect limits");
    for (float scale : {1.0f, 1.25f, 1.5f, 2.0f}) {
        for (float width : {200.0f, 360.0f, 640.0f, 1200.0f}) {
            const auto bounds = D2D1::RectF(10, 20, 10 + width * scale, 600 * scale);
            const auto layout = LayoutColumnStrip(bounds, 80 * scale, 12, true, {}, scale);
            check(layout.body.left >= bounds.left && layout.body.right <= bounds.right &&
                  layout.body.right >= layout.body.left, "current pane remains inside bounds across DPI and narrow widths");
            check(!layout.active || layout.body.right - layout.body.left >=
                      std::fmin(kColumnStripDefaultDip, width) * scale - .01f,
                  "ancestors and child preserve the current folder's column width");
            check(std::abs(layout.scroll_px - layout.max_scroll_px) < .01f,
                  "initial ancestor viewport stays beside immediate parent");
            const auto scrolled = LayoutColumnStrip(bounds, 80 * scale, 12, true, {}, scale, 100000);
            check(scrolled.scroll_px == 0, "horizontal overscroll clamps at oldest ancestor");
            const auto anchored = LayoutColumnStrip(bounds, 80 * scale, 12, true, {}, scale, 0.0f, 80.0f);
            check(!layout.active || std::abs(anchored.body.left - std::fmin(layout.body.left, bounds.left + 80.0f * scale)) < .01f,
                  "clicked ancestor anchor keeps the body at the old coordinate when there is room");
            const auto clipped = LayoutColumnStrip(bounds, 80 * scale, 12, true, {}, scale, 0.0f, 0.0f);
            check(!layout.active || std::abs(clipped.body.left - std::fmin(layout.body.left,
                      bounds.left + kColumnStripMinAnchorViewportDip * scale)) < .01f,
                  "clipped anchor keeps a usable ancestor viewport without taking room from the body or child");
            const auto root = LayoutColumnStrip(bounds, 80 * scale, 0, false, {}, scale);
            check(root.active && root.body.left == bounds.left && root.columns.empty(),
                  "a root folder alone is one column at the left");
        }
    }
    for (float scale : {1.0f, 1.25f, 1.5f, 2.0f}) {
        const auto pane = [&](float dip) { return D2D1::RectF(10, 20, 10 + dip * scale, 600 * scale); };
        // Once an ancestor click returns to this depth, all its ancestors fit
        // even with the selected-folder child column. The clicked column may
        // have been almost flush left in the previous, longer strip.
        const auto back = LayoutColumnStrip(pane(1200), 80 * scale, 3, true, {}, scale, 0.0f, 80.0f);
        check(back.max_scroll_px < .01f && back.columns.size() == 4 &&
                  back.columns.front().id == 0 && std::abs(back.columns.front().rect.left - pane(1200).left) < .01f &&
                  std::abs(back.body.left - (pane(1200).left + 720 * scale)) < .01f,
              "#930: a shallow mouse return restores the full ancestor strip when all columns fit");

        const auto keyboard = LayoutColumnStrip(pane(960), 80 * scale, 3, false, {}, scale);
        const auto no_child = LayoutColumnStrip(pane(960), 80 * scale, 3, false, {}, scale, 80.0f, 80.0f);
        check(no_child.columns.size() == keyboard.columns.size() && no_child.columns.size() == 3 &&
                  no_child.max_scroll_px < .01f && no_child.scroll_px < .01f &&
                  std::abs(no_child.body.left - keyboard.body.left) < .01f,
              "#930: a former mouse anchor does not differ from keyboard/history when every ancestor fits");

        const auto narrow = LayoutColumnStrip(pane(640), 80 * scale, 2, true, {}, scale, 0.0f, 80.0f);
        const auto narrow_left = LayoutColumnStrip(pane(640), 80 * scale, 2, true, {}, scale, 100000, 80.0f);
        check(narrow.max_scroll_px > 0 && narrow.scroll_px == narrow.max_scroll_px &&
                  std::abs(narrow.body.left - (pane(640).left + 80.0f * scale)) < .01f &&
                  narrow_left.scroll_px == 0 && !narrow_left.columns.empty() && narrow_left.columns.front().id == 0,
              "#623: a genuinely overflowing clicked pane preserves the anchor and can scroll to the root");

        std::vector<float> widths(kColumnStripBodySlot + 1, 0);
        widths[0] = 160; widths[1] = widths[2] = 120; widths[kColumnStripBodySlot] = 180;
        const auto resized = LayoutColumnStrip(pane(640), 80 * scale, 2, true, widths, scale, 0.0f, 0.0f);
        check(resized.max_scroll_px < .01f && resized.columns.size() == 3 &&
                  resized.columns.front().id == 0 && std::abs(resized.body.left - (pane(640).left + 240 * scale)) < .01f,
              "#930: fitted custom ancestor widths take precedence over a clipped old anchor");
    }
    return failures ? 1 : 0;
}
