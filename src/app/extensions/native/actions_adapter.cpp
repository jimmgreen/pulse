#include "actions_adapter.h"
#include "crash_guard.h"
#include "diagnostics_adapter.h"
#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <cstddef>
#include <cstring>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace pulse::extensions::native {

bool AllowsActionView(const Manifest& manifest) noexcept {
    const auto& resources = manifest.resources;
    return std::find(resources.begin(), resources.end(), "context.read") != resources.end() &&
           std::find(resources.begin(), resources.end(), "files.readCurrentDirectory") != resources.end();
}

bool AllowsActionWorkspace(const Manifest& manifest) noexcept {
    const auto& resources = manifest.resources;
    return std::find(resources.begin(), resources.end(), "context.read") != resources.end() &&
           std::find(resources.begin(), resources.end(), "files.readDirectory") != resources.end();
}

bool AllowsWorkspaceEvents(const Manifest& manifest) noexcept {
    return AllowsActionWorkspace(manifest) &&
           std::find(manifest.resources.begin(), manifest.resources.end(), "context.events") != manifest.resources.end();
}

struct ActionsAdapter::State : std::enable_shared_from_this<State> {
    CallerBinding caller;
    ActionsBackend backend;
    std::shared_ptr<DiagnosticsSink> diagnostics;
    DWORD thread = GetCurrentThreadId();
    bool closed = false;
    bool reading = false;
    bool delivering = false;
    struct Subscription {
        uint32_t mask;
        PulseWorkspaceChangeFn callback;
        void* user;
        bool initial = true;
    };
    std::map<PulseWorkspaceSubscriptionId, Subscription> observers;
    std::function<void()> wake;
    uint64_t sequence = 0;
    uint64_t view_revision = 0, pane_revision = 0;
    uint32_t read_tab = 0, read_pane = 0;

    State(CallerBinding binding, ActionsBackend impl, std::shared_ptr<DiagnosticsSink> sink)
        : caller(std::move(binding)), backend(std::move(impl)), diagnostics(std::move(sink)) {}

    bool Valid() const noexcept {
        if (closed || GetCurrentThreadId() != thread || !backend.live) return false;
        try {
            return backend.live(caller);
        } catch (...) {
            return false;
        }
    }

    PulseStatus Fail(PulseStatus status, std::string_view op, std::string_view field,
                     std::string_view msg) const {
        if (diagnostics) diagnostics->Record(status, PULSE_ACTIONS_INTERFACE, op, "", field, msg);
        return status;
    }

    template <class F>
    static PulseStatus Guard(void* context, std::string_view op, F action) noexcept {
        if (!context) return PULSE_ERROR_ARGUMENT;
        try {
            auto self = static_cast<State*>(context)->shared_from_this();
            if (GetCurrentThreadId() != self->thread) {
                return self->Fail(PULSE_ERROR_STATE, op, "thread",
                                  "pulse.actions must be called on the owner UI thread");
            }
            if (!self->Valid()) {
                return self->Fail(PULSE_ERROR_STATE, op, "",
                                  "owner window or plugin caller binding is no longer active");
            }
            return action(*self);
        } catch (...) {
            return PULSE_ERROR_STATE;
        }
    }

    using SimpleActionFn = std::function<PulseStatus(const CallerBinding&)> ActionsBackend::*;

