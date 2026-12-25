#include "picker_list_order.h"
#include "app_prefs.h"
#include "entry_sort.h"
#include "browser_groups.h"
#include "../common/json_utils.h"
#include "../common/localization.h"
#include "../common/path_utils.h"

#include <algorithm>

namespace pulse::app {

ui::PickerListOrder PickerListOrderPrefs::Resolve(const std::wstring& folder) const {
    ui::PickerListOrder order;
    const FolderSort sort = sorts.Find(folder).value_or(sorts.Default());
    order.column = static_cast<int>(sort.column);
    order.descending = sort.direction == ui::SortDirection::Desc;
    order.folder_mode = sorts.FindFolderMode(folder).value_or(folder_sort_mode);
    if (order.folder_mode < 0 || order.folder_mode > 2) order.folder_mode = 0;
    order.placement_scope = folder_placement_scope == 1 ? 1 : 0;
    order.group_by = PickerSupportedGroup(static_cast<int>(groups.Resolve(folder)));
    order.tags = tags;
    if (order.group_by == static_cast<int>(GroupBy::Tag) && !order.tags) order.group_by = 0;
    return order;
}

std::shared_ptr<const PickerListOrderPrefs> PickerListOrderPrefsFromPrefs(const AppPrefs& prefs) {
    auto order = std::make_shared<PickerListOrderPrefs>();
    order->columns = {prefs.details_columns, prefs.details_column_order, prefs.media_columns, prefs.media_views};
    order->sorts = prefs.folder_sorts;
    order->groups = prefs.folder_groups;
    order->folder_sort_mode = prefs.folder_sort_mode >= 0 && prefs.folder_sort_mode <= 2 ? prefs.folder_sort_mode : 0;
    order->folder_placement_scope =
        prefs.folder_placement_scope >= 0 && prefs.folder_placement_scope <= 1 ? prefs.folder_placement_scope : 0;
    order->tags = CurrentTagCatalog();
    return order;
}

std::shared_ptr<const PickerListOrderPrefs> ParsePickerListOrderPrefs(const std::wstring& json) {
    auto prefs = std::make_shared<PickerListOrderPrefs>();
    auto& columns = prefs->columns;
    ReadBrowserMediaPrefs(json, columns.media_columns, columns.media_views);
    columns.details_column_order = ui::ParseDetailsColumnOrder(pulse::json::ExtractString(
        json, L"details_column_order", ui::FormatDetailsColumnOrder(ui::kDetailsColumnOrderDefault)));
    prefs->sorts.ReadJson(json);
    prefs->groups.ReadJson(json);
    prefs->folder_sort_mode = pulse::json::ExtractInt(json, L"folder_sort_mode", 0);
    if (prefs->folder_sort_mode < 0 || prefs->folder_sort_mode > 2) prefs->folder_sort_mode = 0;
    prefs->folder_placement_scope = pulse::json::ExtractInt(json, L"folder_placement_scope", 0);
    if (prefs->folder_placement_scope < 0 || prefs->folder_placement_scope > 1) prefs->folder_placement_scope = 0;
    return prefs;
}

int PickerSupportedGroup(int group_by) noexcept {
    switch (GroupByFromInt(group_by)) {
    case GroupBy::Name: case GroupBy::Date: case GroupBy::Type: case GroupBy::Size:
    case GroupBy::Tag: case GroupBy::Location:
        return group_by;
    default:
        return 0;
    }
}

void OrderPickerEntries(std::vector<ui::PickerEntry>& entries, const std::vector<fs::DirEntry>& rows,
                        const std::wstring& folder, const ui::PickerListOrder& order,
                        MediaSortKeySource media_source) {
    const auto column = static_cast<ui::SortColumn>(order.column);
    const auto direction = order.descending ? ui::SortDirection::Desc : ui::SortDirection::Asc;
    const auto scope = FolderPlacementScopeFromInt(order.placement_scope);
    ScopedFolderSortMode folders(FolderSortModeFromInt(order.folder_mode), scope);
    EntryGrouping context;
    context.by = GroupByFromInt(PickerSupportedGroup(order.group_by));
    if (context.by == GroupBy::Date) context.clock = MakeGroupClock(column);
    context.clock.placement_scope = scope;
    if (context.by == GroupBy::Tag) context.clock.tags = TagGroupsForFolder(folder, order.tags);
    ScopedEntryGrouping grouping(std::move(context));
    std::vector<MediaSortKey> keys;
    if (media_source && ui::IsMediaSortColumn(column)) media_source(folder, rows, column, keys);
    const bool media = !keys.empty() && keys.size() == rows.size();
    const auto row = [&](const ui::PickerEntry& entry) -> const fs::DirEntry* {
        return entry.source < rows.size() ? &rows[entry.source] : nullptr;
    };
    std::stable_sort(entries.begin(), entries.end(), [&](const ui::PickerEntry& a, const ui::PickerEntry& b) {
        const fs::DirEntry* ra = row(a);
        const fs::DirEntry* rb = row(b);
        if (!ra || !rb) return ra != nullptr && rb == nullptr;
        if (media) return EntryLessWithMedia(*ra, *rb, column, direction, &keys[a.source], &keys[b.source]);
        return EntryLess(*ra, *rb, column, direction);
    });
}

std::shared_ptr<const ui::ListGroups> BuildPickerListGroups(const std::vector<fs::DirEntry>& rows,
                                                            const ui::PickerListOrder& order,
                                                            const std::set<std::wstring>& collapsed,
                                                            const std::wstring& folder) {
    const int group_by = PickerSupportedGroup(order.group_by);
    if (!group_by || rows.empty()) return nullptr;
    const GroupBy by = GroupByFromInt(group_by);
    const auto column = static_cast<ui::SortColumn>(order.column);
    const auto direction = order.descending ? ui::SortDirection::Desc : ui::SortDirection::Asc;
    GroupClock clock = by == GroupBy::Date ? MakeGroupClock(column) : GroupClock{};
    clock.folders = FolderSortModeFromInt(order.folder_mode);
    clock.placement_scope = FolderPlacementScopeFromInt(order.placement_scope);
    if (by == GroupBy::Tag) clock.tags = TagGroupsForFolder(folder, order.tags);
    auto groups = BrowserGroups(rows, nullptr, by, clock, column, direction, &collapsed, order.tags.get(), folder);
    return groups->empty() ? nullptr : groups;
}

} // namespace pulse::app
