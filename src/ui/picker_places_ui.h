#pragma once
#include "../common/picker_places_snapshot.h"
#include "../common/picker_tray_consume.h"
#include "../common/localization.h"
#include "folder_picker_model.h"
#include "browser_sidebar_items.h"
#include "ui_view_model.h"
#include "drag_drop.h"
#include <algorithm>

namespace pulse::ui {
inline constexpr int kPickerQuickSection = 1;
inline constexpr int kPickerAppCommonSection = 2;   // 「{程序} 常用」
inline constexpr int kPickerFavoritesSection = 7;
inline constexpr int kPickerWorkspacesSection = 8; // reserved in saved section order
inline constexpr int kPickerNetworksSection = 9;
inline constexpr int kPickerTraySection = 50;
inline constexpr wchar_t kPickerGroupPrefix[] = L"pulse:star-group:";
inline constexpr wchar_t kPickerTrayTokenPrefix[] = L"pulse-picker-tray:";

inline void FilterPickerHiddenPlaces(WindowViewModel& vm, const std::vector<std::wstring>& hidden) {
    for (auto& group : vm.sidebar) {
        int hidden_indent = -1;
        std::erase_if(group.items, [&](const SidebarItem& item) {
            if (hidden_indent >= 0 && item.indent > hidden_indent) return true;
            hidden_indent = -1;
            if (std::any_of(hidden.begin(), hidden.end(), [&](const auto& path) { return SamePickerPath(path, item.path); })) {
                hidden_indent = item.indent;
                return true;
            }
            return false;
        });
    }
}

struct PickerKnownFolder {
    std::wstring path;
    const BrowserFolder* folder;
};

inline void ApplyPickerFolderIcon(SidebarItem& item, const std::vector<PickerKnownFolder>& known) {
    for (const auto& place : known) {
        if (!SamePickerPath(place.path, item.path)) continue;
        item.icon_glyph = place.folder->glyph;
        item.fallback_text = place.folder->fallback;
        item.icon_color = HexColor(place.folder->color);
        if (item.label.empty()) item.label = l10n::Get(place.folder->label);
        return;
    }
}

template<class LeafName, class Skip>
inline void AppendPickerFavorites(WindowViewModel& vm, const picker_places::Snapshot& data,
    bool collapsed, const std::unordered_set<std::wstring>& folded, LeafName leaf_name, Skip skip) {
    SidebarGroup favorites;
    favorites.id = kPickerFavoritesSection;
    favorites.header = l10n::Get(l10n::StringId::StarredItems);
    favorites.rail_header = l10n::Get(l10n::StringId::PickerRailFavorites);
    favorites.collapsed = collapsed;
    // An empty group remains a valid drop target. Only ungrouped rows can
    // be omitted when the same path already appears in the app's recent list.
    AppendBrowserFavorites(favorites, data.starred_items, data.starred_groups,
        {.show_empty_groups = true}, leaf_name,
        [&](const auto& group) { return folded.contains(group.id); },
        [&](const auto& path) {
            return skip(path) || std::any_of(favorites.items.begin(), favorites.items.end(),
                [&](const auto& item) { return SamePickerPath(item.path, path); });
        });
    vm.sidebar.push_back(std::move(favorites));
}

template<class LeafName>
inline void AppendPickerNetworkPlaces(WindowViewModel& vm, const picker_places::Snapshot& data,
    bool collapsed, LeafName leaf_name) {
    SidebarGroup network;
    network.id = kPickerNetworksSection;
    network.header = l10n::Get(l10n::StringId::SidebarNetworkLocations);
    network.rail_header = l10n::Get(l10n::StringId::SidebarRailNetworks);
    network.collapsed = collapsed;
    if (data.shared_available && data.sidebar_actions_available) network.add_action = SidebarAddAction::AddNetwork;
    for (const auto& entry : data.networks) {
        if (!picker_places::detail::DiskPath(entry.path) ||
            std::any_of(network.items.begin(), network.items.end(), [&](const auto& item) {
                return SamePickerPath(item.path, entry.path);
            })) continue;
        SidebarItem item;
        item.path = entry.path;
        item.label = entry.label.empty() ? leaf_name(entry.path) : entry.label;
        item.icon_glyph = L"\xE968";
        item.icon_color = HexColor(0x38BDF8);
        item.fallback_text = L"Net";
        item.ellipsize = true;
        network.items.push_back(std::move(item));
    }
    vm.sidebar.push_back(std::move(network));
}

struct PickerShortcutDrop {
    picker_places::ManagePlacesRequest change;
    bool add_favorite = false, reorder = false;
    explicit operator bool() const { return add_favorite || reorder || !change.paths.empty(); }
};
// Sidebar rows carry links only. Resolve by section and stable path, never by
// an index in an earlier snapshot, and never fall through to a file transfer.
inline PickerShortcutDrop ResolvePickerShortcutDrop(const picker_places::Snapshot& data,
        const HitTestResult& source, const HitTestResult& target, bool after) {
    using Action = picker_places::ManagePlacesAction;
    if (!data.shared_available || !data.sidebar_actions_available) return {};
    const bool row = target.region == HitTestResult::SidebarItem || target.region == HitTestResult::SidebarItemExpand;
    const bool header = target.region == HitTestResult::SidebarHeader || target.region == HitTestResult::SidebarHeaderAction;
    if (!row && !header) return {};
    if (source.path.starts_with(L"pulse:tag:")) {
        if (!row || source.sidebar_section != static_cast<int>(app::SidebarSectionId::Tags) ||
            target.sidebar_section != source.sidebar_section || source.path == target.path ||
            (!target.path.starts_with(L"pulse:tag:") && !app::IsTagGroupPath(target.path))) return {};
        const auto id = source.path.substr(std::wstring_view(L"pulse:tag:").size());
        return {{after ? Action::TagAfter : Action::TagBefore, {}, id, target.path}, false, true};
    }
    if (!picker_places::detail::DiskPath(source.path)) return {};
    const auto star = [&](const std::wstring& path) -> const picker_places::StarredItem* {
        for (const auto& item : data.starred_items) if (SamePickerPath(path, item.path)) return &item;
        return nullptr;
    };
    const auto pinned = [&](const std::wstring& path) {
        return std::any_of(data.quick_access.begin(), data.quick_access.end(), [&](const auto& item) {
            return item.pinned && SamePickerPath(path, item.path);
        });
    };
    const auto* item = star(source.path);
    const bool quick = source.sidebar_section == kPickerQuickSection;
    if (quick ? !pinned(source.path) : source.sidebar_section != kPickerFavoritesSection || !item) return {};
    if (target.sidebar_section == kPickerQuickSection) {
        if (!quick) {
            if (item->kind != 2 || pinned(source.path)) return {};
            return {{Action::PinQuickAccess, {source.path}, {}, {}}};
        }
        if (!row || !pinned(target.path) || SamePickerPath(source.path, target.path)) return {};
        return {{after ? Action::QuickAfter : Action::QuickBefore, {source.path, target.path}, {}, {}}, false, true};
    }
    if (target.sidebar_section != kPickerFavoritesSection) return {};
    const bool group = row && target.path.starts_with(kPickerGroupPrefix);
    const auto* anchor = row && !group ? star(target.path) : nullptr;
    if (row && !group && !anchor) return {};
    const auto group_id = group ? target.path.substr(std::size(kPickerGroupPrefix) - 1) :
        anchor ? anchor->group : std::wstring{};
    if (quick) {
        if (item) return {};
        return {{Action::SetGroup, {source.path}, group_id, {}}, true};
    }
    if (item->kind == 2 && item->group != group_id)
        return {{Action::SetGroup, {source.path}, group_id, {}}};
    if (!anchor || anchor == item || item->kind != anchor->kind || item->group != anchor->group) return {};
    return {{after ? Action::FavoriteAfter : Action::FavoriteBefore, {source.path, target.path}, {}, {}}, false, true};
}

struct PickerPlacesDrop {
    bool favorite = false;
    bool tray = false;
    bool quick = false;
    bool tag = false;
    bool pin = false;   // folders dropped on 「{程序} 常用」: pin them to the program
    DWORD effect = DROPEFFECT_NONE;
    std::wstring destination, group;
};

struct PickerPlacesDrag {
    bool pending = false, active = false, deferred_click = false, ctrl = false, shift = false;
    int row = -1;
    POINT start{};
    std::wstring filename_before;
    bool filename_from_selection = false;
    std::vector<picker_places::StarredItem> items;
    PickerPlacesDrop target;
};

inline PickerPlacesDrop ResolvePickerPlacesDrop(const WindowViewModel& vm,
    const picker_places::Snapshot& data, const HitTestResult& hit,
    const std::vector<picker_places::StarredItem>& items, DWORD keys) {
    PickerPlacesDrop result;
    if (items.empty()) return result;
    const bool header = hit.region == HitTestResult::SidebarHeader || hit.region == HitTestResult::SidebarHeaderAction;
    const bool item = hit.region == HitTestResult::SidebarItem || hit.region == HitTestResult::SidebarItemExpand;
    const bool tray_header = header && hit.index >= 0 && hit.index < static_cast<int>(vm.sidebar.size()) &&
        vm.sidebar[hit.index].id == kPickerTraySection;
    const bool tray_item = item && (hit.sidebar_section == kPickerTraySection || hit.path.starts_with(kPickerTrayTokenPrefix));
    if (tray_header || tray_item) {
        result.tray = true;
        if (!data.shared_available || items.size() > picker_places::kMaxStageTrayItems) return result;
        result.effect = DROPEFFECT_LINK;
        return result;
    }
    const bool quick_header = header && hit.index >= 0 && hit.index < static_cast<int>(vm.sidebar.size()) &&
        vm.sidebar[hit.index].id == kPickerQuickSection;
    const bool tag_row = item && hit.path.starts_with(L"pulse:tag:");
    if (quick_header || tag_row) {
        result.quick = quick_header;
        result.tag = tag_row;
        if (!data.shared_available || !data.sidebar_actions_available || items.size() > 64) return result;
        if (tag_row) result.group = hit.path.substr(std::wstring_view(L"pulse:tag:").size());
        if ((tag_row && result.group.empty()) || std::any_of(items.begin(), items.end(), [&](const auto& entry) {
            return (entry.kind != 2 && (quick_header || entry.kind != 1)) || !picker_places::detail::DiskPath(entry.path);
        })) return result;
        result.effect = DROPEFFECT_LINK;
        return result;
    }
    const bool common_header = header && hit.index >= 0 && hit.index < static_cast<int>(vm.sidebar.size()) &&
        vm.sidebar[hit.index].id == kPickerAppCommonSection &&
        vm.sidebar[hit.index].add_action == SidebarAddAction::PinToApp;
    const bool common_item = item && hit.sidebar_section == kPickerAppCommonSection && std::any_of(vm.sidebar.begin(), vm.sidebar.end(),
        [](const SidebarGroup& g) { return g.id == kPickerAppCommonSection && g.add_action == SidebarAddAction::PinToApp; });
    if (common_header || common_item) {
        result.pin = true;
        if (items.size() > 64 || std::any_of(items.begin(), items.end(), [](const auto& entry) { return entry.kind != 2; })) return result;
        result.effect = DROPEFFECT_LINK;
        return result;
    }
    const bool favorite_header = header && hit.index >= 0 && hit.index < static_cast<int>(vm.sidebar.size()) &&
        vm.sidebar[hit.index].id == kPickerFavoritesSection;
    const bool favorite_group = item && hit.path.starts_with(kPickerGroupPrefix);
    if (favorite_header || favorite_group) {
        result.favorite = true;
        if (!data.shared_available || items.size() > 64) return result;
        if (favorite_group) {
            result.group = hit.path.substr(std::size(kPickerGroupPrefix) - 1);
            if (std::none_of(data.starred_groups.begin(), data.starred_groups.end(),
                [&](const auto& group) { return group.id == result.group; })) return {};
            if (std::any_of(items.begin(), items.end(), [](const auto& entry) { return entry.kind != 2; })) return {};
        }
        result.effect = DROPEFFECT_LINK;
        return result;
    }
    if (!item || !IsPickerDiskPath(hit.path)) return result;
    // A starred file is a selection shortcut, never a destination folder.
    for (const auto& favorite : data.starred_items)
        if (SamePickerPath(favorite.path, hit.path) && favorite.kind != 2) return result;
    std::vector<std::wstring> sources;
    for (const auto& source : items) sources.push_back(source.path);
    if (DropIntoOwnFolder(sources, hit.path)) return result;
    result.destination = hit.path;
    result.effect = ComputeDropEffect(keys, sources.front(), result.destination, DROPEFFECT_COPY | DROPEFFECT_MOVE);
    return result;
}
} // namespace pulse::ui
