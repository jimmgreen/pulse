#pragma once
#include "client.hpp"
#include <functional>
#include <memory>
#include <utility>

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

// Owner UI thread, including Reset and destruction. Keep the handle until
// the last event of interest or reset it from inside a callback.
class WorkspaceSubscription {
    friend class WorkspaceClient;
    struct Slot : std::enable_shared_from_this<Slot> {
        std::function<void(const PulseActionWorkspaceEvent&)> fn;
        static void PULSE_CALL Deliver(void* user, const PulseActionWorkspaceEvent* event) noexcept {
            if (!user || !event || event->size < sizeof(*event)) return;
            try {
                const auto slot = static_cast<Slot*>(user)->shared_from_this();
                slot->fn(*event);
            } catch (...) {}
        }
    };
    void* context_ = nullptr;
    decltype(PulseActionsV4::workspace_unsubscribe) unsubscribe_ = nullptr;
    PulseWorkspaceSubscriptionId id_ = 0;
    std::shared_ptr<Slot> slot_;

public:
    WorkspaceSubscription() = default;
    WorkspaceSubscription(const WorkspaceSubscription&) = delete;
    WorkspaceSubscription& operator=(const WorkspaceSubscription&) = delete;
    WorkspaceSubscription(WorkspaceSubscription&& other) noexcept { *this = std::move(other); }
    WorkspaceSubscription& operator=(WorkspaceSubscription&& other) noexcept {
        if (this != &other) {
            Reset();
            context_ = other.context_;
            unsubscribe_ = other.unsubscribe_;
            id_ = std::exchange(other.id_, 0);
            slot_ = std::move(other.slot_);
        }
        return *this;
    }
    ~WorkspaceSubscription() { Reset(); }
    PulseWorkspaceSubscriptionId Id() const noexcept { return id_; }
    void Reset() noexcept {
        const auto id = std::exchange(id_, 0);
        if (id) (void)unsubscribe_(context_, id);
        slot_.reset();
    }
};

// pulse.actions V3/V4. The cross-pane cursor is independent of the focused
// ActionsClient cursor. Neither cursor outlives its attachment.
class WorkspaceClient {
    PulseActionsV4 api_{};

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
        const auto status = host.Query(PULSE_ACTIONS_INTERFACE, PULSE_ACTIONS_VERSION_4, table);
        if (status == PULSE_ERROR_ABI || status == PULSE_ERROR_UNAVAILABLE) {
            PulseActionsV3 old{};
            if (host.Query(PULSE_ACTIONS_INTERFACE, PULSE_ACTIONS_VERSION_3, old) != PULSE_OK ||
                old.size < sizeof(old) || old.version != PULSE_ACTIONS_VERSION_3) return std::nullopt;
            table = {};
            table.context = old.context;
            table.workspace_read = old.workspace_read;
            table.pane_read = old.pane_read;
            table.view_set_filter = old.view_set_filter;
            table.view_set_group = old.view_set_group;
        } else if (status != PULSE_OK || table.size < sizeof(table) || table.version != PULSE_ACTIONS_VERSION_4 ||
                   !table.workspace_subscribe || !table.workspace_unsubscribe) return std::nullopt;
        if (!table.workspace_read || !table.pane_read || !table.view_set_filter || !table.view_set_group)
            return std::nullopt;
        return client;
    }

    bool SupportsEvents() const noexcept { return api_.workspace_subscribe != nullptr; }

    PulseStatus Subscribe(std::function<void(const PulseActionWorkspaceEvent&)> handler,
                          WorkspaceSubscription& subscription, uint32_t mask = PULSE_WORKSPACE_ALL) const {
        if (!SupportsEvents()) return PULSE_ERROR_UNAVAILABLE;
        if (!handler) return PULSE_ERROR_ARGUMENT;
        auto slot = std::make_shared<WorkspaceSubscription::Slot>();
        slot->fn = std::move(handler);
        PulseWorkspaceSubscriptionId id = 0;
        const auto status = api_.workspace_subscribe(api_.context, mask, WorkspaceSubscription::Slot::Deliver,
                                                     slot.get(), &id);
        if (status != PULSE_OK) return status;
        if (!id) return PULSE_ERROR_STATE;
        subscription.Reset();
        subscription.id_ = id;
        subscription.context_ = api_.context;
        subscription.unsubscribe_ = api_.workspace_unsubscribe;
        subscription.slot_ = std::move(slot);
        return PULSE_OK;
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
