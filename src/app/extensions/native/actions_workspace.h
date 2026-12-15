#pragma once
#include "actions_view.h"
#include "../../entry_group.h"
#include <optional>

namespace pulse::extensions::native {

inline PulseStatus DescribeActionPanes(std::span<app::Pane* const> panes, const app::Pane* focused,
                                      ActionWorkspaceResult& result) {
    result.panes.resize(panes.size());
    result.directories.resize(panes.size());
    for (size_t i = 0; i < panes.size(); ++i) {
        const auto* pane = panes[i];
        if (!pane) return PULSE_ERROR_STATE;
        const auto& tab = pane->view;
        auto& flags = result.panes[i].flags;
        if (pane == focused) flags |= PULSE_ACTION_PANE_FOCUSED;
        if (tab.loading) flags |= PULSE_ACTION_PANE_LOADING;
        if (ValidateActionDirectory(&tab) == PULSE_OK) {
            flags |= PULSE_ACTION_PANE_DIRECTORY;
            result.directories[i] = json::Utf8(tab.current_path);
            if (result.directories[i].empty()) return PULSE_ERROR_STATE;
        }
    }
    return PULSE_OK;
}

inline void ApplyActionFilter(app::Tab& tab, const std::wstring& text) {
    tab.filter_text = text;
    // A flat Details tree overrides the filter map until the next BuildVm.
    // No expanded child rows or folder watches exist in this case.
    if (!text.empty() && tab.tree && tab.TreeEntries() == tab.snapshot.get()) tab.tree->Clear();
    tab.view_filter_map.reset();
    tab.view_cache_filter_text.clear();
    tab.scroll_y = 0;
    tab.scroll_x = 0;
}

inline std::optional<app::GroupBy> ResolveActionGroup(const ui::PaneViewModel& view, uint32_t group,
                                                      std::string_view package, const std::wstring& id) {
    using app::GroupBy;
    switch (group) {
    case PULSE_ACTION_GROUP_NONE: return GroupBy::None;
    case PULSE_ACTION_GROUP_NAME: return GroupBy::Name;
    case PULSE_ACTION_GROUP_DATE: return GroupBy::Date;
    case PULSE_ACTION_GROUP_TYPE: return GroupBy::Type;
    case PULSE_ACTION_GROUP_SIZE: return GroupBy::Size;
    case PULSE_ACTION_GROUP_TAG: return GroupBy::Tag;
    case PULSE_ACTION_GROUP_COLUMN: {
        const auto key = json::Wide(package) + L"/" + id;
        for (size_t i = 0; i < view.extension_columns.size() && i < 4; ++i) {
            if (view.extension_columns[i].key == key)
                return static_cast<GroupBy>(static_cast<size_t>(GroupBy::Extension0) + i);
        }
        break;
    }
    }
    return std::nullopt;
}

} // namespace pulse::extensions::native
