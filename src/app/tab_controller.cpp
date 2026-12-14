#include "tab_controller.h"

#include "context_menu.h"
#include "last_tab_close.h"
#include "keymap.h"
#include "../common/localization.h"

#include <algorithm>
#include <functional>
#include <memory>

namespace pulse::app {

namespace {

const wchar_t* TabText(pulse::l10n::StringId id) {
    return pulse::l10n::Get(id).c_str();
}

using Text = pulse::l10n::StringId;

constexpr uint32_t kPalette[] = {
    0xE74856, 0xF7630C, 0xFFB900, 0x6CCB5F,
    0x00B7C3, 0x0078D4, 0x8661C5, 0xE3008C,
};

ui::FluentMenuItem MenuItem(int command, const wchar_t* text,
                            const wchar_t* glyph = nullptr) {
    ui::FluentMenuItem item;
    item.command = command;
    item.text = text;
    if (glyph) item.glyph = glyph;
    return item;
}

} // namespace

const uint32_t* TabController::Palette() noexcept {
    return kPalette;
}

TabGroup* TabController::FindGroup(WindowTabs& tabs, int id) const {
    for (auto& group : tabs.tab_groups) {
        if (group.id == id) return &group;
    }
    return nullptr;
}

void TabController::Changed() const {
    if (callbacks_.invalidate) callbacks_.invalidate();
}

void TabController::LayoutChanged() const {
    if (callbacks_.layout_changed) callbacks_.layout_changed();
}

void TabController::WillChangeLayout() const {
    if (callbacks_.will_change_layout) callbacks_.will_change_layout();
}

// A tab the user created from a menu. `path` is its context folder, which the
// new-tab setting may swap for the default location (empty = This PC).
void TabController::OpenCreatedTab(WindowTabs& tabs, size_t index, std::wstring path,
                                   int group_id) {
    if (callbacks_.default_new_tab) callbacks_.default_new_tab(path);
    WillChangeLayout();
    tabs.NewTabAtLocation(index, path);
    if (group_id != 0) SetTabGroup(tabs, tabs.active, group_id);
    LayoutChanged();
    Tab* created = tabs.Active() ? tabs.Active()->ActiveFolder() : nullptr;
    if (!created) return;
    if (callbacks_.load_tab) callbacks_.load_tab(*created);
}

void TabController::DuplicateTab(WindowTabs& tabs, size_t index) {
    if (index >= tabs.items.size()) return;
    const Tab* folder = tabs.items[index]->ActiveFolder();
    const std::wstring path = folder ? folder->current_path : L"C:\\";
    WillChangeLayout();
    tabs.NewTabAtLocation(index + 1, path);
    LayoutChanged();
    if (callbacks_.load_tab) {
        if (Tab* created = tabs.Active()->ActiveFolder()) callbacks_.load_tab(*created);
    }
}

void TabController::ToggleGroupCollapse(WindowTabs& tabs, int group_id) {
    TabGroup* group = FindGroup(tabs, group_id);
    if (!group) return;
    group->collapsed = !group->collapsed;
    if (group->collapsed && tabs.active < tabs.items.size() &&
        tabs.items[tabs.active]->tab_group == group_id) {
        const auto visible = [&](size_t index) {
            const int owner = tabs.items[index]->tab_group;
            if (owner == 0) return true;
            const TabGroup* candidate = FindGroup(tabs, owner);
            return !candidate || !candidate->collapsed;
        };
        const size_t current = tabs.active;
        size_t target = tabs.items.size();
        for (size_t i = current + 1; i < tabs.items.size(); ++i) {
            if (visible(i)) { target = i; break; }
        }
        if (target == tabs.items.size()) {
            for (size_t i = current; i-- > 0;) {
                if (visible(i)) { target = i; break; }
            }
        }
        if (target < tabs.items.size()) {
            WillChangeLayout();
            tabs.SwitchTab(target);
            LayoutChanged();
        }
    }
    Changed();
}

uint32_t TabController::FirstUnusedColor(const WindowTabs& tabs) const {
    for (uint32_t color : kPalette) {
        const bool used = std::any_of(tabs.tab_groups.begin(), tabs.tab_groups.end(),
            [color](const TabGroup& group) { return group.color_rgb == color; });
        if (!used) return color;
    }
    return kPalette[tabs.tab_groups.size() % std::size(kPalette)];
}

void TabController::CreateGroupAndEdit(WindowTabs& tabs, int tab_index, POINT screen_pt,
                                       ui::FluentMenu& menu) {
    if (tab_index < 0 || tab_index >= static_cast<int>(tabs.items.size())) return;
    if (tabs.items[static_cast<size_t>(tab_index)]->pinned) return;
    TabGroup group;
    group.id = tabs.next_tab_group_id++;
    group.color_rgb = FirstUnusedColor(tabs);
    tabs.tab_groups.push_back(group);
    SetTabGroup(tabs, static_cast<size_t>(tab_index), group.id);
    Changed();
    ShowGroupMenu(tabs, group.id, screen_pt, menu);
}

void TabController::ShowGroupMenu(WindowTabs& tabs, int group_id, POINT screen_pt,
                                  ui::FluentMenu& menu) {
    TabGroup* group = FindGroup(tabs, group_id);
    if (!group) return;
    const int id = group->id;
    menu.SetFilterPlaceholder(TabText(Text::TabGroupName));
    menu.SetInitialFilterText(group->name);
    menu.SetFilterMinWidth(260.0f);
    const auto build = [&](const std::wstring& query) {
        TabGroup* current = FindGroup(tabs, id);
        if (current && current->name != query) {
            current->name = query;
            Changed();
        }
        std::vector<ui::FluentMenuItem> items;
        ui::FluentMenuItem colors;
        for (int i = 0; i < static_cast<int>(std::size(kPalette)); ++i) {
            ui::FluentMenuSwatch swatch;
            swatch.command = CmdTabColorBase + i;
            swatch.color = ui::HexColor(kPalette[i]);
            swatch.checked = current && current->color_rgb == kPalette[i];
            colors.quick_swatches.push_back(swatch);
        }
        colors.separator_after = true;
        items.push_back(std::move(colors));
        items.push_back(MenuItem(CmdTabGroupNewTab, TabText(Text::TabGroupNew)));
        items.push_back(MenuItem(CmdTabGroupUngroup, TabText(Text::TabUngroup)));
        items.push_back(MenuItem(CmdTabGroupClose, TabText(Text::TabGroupClose)));
        return items;
    };
    const int command = menu.TrackPopup(screen_pt, build(group->name), build);
    menu.SetFilterPlaceholder(TabText(Text::TabMenuSearch));

    if (command >= CmdTabColorBase &&
        command < CmdTabColorBase + static_cast<int>(std::size(kPalette))) {
        if (TabGroup* current = FindGroup(tabs, id)) {
            current->color_rgb = kPalette[command - CmdTabColorBase];
        }
    } else if (command == CmdTabGroupNewTab) {
        int last_member = -1;
        for (int i = 0; i < static_cast<int>(tabs.items.size()); ++i) {
            if (tabs.items[static_cast<size_t>(i)]->tab_group == id) last_member = i;
        }
        if (last_member >= 0) {
            const Tab* folder = tabs.items[static_cast<size_t>(last_member)]->ActiveFolder();
            OpenCreatedTab(tabs, static_cast<size_t>(last_member + 1),
                           folder ? folder->current_path : L"C:\\", id);
        }
    } else if (command == CmdTabGroupUngroup) {
        RemoveGroup(tabs, id);
    } else if (command == CmdTabGroupClose) {
        WillChangeLayout();
        std::vector<size_t> members;
        for (size_t i = 0; i < tabs.items.size(); ++i)
            if (tabs.items[i]->tab_group == id) members.push_back(i);
        ClosingTabs(tabs, members);
        for (int i = static_cast<int>(tabs.items.size()) - 1; i >= 0; --i) {
            if (tabs.items[static_cast<size_t>(i)]->tab_group == id) {
                tabs.CloseTab(static_cast<size_t>(i));
            }
        }
        RemoveGroup(tabs, id);
        LayoutChanged();
    }
    Changed();
}

void TabController::RemoveGroup(WindowTabs& tabs, int group_id) const {
    for (auto& tab : tabs.items) {
        if (tab->tab_group == group_id) tab->tab_group = 0;
    }
    tabs.tab_groups.erase(std::remove_if(tabs.tab_groups.begin(), tabs.tab_groups.end(),
        [group_id](const TabGroup& group) { return group.id == group_id; }),
        tabs.tab_groups.end());
}

void TabController::PruneEmptyGroups(WindowTabs& tabs) const {
    tabs.tab_groups.erase(std::remove_if(tabs.tab_groups.begin(), tabs.tab_groups.end(),
        [&](const TabGroup& group) {
            return std::none_of(tabs.items.begin(), tabs.items.end(),
                [&](const std::unique_ptr<LayoutTab>& tab) {
                    return tab->tab_group == group.id;
                });
        }), tabs.tab_groups.end());
}

// Tells closing_tabs which of `indices` WindowTabs::CloseTab (highest index
// first) will really close: not pinned tabs, and never the last tab.
void TabController::ClosingTabs(const WindowTabs& tabs, std::vector<size_t> indices) const {
    if (!callbacks_.closing_tabs) return;
    std::sort(indices.begin(), indices.end(), std::greater<size_t>());
    std::vector<size_t> closing;
    size_t remaining = tabs.items.size();
    for (size_t index : indices) {
        if (remaining <= 1) break;
        if (index >= tabs.items.size() || tabs.items[index]->pinned) continue;
        closing.push_back(index);
        --remaining;
    }
    if (!closing.empty()) callbacks_.closing_tabs(closing);
}

void TabController::CloseTabs(WindowTabs& tabs, int first, int last, int except) const {
    WillChangeLayout();
    std::vector<size_t> closing;
    for (int i = last; i >= first; --i)
        if (i != except && i >= 0) closing.push_back(static_cast<size_t>(i));
    ClosingTabs(tabs, std::move(closing));
    for (int i = last; i >= first; --i) {
        if (i != except) tabs.CloseTab(static_cast<size_t>(i));
    }
    PruneEmptyGroups(tabs);
    LayoutChanged();
}

void TabController::TogglePin(WindowTabs& tabs, int index) {
    if (index < 0 || index >= static_cast<int>(tabs.items.size())) return;
    LayoutTab& tab = *tabs.items[static_cast<size_t>(index)];
    size_t first_unpinned = 0;
    while (first_unpinned < tabs.items.size() && tabs.items[first_unpinned]->pinned) {
        ++first_unpinned;
    }
    const bool pin = !tab.pinned;
    if (pin) tab.tab_group = 0;
    tab.pinned = pin;
    if (pin && tab.marker_rgb == 0) {
        tab.marker_rgb = kPalette[static_cast<size_t>(index) % std::size(kPalette)];
    }
    tabs.MoveTab(static_cast<size_t>(index),
                 pin ? first_unpinned : (first_unpinned > 0 ? first_unpinned - 1 : 0));
    PruneEmptyGroups(tabs);
    Changed();
}

std::vector<ui::FluentMenuItem> TabController::BuildTabMenu(WindowTabs& tabs, int tab_index,
                                                            bool* closes_window_out) {
    std::vector<ui::FluentMenuItem> items;
    if (tab_index < 0 || tab_index >= static_cast<int>(tabs.items.size())) return items;
    LayoutTab& tab = *tabs.items[static_cast<size_t>(tab_index)];
    items.push_back(MenuItem(CmdTabNewRight, TabText(Text::TabNewRight), L"\xE710"));
    items.push_back(MenuItem(CmdTabDuplicate, TabText(Text::TabDuplicate), L"\xE8C8"));
    items.push_back(MenuItem(CmdTabRename,
        pulse::l10n::Get(pulse::l10n::StringId::TabRename).c_str(), L"\xE8AC"));
    ui::FluentMenuItem colors;
    colors.text = pulse::l10n::Get(pulse::l10n::StringId::TabColor);
    colors.glyph = L"\xE790";
    ui::FluentMenuItem palette;
    palette.palette_choice = true;
    for (int i = 0; i < static_cast<int>(std::size(kPalette)); ++i) {
        ui::FluentMenuSwatch swatch;
        swatch.command = CmdTabColorBase + i;
        swatch.color = ui::HexColor(kPalette[i]);
        swatch.checked = tab.marker_rgb == kPalette[i];
        palette.quick_swatches.push_back(swatch);
    }
    colors.children.push_back(std::move(palette));
    colors.children.push_back(MenuItem(CmdTabColorNone,
        pulse::l10n::Get(pulse::l10n::StringId::TabColorNone).c_str()));
    items.push_back(std::move(colors));
    items.push_back(MenuItem(CmdTabPin,
        TabText(tab.pinned ? Text::TabUnpin : Text::TabPin), L"\xE718"));
    items.back().separator_after = true;
    if (!tab.pinned && tab.tab_group == 0) {
        items.push_back(MenuItem(CmdTabAddToNewGroup,
            TabText(tabs.tab_groups.empty() ? Text::TabCreateGroup : Text::TabNewGroup), L"\xE8F4"));
        if (!tabs.tab_groups.empty()) {
            ui::FluentMenuItem join;
            join.text = TabText(Text::TabJoinGroup);
            join.glyph = L"\xE71B";
            for (size_t i = 0; i < tabs.tab_groups.size(); ++i) {
                auto child = MenuItem(CmdTabJoinGroupBase + static_cast<int>(i),
                    tabs.tab_groups[i].name.empty() ? TabText(Text::TabUnnamedGroup)
                                                    : tabs.tab_groups[i].name.c_str());
                join.children.push_back(std::move(child));
            }
            items.push_back(std::move(join));
        }
        items.back().separator_after = true;
    } else if (!tab.pinned) {
        items.push_back(MenuItem(CmdTabRemoveFromGroup, TabText(Text::TabRemoveGroup), L"\xE738"));
        items.back().separator_after = true;
    }
    items.push_back(MenuItem(CmdTabClose, TabText(Text::TabClose), L"\xE711"));
    const bool closes_window = LastTabClosesWindow(tabs.items.size(), tab.pinned,
        callbacks_.last_tab_closes_window && callbacks_.close_window &&
        callbacks_.last_tab_closes_window());
    items.back().enabled = closes_window || (!tab.pinned && tabs.items.size() > 1);
    items.push_back(MenuItem(CmdTabCloseOthers, TabText(Text::TabCloseOthers)));
    items.back().shortcut = ShownShortcut(L"Ctrl+Alt+W");
    items.push_back(MenuItem(CmdTabCloseRight, TabText(Text::TabCloseRight)));
    if (closes_window_out) *closes_window_out = closes_window;
    return items;
}

void TabController::ShowTabMenu(WindowTabs& tabs, int tab_index, POINT screen_pt,
                                ui::FluentMenu& menu) {
    if (tab_index < 0 || tab_index >= static_cast<int>(tabs.items.size())) return;
    LayoutTab& tab = *tabs.items[static_cast<size_t>(tab_index)];
    bool closes_window = false;
    auto items = BuildTabMenu(tabs, tab_index, &closes_window);
    const int command = menu.TrackPopup(screen_pt, std::move(items));
    if (command == CmdTabNewRight) {
        const Tab* current = tabs.Active() ? tabs.Active()->ActiveFolder() : nullptr;
        OpenCreatedTab(tabs, static_cast<size_t>(tab_index) + 1,
                       current ? current->current_path : L"C:\\");
    } else if (command == CmdTabRename) {
        std::wstring draft = LayoutTabTitle(tab);
        menu.SetFilterPlaceholder(pulse::l10n::Get(pulse::l10n::StringId::TabNameHint));
        menu.SetInitialFilterText(draft);
        menu.SetFilterMinWidth(320.0f);
        const auto build = [&](const std::wstring& query) {
            draft = query;
            return std::vector<ui::FluentMenuItem>{
                MenuItem(CmdTabNameSave, pulse::l10n::Get(pulse::l10n::StringId::TabNameSave).c_str()),
                MenuItem(CmdTabNameReset, pulse::l10n::Get(pulse::l10n::StringId::TabNameReset).c_str())};
        };
        const int choice = menu.TrackPopup(screen_pt, build(draft), build);
        menu.SetFilterPlaceholder(TabText(Text::TabMenuSearch));
        menu.SetFilterMinWidth(0.0f);
        if (choice == CmdTabNameSave || choice == CmdTabNameReset)
            RunTabCommand(tabs, tab_index, CmdTabNameSave, choice == CmdTabNameSave ? draft : std::wstring());
    } else if (command == CmdTabAddToNewGroup) {
        CreateGroupAndEdit(tabs, tab_index, screen_pt, menu);
        return;
    } else if (command == CmdTabClose) {
        if (closes_window) callbacks_.close_window();
        else CloseTabs(tabs, tab_index, tab_index);
    } else if (command != 0) {
        RunTabCommand(tabs, tab_index, command);
        return;
    }
    Changed();
}

bool TabController::RunTabCommand(WindowTabs& tabs, int tab_index, int command, const std::wstring& text) {
    if (tab_index < 0 || tab_index >= static_cast<int>(tabs.items.size())) return false;
    LayoutTab& tab = *tabs.items[static_cast<size_t>(tab_index)];
    const int colors = static_cast<int>(std::size(kPalette));
    const int groups = static_cast<int>(tabs.tab_groups.size());
    if (command == CmdTabDuplicate) {
        DuplicateTab(tabs, static_cast<size_t>(tab_index));
    } else if (command == CmdTabNameSave) {
        const size_t first = text.find_first_not_of(L" \t\r\n");
        tab.title = first == std::wstring::npos ? L""
            : text.substr(first, text.find_last_not_of(L" \t\r\n") - first + 1);
    } else if (command == CmdTabNameReset) {
        tab.title.clear();
    } else if (command >= CmdTabColorBase && command < CmdTabColorBase + colors) {
        tab.marker_rgb = kPalette[command - CmdTabColorBase];
    } else if (command == CmdTabColorNone) {
        tab.marker_rgb = 0;
    } else if (command == CmdTabPin) {
        TogglePin(tabs, tab_index);
        return true;
    } else if (command == CmdTabAddToNewGroup) {
        if (tab.pinned) return false;
        TabGroup group;
        group.id = tabs.next_tab_group_id++;
        group.name = text;
        group.color_rgb = FirstUnusedColor(tabs);
        tabs.tab_groups.push_back(group);
        SetTabGroup(tabs, static_cast<size_t>(tab_index), group.id);
    } else if (command == CmdTabRemoveFromGroup) {
        if (tab.tab_group == 0) return false;
        tab.tab_group = 0;
        NormalizeGroupRuns(tabs);
        PruneEmptyGroups(tabs);
    } else if (command == CmdTabCloseOthers) {
        if (tabs.items.size() < 2) return false;
        CloseTabs(tabs, 0, static_cast<int>(tabs.items.size()) - 1, tab_index);
    } else if (command == CmdTabCloseRight) {
        if (tab_index + 1 >= static_cast<int>(tabs.items.size())) return false;
        CloseTabs(tabs, tab_index + 1, static_cast<int>(tabs.items.size()) - 1);
    } else if (command >= CmdTabJoinGroupBase && command < CmdTabJoinGroupBase + groups) {
        if (tab.pinned) return false;
        SetTabGroup(tabs, static_cast<size_t>(tab_index),
                    tabs.tab_groups[static_cast<size_t>(command - CmdTabJoinGroupBase)].id);
    } else {
        return false;
    }
    Changed();
    return true;
}

} // namespace pulse::app
