#pragma once

#include "ui_view_model.h"
#include <algorithm>
#include <unordered_set>

namespace pulse::ui::browser {

// Keep drag deferral, validation and editable filenames with the host. The
// gesture itself and the rows it reaches must agree in every browser.
enum class Selection { Replace, Toggle, Range, AddRange };

inline Selection Gesture(bool multi, bool ctrl, bool shift) noexcept {
    if (!multi) return Selection::Replace;
    if (shift) return ctrl ? Selection::AddRange : Selection::Range;
    return ctrl ? Selection::Toggle : Selection::Replace;
}

inline int RangeAnchor(int anchor, int focus, int target) noexcept {
    return anchor >= 0 ? anchor : (focus >= 0 ? focus : target);
}

inline bool ToggleRow(std::unordered_set<int>& rows, int source) {
    if (rows.erase(source)) return false;
    rows.insert(source);
    return true;
}

// Source indices are stable within a snapshot. Filters and tree views can
// remap them, and collapsed rows still occupy indices in the view.
template<class Selectable>
bool SelectRange(std::unordered_set<int>& selected, int& anchor, int from, int to,
                 const PaneViewModel* view, bool additive, Selectable selectable) {
    const auto* groups = view ? view->Groups() : nullptr;
    const auto visible = [&](int row) {
        if (row < 0 || (view && static_cast<size_t>(row) >= view->EntryCount())) return false;
        if (groups) for (const auto& group : *groups) {
            if (row < group.first) break;
            if (row < group.first + group.count) return !group.collapsed;
        }
        return true;
    };
    const int last = view ? view->ViewIndex(to) : to;
    if (!visible(last) || !selectable(to)) return false;
    int first = view ? view->ViewIndex(from) : from;
    if (!visible(first) || !selectable(from)) {
        first = last;
        anchor = to;
    } else if (anchor < 0) anchor = from;
    const int lo = (std::min)(first, last);
    const int hi = (std::max)(first, last);
    if (!additive) selected.clear();
    const auto count = static_cast<size_t>(hi - lo + 1);
    if (count > selected.bucket_count()) selected.reserve(count);
    size_t group_index = 0;
    for (int row = lo; row <= hi; ++row) {
        if (groups) {
            while (group_index < groups->size() &&
                   row >= (*groups)[group_index].first + (*groups)[group_index].count) ++group_index;
            if (group_index < groups->size()) {
                const auto& group = (*groups)[group_index];
                if (group.collapsed && row >= group.first) {
                    row = group.first + group.count - 1;
                    continue;
                }
            }
        }
        const int source = view ? view->SourceIndex(row) : row;
        if (source >= 0 && selectable(source)) selected.insert(source);
    }
    return true;
}

} // namespace pulse::ui::browser
