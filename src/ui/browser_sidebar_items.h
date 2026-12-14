#pragma once

#include "../app/app_model.h"
#include "../app/browser_favorites.h"
#include "../common/localization.h"
#include "FluentTokens.h"
#include "ui_view_model.h"
#include <knownfolders.h>

namespace pulse::ui {

struct BrowserFolder {
    app::BuiltinQuickAccess builtin;
    const KNOWNFOLDERID* id;
    const wchar_t* glyph;
    const wchar_t* fallback;
    uint32_t color;
    l10n::StringId label;
    bool picker_default;
};

// Shared artwork and order. The picker uses the four defaults only when no
// quick-access list is available. Matching paths is left to each host.
inline const BrowserFolder kBrowserFolders[] = {
    {app::BuiltinQuickAccess::Desktop,   &FOLDERID_Desktop,   L"\xE7F4", L"Desktop",   0x38BDF8, l10n::StringId::Desktop,         true},
    {app::BuiltinQuickAccess::Downloads, &FOLDERID_Downloads, L"\xE896", L"Downloads", 0xC084FC, l10n::StringId::Downloads,       true},
    {app::BuiltinQuickAccess::Documents, &FOLDERID_Documents, L"\xE7C3", L"Docs",      0x60A5FA, l10n::StringId::PickerDocuments, true},
    {app::BuiltinQuickAccess::Pictures,  &FOLDERID_Pictures,  L"\xE91B", L"Pics",      0x34D399, l10n::StringId::PickerPictures,  true},
    {app::BuiltinQuickAccess::Music,     &FOLDERID_Music,     L"\xE8D6", L"Music",     0xF472B6, l10n::StringId::Music,           false},
    {app::BuiltinQuickAccess::Videos,    &FOLDERID_Videos,    L"\xE714", L"Video",     0xF59E0B, l10n::StringId::Videos,          false},
};

struct BrowserFavoriteOptions {
    int indent = 0;
    bool show_empty_groups = false;
};

// Hosts supply their own path labels, fold state and top-level visibility.
// A workspace or an open tab is not a favorite unless explicitly starred.
inline void AppendBrowserFavorites(SidebarGroup& target, const auto& items, const auto& groups,
                                   BrowserFavoriteOptions options, auto label, auto folded, auto skip) {
    const auto append = [&](const auto& entry, int indent) -> SidebarItem& {
        auto& child = target.items.emplace_back();
        child.path = entry.path;
        child.label = label(entry.path);
        child.indent = indent;
        child.starred_child = true;
        const bool file = static_cast<app::PlaceItemKind>(entry.kind) == app::PlaceItemKind::File;
        child.icon_glyph = file ? L"\xE8A5" : L"\xE8B7";
        child.fallback_text = file ? L"File" : L"Dir";
        child.icon_color = HexColor(0xFBBF24);
        if constexpr (requires { entry.badge; entry.badge_rgb; }) {
            child.badge = entry.badge;
            child.badge_color = HexColor(entry.badge_rgb);
        }
        return child;
    };
    bool line = false;
    for (const auto& row : app::BrowserStarredRows(items, groups, false, options.show_empty_groups)) {
        if (row.kind == app::StarredRow::Kind::Separator) {
            line = true;
            continue;
        }
        if (row.kind == app::StarredRow::Kind::Item) {
            const auto& item = items[row.index];
            if (!skip(item.path)) append(item, options.indent).divider_above = std::exchange(line, false);
            continue;
        }
        const auto group = std::find_if(groups.begin(), groups.end(),
            [&](const auto& candidate) { return candidate.id == row.group; });
        if (group == groups.end()) continue;
        auto& heading = target.items.emplace_back();
        heading.label = group->name;
        heading.path = app::MakeStarredGroupPath(group->id);
        heading.indent = options.indent;
        heading.starred_child = true;
        heading.icon_glyph = L"\xE8F1";
        heading.fallback_text = L"Grp";
        heading.icon_color = HexColor(0xFBBF24);
        heading.expandable = true;
        heading.expanded = !folded(*group);
        heading.show_count = true;
        heading.count = static_cast<int>(row.members.size());
        heading.divider_above = std::exchange(line, false);
        if (!heading.expanded) continue;
        for (size_t member : row.members) append(items[member], options.indent + 1);
    }
}

} // namespace pulse::ui