    static PulseStatus DispatchSimple(void* context, std::string_view op, SimpleActionFn member) noexcept {
        return Guard(context, op, [&](State& self) -> PulseStatus {
            const auto& fn = self.backend.*member;
            if (!fn) {
                return self.Fail(PULSE_ERROR_UNAVAILABLE, op, "", "action backend is unavailable");
            }
            const PulseStatus status = fn(self.caller);
            if (status != PULSE_OK) {
                return self.Fail(status, op, "", "host rejected workspace action");
            }
            self.view_revision = 0;
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL NavBack(void* context) noexcept {
        return DispatchSimple(context, "nav_back", &ActionsBackend::nav_back);
    }

    static PulseStatus PULSE_CALL NavForward(void* context) noexcept {
        return DispatchSimple(context, "nav_forward", &ActionsBackend::nav_forward);
    }

    static PulseStatus PULSE_CALL NavUp(void* context) noexcept {
        return DispatchSimple(context, "nav_up", &ActionsBackend::nav_up);
    }

    static PulseStatus PULSE_CALL NavRefresh(void* context) noexcept {
        return DispatchSimple(context, "nav_refresh", &ActionsBackend::nav_refresh);
    }

    static PulseStatus PULSE_CALL TabNew(void* context) noexcept {
        return DispatchSimple(context, "tab_new", &ActionsBackend::tab_new);
    }

    static PulseStatus PULSE_CALL TabCloseActive(void* context) noexcept {
        return DispatchSimple(context, "tab_close_active", &ActionsBackend::tab_close_active);
    }

    static PulseStatus PULSE_CALL TabDuplicate(void* context) noexcept {
        return DispatchSimple(context, "tab_duplicate", &ActionsBackend::tab_duplicate);
    }

    static PulseStatus PULSE_CALL TabActivate(void* context, uint32_t index) noexcept {
        return Guard(context, "tab_activate", [&](State& self) -> PulseStatus {
            if (!self.backend.tab_activate) {
                return self.Fail(PULSE_ERROR_UNAVAILABLE, "tab_activate", "", "tab_activate backend is unavailable");
            }
            const PulseStatus status = self.backend.tab_activate(self.caller, index);
            if (status != PULSE_OK) {
                return self.Fail(status, "tab_activate", "index", "tab index out of range or unavailable");
            }
            self.view_revision = 0;
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL TabSetPinned(void* context, uint32_t index, uint32_t pinned) noexcept {
        return Guard(context, "tab_set_pinned", [&](State& self) -> PulseStatus {
            if (pinned > 1u) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "tab_set_pinned", "pinned",
                                 "pinned must be 0 or 1");
            }
            if (!self.backend.tab_set_pinned) {
                return self.Fail(PULSE_ERROR_UNAVAILABLE, "tab_set_pinned", "",
                                 "tab_set_pinned backend is unavailable");
            }
            const PulseStatus status = self.backend.tab_set_pinned(self.caller, index, pinned != 0u);
            if (status != PULSE_OK) {
                return self.Fail(status, "tab_set_pinned", "index", "failed to update tab pin state");
            }
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL TabSetColor(void* context, uint32_t index, uint32_t color) noexcept {
        return Guard(context, "tab_set_color", [&](State& self) -> PulseStatus {
            if (color > PULSE_ACTION_TAB_COLOR_PINK) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "tab_set_color", "color",
                                 "color must be PULSE_ACTION_TAB_COLOR_NONE..PULSE_ACTION_TAB_COLOR_PINK");
            }
            if (!self.backend.tab_set_color) {
                return self.Fail(PULSE_ERROR_UNAVAILABLE, "tab_set_color", "",
                                 "tab_set_color backend is unavailable");
            }
            const PulseStatus status = self.backend.tab_set_color(self.caller, index, color);
            if (status != PULSE_OK) {
                return self.Fail(status, "tab_set_color", "index", "failed to update tab color");
            }
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL TabQueryState(void* context, PulseTabState* out) noexcept {
        return Guard(context, "tab_query_state", [&](State& self) -> PulseStatus {
            if (!out || out->size < sizeof(PulseTabState)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "tab_query_state", "size",
                                 "out must be non-null with size >= sizeof(PulseTabState)");
            }
            if (!self.backend.tab_query_state) {
                return self.Fail(PULSE_ERROR_UNAVAILABLE, "tab_query_state", "",
                                 "tab_query_state backend is unavailable");
            }
            PulseTabState snapshot{};
            snapshot.size = sizeof(PulseTabState);
            const PulseStatus status = self.backend.tab_query_state(self.caller, snapshot);
            if (status != PULSE_OK) {
                return self.Fail(status, "tab_query_state", "", "failed to query tab state");
            }
            snapshot.size = sizeof(PulseTabState);
            snapshot.active_pinned = snapshot.active_pinned ? 1u : 0u;
            if (snapshot.active_color > PULSE_ACTION_TAB_COLOR_PINK) {
                snapshot.active_color = PULSE_ACTION_TAB_COLOR_NONE;
            }
            snapshot.reserved = 0u;
            std::memcpy(out, &snapshot, sizeof(PulseTabState));
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL SetLayout(void* context, uint32_t layout_preset) noexcept {
        return Guard(context, "set_layout", [&](State& self) -> PulseStatus {
            if (layout_preset > PULSE_ACTION_LAYOUT_FOUR_GRID) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "set_layout", "layout_preset",
                                 "layout_preset must be PULSE_ACTION_LAYOUT_SINGLE..PULSE_ACTION_LAYOUT_FOUR_GRID");
            }
            if (!self.backend.set_layout) {
                return self.Fail(PULSE_ERROR_UNAVAILABLE, "set_layout", "",
                                 "set_layout backend is unavailable");
            }
            const PulseStatus status = self.backend.set_layout(self.caller, layout_preset);
            if (status != PULSE_OK) {
                return self.Fail(status, "set_layout", "layout_preset", "host rejected layout preset");
            }
            self.view_revision = 0;
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL PaneFocus(void* context, uint32_t pane_index) noexcept {
        return Guard(context, "pane_focus", [&](State& self) -> PulseStatus {
            if (!self.backend.pane_focus) {
                return self.Fail(PULSE_ERROR_UNAVAILABLE, "pane_focus", "",
                                 "pane_focus backend is unavailable");
            }
            const PulseStatus status = self.backend.pane_focus(self.caller, pane_index);
            if (status == PULSE_OK) self.view_revision = 0;
            if (status != PULSE_OK) {
                return self.Fail(status, "pane_focus", "pane_index", "pane index out of range");
            }
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL PaneQueryState(void* context, PulsePaneState* out) noexcept {
        return Guard(context, "pane_query_state", [&](State& self) -> PulseStatus {
            if (!out || out->size < sizeof(PulsePaneState)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "pane_query_state", "size",
                                 "out must be non-null with size >= sizeof(PulsePaneState)");
            }
            if (!self.backend.pane_query_state) {
                return self.Fail(PULSE_ERROR_UNAVAILABLE, "pane_query_state", "",
                                 "pane_query_state backend is unavailable");
            }
            PulsePaneState snapshot{};
            snapshot.size = sizeof(PulsePaneState);
            const PulseStatus status = self.backend.pane_query_state(self.caller, snapshot);
            if (status != PULSE_OK) {
                return self.Fail(status, "pane_query_state", "", "failed to query pane state");
            }
            snapshot.size = sizeof(PulsePaneState);
            if (snapshot.layout_preset > PULSE_ACTION_LAYOUT_CUSTOM) {
                snapshot.layout_preset = PULSE_ACTION_LAYOUT_CUSTOM;
            }
            std::memcpy(out, &snapshot, sizeof(PulsePaneState));
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL ViewSetMode(void* context, uint32_t mode) noexcept {
        return Guard(context, "view_set_mode", [&](State& self) -> PulseStatus {
            if (mode > PULSE_ACTION_VIEW_CONTENT) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "view_set_mode", "mode",
                                 "mode must be PULSE_ACTION_VIEW_EXTRA_LARGE_ICONS..PULSE_ACTION_VIEW_CONTENT");
            }
            if (!self.backend.view_set_mode) {
                return self.Fail(PULSE_ERROR_UNAVAILABLE, "view_set_mode", "",
                                 "view_set_mode backend is unavailable");
            }
            const PulseStatus status = self.backend.view_set_mode(self.caller, mode);
            if (status != PULSE_OK) {
                return self.Fail(status, "view_set_mode", "mode",
                                 "view_set_mode requires a loaded ordinary directory");
            }
            self.view_revision = 0;
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL ViewSetSort(void* context, uint32_t column, uint32_t descending) noexcept {
        return Guard(context, "view_set_sort", [&](State& self) -> PulseStatus {
            if (column > PULSE_ACTION_SORT_ACCESSED) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "view_set_sort", "column",
                                 "column must be PULSE_ACTION_SORT_NAME..PULSE_ACTION_SORT_ACCESSED");
            }
            if (descending > 1u) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "view_set_sort", "descending",
                                 "descending must be 0 or 1");
            }
            if (!self.backend.view_set_sort) {
                return self.Fail(PULSE_ERROR_UNAVAILABLE, "view_set_sort", "",
                                 "view_set_sort backend is unavailable");
            }
            const PulseStatus status = self.backend.view_set_sort(self.caller, column, descending != 0u);
            if (status != PULSE_OK) {
                return self.Fail(status, "view_set_sort", "column",
                                 "view_set_sort requires a loaded ordinary directory");
            }
            self.view_revision = 0;
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL SelectionSelectAll(void* context) noexcept {
        return DispatchSimple(context, "selection_select_all", &ActionsBackend::selection_select_all);
    }

    static PulseStatus PULSE_CALL SelectionInvert(void* context) noexcept {
        return DispatchSimple(context, "selection_invert", &ActionsBackend::selection_invert);
    }

    static PulseStatus PULSE_CALL SelectionClear(void* context) noexcept {
        return DispatchSimple(context, "selection_clear", &ActionsBackend::selection_clear);
    }

    PulseStatus CheckView(std::string_view op, uint64_t revision) const {
        if (reading) return Fail(PULSE_ERROR_STATE, op, "", "recursive view operation");
        if (!backend.can_read_view) return Fail(PULSE_ERROR_UNAVAILABLE, op, "", "view unavailable");
        if (!backend.can_read_view(caller))
            return Fail(PULSE_ERROR_PERMISSION, op, "resources", "requires context.read and files.readCurrentDirectory");
        if (revision && revision != view_revision)
            return Fail(PULSE_ERROR_STATE, op, "revision", "read the current view again");
        return PULSE_OK;
    }

    static PulseStatus PULSE_CALL ViewRead(void* context, uint64_t revision, uint32_t offset,
                                          uint32_t limit, PulseActionViewFn callback, void* user) noexcept {
        return ReadPage(context, false, 0, 0, revision, offset, limit, callback, user);
    }

    static PulseStatus PULSE_CALL PaneRead(void* context, uint32_t tab, uint32_t pane, uint64_t revision,
                                          uint32_t offset, uint32_t limit, PulseActionViewFn callback, void* user) noexcept {
        return ReadPage(context, true, tab, pane, revision, offset, limit, callback, user);
    }

    PulseStatus CheckWorkspace(std::string_view op) const {
        if (reading) return PULSE_ERROR_STATE;
        if (!backend.can_read_workspace) return PULSE_ERROR_UNAVAILABLE;
        return backend.can_read_workspace(caller) ? PULSE_OK :
            Fail(PULSE_ERROR_PERMISSION, op, "resources", "requires context.read and files.readDirectory");
    }

    template<class Callback, class T>
    PulseStatus Deliver(Callback callback, void* user, const T& result) {
        reading = true;
        const crash_guard::CallScope scope(caller.Package().id.c_str());
        try { callback(user, &result); }
        catch (...) { reading = false; return PULSE_ERROR_STATE; }
        reading = false;
        return PULSE_OK;
    }

    void ClearObservers() noexcept {
        observers.clear();
        try { if (backend.clear_workspace_changes) backend.clear_workspace_changes(); }
        catch (...) {}
    }

    static PulseStatus PULSE_CALL Subscribe(void* context, uint32_t mask, PulseWorkspaceChangeFn callback,
                                           void* user, PulseWorkspaceSubscriptionId* out) noexcept {
        if (out) *out = 0;
        return Guard(context, "workspace_subscribe", [&](State& self) -> PulseStatus {
            if (!callback || !out || !mask || (mask & ~static_cast<uint32_t>(PULSE_WORKSPACE_ALL)))
                return PULSE_ERROR_ARGUMENT;
            if (!self.backend.can_watch_workspace || !self.backend.workspace_changes) return PULSE_ERROR_UNAVAILABLE;
            if (!self.backend.can_watch_workspace(self.caller))
                return self.Fail(PULSE_ERROR_PERMISSION, "workspace_subscribe", "resources",
                                 "requires context.read, context.events and files.readDirectory");
            if (self.observers.size() >= PULSE_WORKSPACE_SUBSCRIPTION_LIMIT) return PULSE_ERROR_UNAVAILABLE;
            static std::atomic<uint64_t> next{1};
            const auto id = next.fetch_add(1, std::memory_order_relaxed);
            self.observers.emplace(id, Subscription{mask, callback, user});
            *out = id;
            try { if (self.wake) self.wake(); }
            catch (...) {
                self.observers.erase(id);
                *out = 0;
                return PULSE_ERROR_STATE;
            }
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL Unsubscribe(void* context, PulseWorkspaceSubscriptionId id) noexcept {
        if (!context || !id) return PULSE_ERROR_ARGUMENT;
        auto* self = static_cast<State*>(context);
        if (GetCurrentThreadId() != self->thread || self->closed) return PULSE_ERROR_STATE;
        if (!self->observers.erase(id)) return PULSE_ERROR_STATE;
        if (self->observers.empty() && !self->delivering) self->ClearObservers();
        return PULSE_OK;
    }

    void Poll() {
        if (GetCurrentThreadId() != thread || observers.empty() || reading || delivering) return;
        if (!Valid() || !backend.can_watch_workspace(caller)) {
            ClearObservers();
            return;
        }
        PulseActionWorkspaceEvent event{};
        if (backend.workspace_changes(caller, event) != PULSE_OK) return;
        std::array<PulseWorkspaceSubscriptionId, PULSE_WORKSPACE_SUBSCRIPTION_LIMIT> pending{};
        size_t count = 0;
        for (const auto& [id, observer] : observers) {
            if (observer.initial || (observer.mask & event.changes)) pending[count++] = id;
        }
        if (!count) return;
        event.size = sizeof(event);
        event.sequence = ++sequence;
        delivering = true;
        for (size_t i = 0; i < count && Valid(); ++i) {
            auto found = observers.find(pending[i]);
            if (found == observers.end()) continue;
            // A handler may unsubscribe itself or a later handler, register
            // again, read the current view, or stop the whole attachment.
            const auto observer = found->second;
            found->second.initial = false;
            auto current = event;
            if (observer.initial) {
                current.changes = PULSE_WORKSPACE_INITIAL;
                current.changed_tab = UINT32_MAX;
            } else {
                current.changes &= observer.mask;
            }
            const crash_guard::CallScope scope(caller.Package().id.c_str());
            try { observer.callback(observer.user, &current); }
            catch (...) { observers.erase(pending[i]); }
        }
        delivering = false;
        if (observers.empty() && !closed) ClearObservers();
    }

    static PulseStatus PULSE_CALL WorkspaceRead(void* context, uint32_t tab, PulseActionWorkspaceFn callback,
                                               void* user) noexcept {
        return Guard(context, "workspace_read", [&](State& self) -> PulseStatus {
            if (!callback) return PULSE_ERROR_ARGUMENT;
            const auto status = self.CheckWorkspace("workspace_read");
            if (status != PULSE_OK) return status;
            if (!self.backend.workspace_read) return PULSE_ERROR_UNAVAILABLE;
            ActionWorkspaceResult result;
            const auto read = self.backend.workspace_read(self.caller, tab, result);
            if (read != PULSE_OK) return read;
            if (!self.Valid() || result.directories.size() != result.panes.size()) return PULSE_ERROR_STATE;
            for (size_t i = 0; i < result.panes.size(); ++i) {
                const auto& path = result.directories[i];
                result.panes[i].size = sizeof(PulseActionPane);
                result.panes[i].directory = {path.data(), static_cast<uint32_t>(path.size())};
            }
            result.info.size = sizeof(result.info);
            result.info.tab = tab;
            result.info.count = static_cast<uint32_t>(result.panes.size());
            result.info.panes = result.panes.data();
            return self.Deliver(callback, user, result.info);
        });
    }

    static PulseStatus ReadPage(void* context, bool cross, uint32_t tab, uint32_t pane, uint64_t revision,
                                uint32_t offset, uint32_t limit, PulseActionViewFn callback, void* user) noexcept {
        const char* op = cross ? "pane_read" : "view_read";
        return Guard(context, op, [&](State& self) -> PulseStatus {
            if (!callback || (!revision && offset) || !limit || limit > PULSE_ACTION_PAGE_LIMIT)
                return self.Fail(PULSE_ERROR_ARGUMENT, op, "page", "invalid callback, offset or limit");
            const auto status = cross ? self.CheckWorkspace(op) : self.CheckView(op, revision);
            if (status != PULSE_OK) return status;
            auto& token = cross ? self.pane_revision : self.view_revision;
            if (cross && revision && (revision != token || self.read_tab != tab || self.read_pane != pane))
                return PULSE_ERROR_STATE;
            if (cross ? !self.backend.pane_read : !self.backend.view_read) return PULSE_ERROR_UNAVAILABLE;
            ActionViewResult result;
            const auto read = cross ? self.backend.pane_read(self.caller, tab, pane, !revision, offset, limit, result)
                                    : self.backend.view_read(self.caller, !revision, offset, limit, result);
            if (read != PULSE_OK) return self.Fail(read, op, "page", "cannot read this view or page");
            if (!self.Valid() || result.items.size() != result.names.size() || result.items.size() > limit)
                return PULSE_ERROR_STATE;
            if (!revision) {
                // Never reuse a focused revision in another session or a read-only pane.
                static std::atomic<uint64_t> next{1};
                token = next.fetch_add(1, std::memory_order_relaxed);
                if (cross) { self.read_tab = tab; self.read_pane = pane; }
            }
            const auto view = [](const std::string& s) {
                return PulseStringView{s.data(), static_cast<uint32_t>(s.size())};
            };
            auto& page = result.page;
            page.size = sizeof(page);
            page.offset = offset;
            page.revision = token;
            page.directory = view(result.directory);
            page.filter = view(result.filter);
            page.count = static_cast<uint32_t>(result.items.size());
            for (size_t i = 0; i < result.items.size(); ++i) {
                result.items[i].size = sizeof(PulseActionViewItem);
                result.items[i].name = view(result.names[i]);
            }
            page.items = result.items.data();
            const auto delivered = self.Deliver(callback, user, page);
            if (delivered != PULSE_OK) token = 0;
            return delivered;
        });
    }

    static PulseStatus PULSE_CALL ViewSetFilter(void* context, uint64_t revision, PulseStringView expression) noexcept {
        return ChangeRule(context, revision, false, 0, expression);
    }

    static PulseStatus PULSE_CALL ViewSetGroup(void* context, uint64_t revision, uint32_t group,
                                              PulseStringView column) noexcept {
        return ChangeRule(context, revision, true, group, column);
    }

    static PulseStatus ChangeRule(void* context, uint64_t revision, bool grouping, uint32_t group,
                                  PulseStringView text) noexcept {
        const auto op = grouping ? "view_set_group" : "view_set_filter";
        return Guard(context, op, [&](State& self) -> PulseStatus {
            if (!revision || group > PULSE_ACTION_GROUP_COLUMN || (text.length && !text.data) ||
                (grouping && ((group == PULSE_ACTION_GROUP_COLUMN) != (text.length != 0))) ||
                text.length > (grouping ? 64u : 2044u)) return PULSE_ERROR_ARGUMENT;
            const auto status = self.CheckView(op, revision);
            if (status != PULSE_OK) return status;
            std::wstring value;
            if (text.length) {
                wchar_t buffer[511];
                const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data,
                    static_cast<int>(text.length), buffer, static_cast<int>(std::size(buffer)));
                if (!count || std::any_of(buffer, buffer + count, [](wchar_t c) { return c < 32; }))
                    return PULSE_ERROR_ARGUMENT;
                value.assign(buffer, static_cast<size_t>(count));
            }
            if (grouping ? !self.backend.view_set_group : !self.backend.view_set_filter) return PULSE_ERROR_UNAVAILABLE;
            const auto changed = grouping ? self.backend.view_set_group(self.caller, group, value)
                                          : self.backend.view_set_filter(self.caller, value);
            if (changed == PULSE_OK) self.view_revision = 0;
            return changed;
        });
    }

    static PulseStatus PULSE_CALL ViewReveal(void* context, uint64_t revision, uint32_t row) noexcept {
        return Guard(context, "view_reveal", [&](State& self) -> PulseStatus {
            if (!revision) return PULSE_ERROR_ARGUMENT;
            const auto status = self.CheckView("view_reveal", revision);
            if (status != PULSE_OK) return status;
            if (!self.backend.view_reveal) return PULSE_ERROR_UNAVAILABLE;
            const auto result = self.backend.view_reveal(self.caller, row);
            return result == PULSE_OK ? result : self.Fail(result, "view_reveal", "row", "row is unavailable");
        });
    }

    static PulseStatus PULSE_CALL SelectionApply(void* context, uint64_t revision, uint32_t mode,
                                                const uint32_t* rows, uint32_t count) noexcept {
        return Guard(context, "selection_apply", [&](State& self) -> PulseStatus {
            if (!revision || mode > PULSE_ACTION_SELECT_TOGGLE || count > PULSE_ACTION_SELECTION_LIMIT ||
                (count && !rows) || (!count && mode != PULSE_ACTION_SELECT_REPLACE))
                return self.Fail(PULSE_ERROR_ARGUMENT, "selection_apply", "rows", "invalid selection request");
            const auto status = self.CheckView("selection_apply", revision);
            if (status != PULSE_OK) return status;
            if (!self.backend.selection_apply) return PULSE_ERROR_UNAVAILABLE;
            const std::span<const uint32_t> batch(rows, count);
            std::unordered_set<uint32_t> seen;
            for (const auto row : batch) {
                if (!seen.insert(row).second)
                    return self.Fail(PULSE_ERROR_ARGUMENT, "selection_apply", "rows", "duplicate row");
            }
            const auto result = self.backend.selection_apply(self.caller, mode, batch);
            if (result != PULSE_OK)
                return self.Fail(result, "selection_apply", "rows", "invalid row or changed view");
            self.view_revision = 0;
            return PULSE_OK;
        });
    }
};

ActionsAdapter::ActionsAdapter(CallerBinding caller, ActionsBackend backend,
                               std::shared_ptr<DiagnosticsSink> diagnostics)
    : state_(std::make_shared<State>(std::move(caller), std::move(backend), std::move(diagnostics))) {}

ActionsAdapter::~ActionsAdapter() { Close(); }

void ActionsAdapter::SetDiagnostics(std::shared_ptr<DiagnosticsSink> sink) {
    if (state_) state_->diagnostics = std::move(sink);
}

PulseActionsV1 ActionsAdapter::Table() const noexcept {
    return PulseActionsV1{
        sizeof(PulseActionsV1),
        PULSE_ACTIONS_VERSION_1,
        state_.get(),
        State::NavBack,
        State::NavForward,
        State::NavUp,
        State::NavRefresh,
        State::TabNew,
        State::TabCloseActive,
        State::TabDuplicate,
        State::TabActivate,
        State::TabSetPinned,
        State::TabSetColor,
        State::TabQueryState,
        State::SetLayout,
        State::PaneFocus,
        State::PaneQueryState,
        State::ViewSetMode,
        State::ViewSetSort,
        State::SelectionSelectAll,
        State::SelectionInvert,
        State::SelectionClear,
    };
}

PulseStatus ActionsAdapter::Query(uint32_t version, void* out_table, uint32_t out_size) const noexcept {
    try {
        if (!state_ || !state_->Valid()) return PULSE_ERROR_STATE;
        if (version == PULSE_ACTIONS_VERSION_4) {
            if (!out_table || out_size < sizeof(PulseActionsV4)) return PULSE_ERROR_ARGUMENT;
            static_assert(offsetof(PulseActionsV4, workspace_subscribe) == sizeof(PulseActionsV3));
            PulseActionsV4 table{};
            const auto status = Query(PULSE_ACTIONS_VERSION_3, &table, sizeof(table));
            if (status != PULSE_OK) return status;
            table.size = sizeof(table);
            table.version = version;
            table.workspace_subscribe = State::Subscribe;
            table.workspace_unsubscribe = State::Unsubscribe;
            std::memcpy(out_table, &table, sizeof(table));
            return PULSE_OK;
        }
        if (version == PULSE_ACTIONS_VERSION_3) {
            if (!out_table || out_size < sizeof(PulseActionsV3)) return PULSE_ERROR_ARGUMENT;
            static_assert(offsetof(PulseActionsV3, workspace_read) == sizeof(PulseActionsV2));
            PulseActionsV3 table{};
            const auto status = Query(PULSE_ACTIONS_VERSION_2, &table, sizeof(table));
            if (status != PULSE_OK) return status;
            table.size = sizeof(table);
            table.version = version;
            table.workspace_read = State::WorkspaceRead;
            table.pane_read = State::PaneRead;
            table.view_set_filter = State::ViewSetFilter;
            table.view_set_group = State::ViewSetGroup;
            std::memcpy(out_table, &table, sizeof(table));
            return PULSE_OK;
        }
        if (version == PULSE_ACTIONS_VERSION_2) {
            if (!out_table || out_size < sizeof(PulseActionsV2)) return PULSE_ERROR_ARGUMENT;
            static_assert(offsetof(PulseActionsV2, view_read) == sizeof(PulseActionsV1));
            const auto prefix = Table();
            PulseActionsV2 table{};
            std::memcpy(&table, &prefix, sizeof(prefix));
            table.size = sizeof(table);
            table.version = version;
            table.view_read = State::ViewRead;
            table.view_reveal = State::ViewReveal;
            table.selection_apply = State::SelectionApply;
            std::memcpy(out_table, &table, sizeof(table));
            return PULSE_OK;
        }
        if (version != PULSE_ACTIONS_VERSION_1) return PULSE_ERROR_ABI;
        if (!out_table || out_size < sizeof(PulseActionsV1)) return PULSE_ERROR_ARGUMENT;
        const PulseActionsV1 table = Table();
        std::memcpy(out_table, &table, sizeof(table));
        return PULSE_OK;
    } catch (...) {
        return PULSE_ERROR_STATE;
    }
}

void ActionsAdapter::SetWake(std::function<void()> wake) {
    state_->wake = std::move(wake);
}

bool ActionsAdapter::HasSubscriptions() const noexcept {
    return state_ && !state_->closed && !state_->observers.empty();
}

void ActionsAdapter::Poll() noexcept {
    const auto self = state_;
    try { self->Poll(); }
    catch (...) { self->delivering = false; self->ClearObservers(); }
}

bool ActionsAdapter::CallbackActive() const noexcept {
    return state_ && (state_->reading || state_->delivering);
}

void ActionsAdapter::Close() noexcept {
    if (!state_ || GetCurrentThreadId() != state_->thread || state_->closed) return;
    state_->closed = true;
    state_->ClearObservers();
}

} // namespace pulse::extensions::native
