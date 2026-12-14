#pragma once
#include "../app/places.h"
#include "../common/localization.h"
#include "FluentTokens.h"
#include "ui_view_model.h"

namespace pulse::ui {

// A picker keeps its own fold overrides. The main host persists them in PlacesCatalog.
inline void AppendBrowserTags(SidebarGroup& out, const app::PlacesCatalog& places,
                              const std::unordered_set<std::wstring>* toggled = nullptr) {
    const auto tag_row = [&](size_t index, int indent) {
        const auto& t = places.tags[index];
        SidebarItem tag;
        tag.label = t.name;
        tag.path = app::MakeTagPath(t.id);
        tag.is_tag = true;
        tag.show_count = true;
        tag.count = static_cast<int>(t.paths.size());
        tag.tag_dot = HexColor(t.rgb);
        tag.indent = indent;
        return tag;
    };
    const auto header_row = [](const std::wstring& id, const std::wstring& name,
                               bool expandable, bool expanded, int count) {
        SidebarItem item;
        item.label = name;
        item.path = app::MakeTagGroupPath(id);
        item.icon_glyph = L"\xE8B7";
        item.expandable = expandable;
        item.expanded = expanded;
        item.show_count = true;
        item.count = count;
        return item;
    };
    const app::TagSidebarMode mode = places.tag_sidebar_mode;
    if (mode != app::TagSidebarMode::AllByGroup) {
        for (int slot = 1; slot <= app::kMaxFavoriteTags; ++slot) {
            if (const int index = places.FavoriteTagIndex(slot); index >= 0)
                out.items.push_back(tag_row(static_cast<size_t>(index), 0));
        }
    }
    if (mode != app::TagSidebarMode::FavoritesOnly) {
        const bool skip_favorites = mode == app::TagSidebarMode::FavoritesAndGroups;
        std::vector<size_t> loose;
        for (size_t i = 0; i < places.tags.size(); ++i) {
            const auto& t = places.tags[i];
            if (!(skip_favorites && t.favorite > 0) && places.TagGroupOf(t).empty()) loose.push_back(i);
        }
        for (const auto& group : places.tag_groups) {
            std::vector<size_t> members;
            for (size_t i = 0; i < places.tags.size(); ++i) {
                const auto& t = places.tags[i];
                if (!(skip_favorites && t.favorite > 0) && places.TagGroupOf(t) == group.id)
                    members.push_back(i);
            }
            const bool collapsed = group.collapsed != (toggled && toggled->contains(group.id));
            out.items.push_back(header_row(group.id, group.name, true, !collapsed,
                                           static_cast<int>(members.size())));
            if (collapsed) continue;
            for (size_t i : members) out.items.push_back(tag_row(i, 1));
        }
        const bool grouped = !places.tag_groups.empty();
        if (grouped && !loose.empty()) {
            out.items.push_back(header_row(L"", l10n::Get(l10n::StringId::TagUngrouped), false, true,
                                           static_cast<int>(loose.size())));
        }
        for (size_t i : loose) out.items.push_back(tag_row(i, grouped ? 1 : 0));
    }
}

} // namespace pulse::ui
