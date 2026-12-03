#include "actions_adapter.h"
#include "diagnostics_adapter.h"
#include <windows.h>
#include <cstring>
#include <string_view>
#include <utility>

namespace pulse::extensions::native {

struct ActionsAdapter::State : std::enable_shared_from_this<State> {
    CallerBinding caller;
    ActionsBackend backend;
    std::shared_ptr<DiagnosticsSink> diagnostics;
    DWORD thread = GetCurrentThreadId();
    bool closed = false;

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
        if (version != PULSE_ACTIONS_VERSION_1) return PULSE_ERROR_ABI;
        if (!out_table || out_size < sizeof(PulseActionsV1)) return PULSE_ERROR_ARGUMENT;
        const PulseActionsV1 table = Table();
        std::memcpy(out_table, &table, sizeof(table));
        return PULSE_OK;
    } catch (...) {
        return PULSE_ERROR_STATE;
    }
}

void ActionsAdapter::Close() noexcept {
    if (!state_ || GetCurrentThreadId() != state_->thread || state_->closed) return;
    state_->closed = true;
}

} // namespace pulse::extensions::native
