#pragma once
#include "../app/extensions/ui_tree.h"
#include "fluent_components.h"
#include <functional>
#include <map>
#include <optional>
#include <vector>
namespace pulse::ui {
struct ExtensionLayoutCallbacks {
    std::function<bool(const extensions::UiNode &)> visible, enabled;
    std::function<int(const extensions::UiNode &)> selected;
    std::function<float(const extensions::UiNode &, float)> measure;
    std::function<float(const extensions::UiNode &, float)> feedback_height;
    std::function<void(const extensions::UiNode &, D2D1_RECT_F, D2D1_RECT_F, bool, bool)> place;
    // Optional content width in pixels for controls that size to their label (breadcrumbs); 0 = fill.
    std::function<float(const extensions::UiNode &)> intrinsic_width;
    // Optional label width in pixels of a badge: a horizontal stack made only of badges wraps
    // like a line of text (as many per row as fit) instead of splitting into equal cells.
    std::function<float(const extensions::UiNode &)> chip_width;
    // Optional least width in pixels a control needs to show its labels (segmented controls):
    // its max_width yields to it, so a label is never cut while the row has room.
    std::function<float(const extensions::UiNode &)> min_content_width;
};
class ExtensionTreeLayout {
  public:
    struct Viewport {
        const extensions::UiNode *node{};
        D2D1_RECT_F bounds{}, clip{};
        float offset = 0, content = 0;
        bool visible = true, enabled = true;
        size_t depth = 0;
    };
    void Reset();
    float Arrange(const extensions::UiNode &root, D2D1_RECT_F viewport, float outer_offset, float scale,
                  const ExtensionLayoutCallbacks &callbacks, bool scroll_only = false, float bleed_x = 0);
    const std::map<const extensions::UiNode *, Viewport> &Viewports() const { return viewports_; }
    const extensions::UiNode *HitScrollbar(float x, float y) const;
    fluent::ScrollbarSpec Scrollbar(const extensions::UiNode *node, bool expanded = false) const;
    bool HasRootScrollView() const noexcept;
    float RootScrollOffset() const noexcept;
    bool ScrollNestedAt(float x, float y, float delta);
    float ScrollRoot(float delta);
    bool ScrollAt(float x, float y, float delta);
    bool Drag(const extensions::UiNode *node, float y, float grab);
    std::optional<D2D1_RECT_F> Bounds(const extensions::UiNode *node) const;
    bool Reveal(const extensions::UiNode *node);

  private:
    struct Placement {
        D2D1_RECT_F bounds{};
        std::vector<const extensions::UiNode *> ancestors;
    };
    std::map<const extensions::UiNode *, Viewport> viewports_;
    std::map<const extensions::UiNode *, Placement> placements_;
    float scale_ = 1;
    const extensions::UiNode* cached_root_ = nullptr;
    float cached_width_ = 0;
    std::map<std::pair<const extensions::UiNode*, float>, float> measure_cache_, feedback_cache_;
    std::map<const extensions::UiNode*, bool> visible_cache_, enabled_cache_;
    std::map<const extensions::UiNode*, int> selected_cache_;
    struct Flow {
        int columns = 1;
        std::vector<float> widths;
        std::vector<char> row_end;  // wrapped chips: the visible child that ends each row
        bool EndRow(size_t index, int column) const {
            return row_end.empty() ? column == columns : row_end[index] != 0;
        }
    };
    float ConstrainWidth(const extensions::UiNode &node, float width, float floor = 0.0f) const;
    float ConstrainHeight(const extensions::UiNode &node, float height) const;
    bool ChildVisible(const extensions::UiNode &node, size_t index, const ExtensionLayoutCallbacks &callbacks) const;
    Flow ChildFlow(const extensions::UiNode &node, float width, const ExtensionLayoutCallbacks &callbacks) const;
    float Measure(const extensions::UiNode &node, float width, const ExtensionLayoutCallbacks &callbacks) const;
    float Place(const extensions::UiNode &node, float x, float y, float width, float root_height, D2D1_RECT_F clip,
                bool visible, bool enabled, std::vector<const extensions::UiNode *> &ancestors,
                const ExtensionLayoutCallbacks &callbacks, bool root = false, float allocated_height = 0);
};
} // namespace pulse::ui
