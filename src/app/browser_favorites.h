#pragma once

#include "places.h"
#include <algorithm>
#include <type_traits>

namespace pulse::app {

// The catalog and the picker snapshot both carry ordered items and named groups.
// Only the catalog has separator metadata. Empty groups are picker drop targets.
inline std::vector<StarredRow> BrowserStarredRows(const auto& items, const auto& groups,
                                                  bool folders_only, bool include_empty = false) {
    const auto is_file = [](const auto& item) {
        return static_cast<PlaceItemKind>(item.kind) == PlaceItemKind::File;
    };
    const auto has_separator = [](const auto& entry) {
        if constexpr (requires { entry.separator_after; }) return entry.separator_after;
        else return false;
    };
    std::vector<StarredRow> rows;
    rows.reserve(items.size());
    using Group = typename std::remove_cvref_t<decltype(groups)>::value_type;
    const auto group_of = [&](const auto& item) -> const Group* {
        if (item.group.empty() || is_file(item)) return nullptr;
        const auto it = std::find_if(groups.begin(), groups.end(),
                                     [&](const auto& group) { return group.id == item.group; });
        return it == groups.end() ? nullptr : &*it;
    };
    std::vector<std::wstring> placed;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& item = items[i];
        if (folders_only && is_file(item)) continue;
        bool separator = has_separator(item);
        if (const auto* group = group_of(item)) {
            if (std::find(placed.begin(), placed.end(), group->id) != placed.end()) continue;
            placed.push_back(group->id);
            StarredRow row;
            row.kind = StarredRow::Kind::Group;
            row.index = i;
            row.group = group->id;
            for (size_t j = i; j < items.size(); ++j)
                if (!is_file(items[j]) && items[j].group == group->id) row.members.push_back(j);
            rows.push_back(std::move(row));
            separator = has_separator(*group);
        } else {
            StarredRow row;
            row.index = i;
            rows.push_back(std::move(row));
        }
        if (separator) {
            StarredRow line;
            line.kind = StarredRow::Kind::Separator;
            line.index = i;
            rows.push_back(std::move(line));
        }
    }
    if (include_empty) {
        for (const auto& group : groups) {
            if (group.id.empty() || std::find(placed.begin(), placed.end(), group.id) != placed.end()) continue;
            placed.push_back(group.id);
            StarredRow row;
            row.kind = StarredRow::Kind::Group;
            row.group = group.id;
            rows.push_back(std::move(row));
        }
    }
    // A trailing line separates nothing.
    if (!rows.empty() && rows.back().kind == StarredRow::Kind::Separator) rows.pop_back();
    return rows;
}

} // namespace pulse::app
