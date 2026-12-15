#pragma once

#include "entry_group.h"
#include "../ui/ui_view_model.h"
#include "../common/localization.h"
#include "../common/path_utils.h"
#include <set>

namespace pulse::app {

// The worker owns ordering. Both hosts project that order to the same group
// spans, never moving rows here or pairing a stale span with a newer snapshot.
inline std::shared_ptr<ui::ListGroups> BrowserGroups(
    const std::vector<fs::DirEntry>& entries, const ui::PaneViewModel::FilterMap* filter,
    GroupBy by, const GroupClock& clock, ui::SortColumn column, ui::SortDirection direction,
    const std::set<std::wstring>* collapsed, const TagCatalogSnapshot* tag_catalog,
    const std::wstring& location = {}) {
    auto groups = std::make_shared<ui::ListGroups>();
    const size_t rows = filter ? filter->size() : entries.size();
    // A key seen twice means the snapshot is not in grouped order yet
    // (re-sort pending, day rollover): draw it flat until it is.
    std::set<std::wstring> seen;
    bool contiguous = true;
    int prev = -1;
    int prev_rank = 0;
    for (size_t row = 0; row < rows; ++row) {
        const int src = filter ? (*filter)[row] : static_cast<int>(row);
        if (src < 0 || static_cast<size_t>(src) >= entries.size()) {
            if (!groups->empty()) ++groups->back().count;
            continue;
        }
        const fs::DirEntry& e = entries[static_cast<size_t>(src)];
        const int rank = GroupRank(e, by, clock);
        if (groups->empty() || prev < 0 ||
            GroupCompareRanks(entries[static_cast<size_t>(prev)], e, by,
                              column, direction, prev_rank, rank, clock) != 0) {
            ui::ListGroup g;
            g.first = static_cast<int>(row);
            g.rank = rank;
            g.sample = src;
            g.key = GroupKey(e, by, clock);
            g.collapsed = collapsed && collapsed->contains(g.key);
            if (by == GroupBy::Tag && tag_catalog && g.rank >= 0 &&
                static_cast<size_t>(g.rank) < tag_catalog->tags.size()) {
                g.label = tag_catalog->tags[static_cast<size_t>(g.rank)].name;
                g.color_rgb = tag_catalog->tags[static_cast<size_t>(g.rank)].rgb;
            }
            if (by == GroupBy::Location) {
                g.label = GroupLocationLabel(e);
                if (g.label.empty() && !location.empty()) g.label = path::StripExtendedPathPrefix(location);
            }
            if (by == GroupBy::AiDup) g.label = e.change_old_path;
            if (IsMediaGroup(by))   // empty: 未知 (the renderer names it)
                g.label = g.rank < 0 ? l10n::Get(l10n::StringId::GroupFolders) : MediaGroupLabel(clock, g.rank);
            if (IsExtensionGroup(by))
                g.label = g.rank < 0 ? l10n::Get(l10n::StringId::GroupFolders)
                                     : ExtensionGroupLabel(clock, g.rank);
            if (rank == kFolderGroupRank) g.label = l10n::Get(l10n::StringId::GroupFolders);
            if (!seen.insert(g.key).second) {
                contiguous = false;
                break;
            }
            groups->push_back(std::move(g));
        }
        ui::ListGroup& g = groups->back();
        ++g.count;
        if (!e.is_dir) g.bytes += e.size;
        prev = src;
        prev_rank = rank;
    }
    if (!contiguous) groups->clear();
    return groups;
}

} // namespace pulse::app
