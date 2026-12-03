#pragma once
#include "desktop_model.h"
#include <cwchar>
#include <string>
#include <unordered_set>
#include <vector>

namespace pulse::desktop::model {

// Ctrl+A selects inside one card only. `group_id` names the card: its members that
// pass 筛选, across all pages. Empty means the loose icons on the desktop itself;
// items that another card or the 应用 tile shows are never part of that.
inline std::vector<size_t> SelectAllScopeItems(const DesktopModelState& state,
                                               const std::vector<GroupComputedView>& views,
                                               const std::string& group_id) {
    std::vector<size_t> out;
    const bool organize = state.settings.organize_enabled;
    if (organize && !group_id.empty()) {
        for (const auto& view : views) {
            if (view.group_id != group_id) continue;
            for (const size_t index : view.shown_item_indices)
                if (index < state.items.size() && !state.items[index].hidden_by_mapped_group) out.push_back(index);
            break;
        }
        return out;
    }
    std::unordered_set<size_t> claimed;
    if (organize)
        for (const auto& view : views) claimed.insert(view.member_item_indices.begin(), view.member_item_indices.end());
    for (size_t i = 0; i < state.items.size(); ++i) {
        const auto& item = state.items[i];
        if (claimed.contains(i) || item.in_apps_tile || item.hidden_by_mapped_group ||
            !item.mapped_owner_group_id.empty())
            continue;
        if (organize && !item.force_loose && !item.pinned_group_id.empty()) continue;
        out.push_back(i);
    }
    return out;
}

// The card Ctrl+A works in: the one holding `anchor` (the focused or a selected file;
// a loose file means the loose icons), else `under_cursor`. Empty = the loose icons.
inline std::string SelectAllScopeGroup(const DesktopModelState& state,
                                       const std::vector<GroupComputedView>& views,
                                       const std::wstring& anchor, const std::string& under_cursor) {
    if (!state.settings.organize_enabled) return {};
    if (!anchor.empty()) {
        for (size_t i = 0; i < state.items.size(); ++i) {
            if (_wcsicmp(state.items[i].path.c_str(), anchor.c_str()) != 0) continue;
            for (const auto& view : views)
                for (const size_t index : view.member_item_indices)
                    if (index == i) return view.group_id;
            return {};
        }
    }
    return under_cursor;
}

}  // namespace pulse::desktop::model
