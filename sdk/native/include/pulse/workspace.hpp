#pragma once
#include "client.hpp"

namespace pulse::sdk {

struct WorkspacePane {
    std::string directory;
    bool focused = false, loading = false, loaded_directory = false;
};

struct WorkspaceTab {
    uint32_t tab = 0, tab_count = 0, color = 0, layout = 0;
    bool active = false, pinned = false;
    std::vector<WorkspacePane> panes;
};

// pulse.actions V3. The cross-pane cursor is independent of the focused
// ActionsClient cursor. Neither cursor outlives its attachment.
class WorkspaceClient {
    PulseActionsV3 api_{};

    static void PULSE_CALL CopyTab(void* user, const PulseActionWorkspace* source) noexcept {
        if (!source || source->size < sizeof(*source) || source->tab >= source->tab_count ||
            (source->count && !source->panes)) return;
        try {
            WorkspaceTab tab;
            tab.tab = source->tab;
            tab.tab_count = source->tab_count;
            tab.color = source->color;
            tab.layout = source->layout;
            tab.active = source->active != 0;
            tab.pinned = source->pinned != 0;
            for (uint32_t i = 0; i < source->count; ++i) {
                const auto& p = source->panes[i];
                if (p.size < sizeof(p) || (p.directory.length && !p.directory.data)) return;
                tab.panes.push_back({std::string(p.directory.data ? p.directory.data : "", p.directory.length),
                    (p.flags & PULSE_ACTION_PANE_FOCUSED) != 0, (p.flags & PULSE_ACTION_PANE_LOADING) != 0,
                    (p.flags & PULSE_ACTION_PANE_DIRECTORY) != 0});
            }
            *static_cast<WorkspaceTab*>(user) = std::move(tab);
        } catch (...) {}
    }

public:
    static std::optional<WorkspaceClient> TryQuery(const Host& host) noexcept {
        WorkspaceClient client;
        auto& table = client.api_;
        if (host.Query(PULSE_ACTIONS_INTERFACE, PULSE_ACTIONS_VERSION_3, table) != PULSE_OK ||
            table.size < sizeof(table) || table.version != PULSE_ACTIONS_VERSION_3 ||
            !table.workspace_read || !table.pane_read || !table.view_set_filter || !table.view_set_group)
            return std::nullopt;
        return client;
    }

    PulseStatus ReadTab(uint32_t index, WorkspaceTab& tab) const noexcept {
        tab = {};
        if (!api_.workspace_read) return PULSE_ERROR_UNAVAILABLE;
        const auto status = api_.workspace_read(api_.context, index, CopyTab, &tab);
        if (status != PULSE_OK) return status;
        return tab.tab_count && tab.tab == index ? PULSE_OK : PULSE_ERROR_STATE;
    }

    PulseStatus ReadPane(uint32_t tab, uint32_t pane, ActionViewPage& page, uint64_t revision = 0,
                         uint32_t offset = 0, uint32_t limit = PULSE_ACTION_PAGE_LIMIT) const noexcept {
        page = {};
        if (!api_.pane_read) return PULSE_ERROR_UNAVAILABLE;
        const auto status = api_.pane_read(api_.context, tab, pane, revision, offset, limit,
                                           ActionsClient::CopyPage, &page);
        if (status != PULSE_OK) return status;
        if (!page.revision || (revision && page.revision != revision) ||
            offset != page.offset || page.items.size() > limit) {
            page = {};
            return PULSE_ERROR_STATE;
        }
        return PULSE_OK;
    }

    PulseStatus SetFilter(uint64_t focused_revision, std::string_view expression) const noexcept {
        if (!api_.view_set_filter) return PULSE_ERROR_UNAVAILABLE;
        if (expression.size() > 2044) return PULSE_ERROR_ARGUMENT;
        return api_.view_set_filter(api_.context, focused_revision,
            {expression.data(), static_cast<uint32_t>(expression.size())});
    }

    PulseStatus SetGroup(uint64_t focused_revision, uint32_t group, std::string_view column_id = {}) const noexcept {
        if (!api_.view_set_group) return PULSE_ERROR_UNAVAILABLE;
        if (column_id.size() > 64) return PULSE_ERROR_ARGUMENT;
        return api_.view_set_group(api_.context, focused_revision, group,
            {column_id.data(), static_cast<uint32_t>(column_id.size())});
    }
};

} // namespace pulse::sdk
