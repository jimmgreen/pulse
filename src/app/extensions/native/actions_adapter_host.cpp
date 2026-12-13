#include "actions_adapter_host.h"
#include "actions_workspace.h"
#include "actions_workspace_events.h"
#include "../../actions/action_state.h"
#include "../../app_commands.h"
#include "../../app_input.h"
#include "../../app_navigation.h"
#include "../../app_runtime.h"
#include "../../app_state.h"
#include "../../context_menu.h"
#include "../../tab_controller.h"
#include "../vfs_path.h"
#include "../../../fs/device_path.h"
#include "../../../fs/fs_enum.h"
#include <vector>

namespace pulse::extensions::native {
namespace {

AppState* ResolveLiveOwner(HWND window, const CallerBinding& caller) noexcept {
    if (!IsWindow(window) || caller.Owner().key != reinterpret_cast<uintptr_t>(window) ||
        !ValidateCallerBinding(caller)) {
        return nullptr;
    }
    return GetAppState(window);
}

PulseStatus ValidateLoadedOrdinaryTab(AppState& s, app::Tab*& out_tab) noexcept {
    out_tab = ActiveTab(s);
    return ValidateActionDirectory(out_tab);
}

uint32_t TabColorEnumFromRgb(uint32_t rgb) noexcept {
    if (rgb == 0) return PULSE_ACTION_TAB_COLOR_NONE;
    const uint32_t* palette = app::TabController::Palette();
    for (size_t i = 0; i < app::TabController::PaletteSize(); ++i) {
        if (palette[i] == rgb) return static_cast<uint32_t>(i + 1u);
    }
    return PULSE_ACTION_TAB_COLOR_NONE;
}

uint32_t LayoutPresetToAbi(app::LayoutPreset preset) noexcept {
    switch (preset) {
    case app::LayoutPreset::Single: return PULSE_ACTION_LAYOUT_SINGLE;
    case app::LayoutPreset::TwoVertical: return PULSE_ACTION_LAYOUT_TWO_VERTICAL;
    case app::LayoutPreset::TwoHorizontal: return PULSE_ACTION_LAYOUT_TWO_HORIZONTAL;
    case app::LayoutPreset::Three: return PULSE_ACTION_LAYOUT_THREE;
    case app::LayoutPreset::FourGrid: return PULSE_ACTION_LAYOUT_FOUR_GRID;
    case app::LayoutPreset::Custom:
    default: return PULSE_ACTION_LAYOUT_CUSTOM;
    }
}

bool LayoutPresetFromAbi(uint32_t preset, app::LayoutPreset& out) noexcept {
    switch (preset) {
    case PULSE_ACTION_LAYOUT_SINGLE: out = app::LayoutPreset::Single; return true;
    case PULSE_ACTION_LAYOUT_TWO_VERTICAL: out = app::LayoutPreset::TwoVertical; return true;
    case PULSE_ACTION_LAYOUT_TWO_HORIZONTAL: out = app::LayoutPreset::TwoHorizontal; return true;
    case PULSE_ACTION_LAYOUT_THREE: out = app::LayoutPreset::Three; return true;
    case PULSE_ACTION_LAYOUT_FOUR_GRID: out = app::LayoutPreset::FourGrid; return true;
    default: return false;
    }
}

bool ViewModeFromAbi(uint32_t mode, ui::ViewMode& out) noexcept {
    switch (mode) {
    case PULSE_ACTION_VIEW_EXTRA_LARGE_ICONS: out = ui::ViewMode::ExtraLargeIcons; return true;
    case PULSE_ACTION_VIEW_LARGE_ICONS: out = ui::ViewMode::LargeIcons; return true;
    case PULSE_ACTION_VIEW_MEDIUM_ICONS: out = ui::ViewMode::MediumIcons; return true;
    case PULSE_ACTION_VIEW_SMALL_ICONS: out = ui::ViewMode::SmallIcons; return true;
    case PULSE_ACTION_VIEW_LIST: out = ui::ViewMode::List; return true;
    case PULSE_ACTION_VIEW_DETAILS: out = ui::ViewMode::Details; return true;
    case PULSE_ACTION_VIEW_TILES: out = ui::ViewMode::Tiles; return true;
    case PULSE_ACTION_VIEW_CONTENT: out = ui::ViewMode::Content; return true;
    default: return false;
    }
}

bool SortColumnFromAbi(uint32_t column, ui::SortColumn& out) noexcept {
    switch (column) {
    case PULSE_ACTION_SORT_NAME: out = ui::SortColumn::Name; return true;
    case PULSE_ACTION_SORT_MODIFIED: out = ui::SortColumn::Mtime; return true;
    case PULSE_ACTION_SORT_TYPE: out = ui::SortColumn::Type; return true;
    case PULSE_ACTION_SORT_SIZE: out = ui::SortColumn::Size; return true;
    case PULSE_ACTION_SORT_CREATED: out = ui::SortColumn::Created; return true;
    case PULSE_ACTION_SORT_ACCESSED: out = ui::SortColumn::Accessed; return true;
    default: return false;
    }
}

} // namespace

ActionsBackend MakeActionsBackend(HWND owner) {
    ActionsBackend backend;
    backend.live = [owner](const CallerBinding& caller) {
        return ResolveLiveOwner(owner, caller) != nullptr;
    };
    backend.nav_back = [owner](const CallerBinding& caller) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        const app::Tab* tab = ActiveTab(*app);
        if (!tab || !tab->CanGoBack()) return PULSE_ERROR_STATE;
        GoBack(*app);
        return PULSE_OK;
    };
    backend.nav_forward = [owner](const CallerBinding& caller) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        const app::Tab* tab = ActiveTab(*app);
        if (!tab || !tab->CanGoForward()) return PULSE_ERROR_STATE;
        GoForward(*app);
        return PULSE_OK;
    };
    backend.nav_up = [owner](const CallerBinding& caller) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        const app::Tab* tab = ActiveTab(*app);
        if (!tab) return PULSE_ERROR_STATE;
        if (IsSettingsTab(tab)) return PULSE_ERROR_UNAVAILABLE;
        if (tab->current_path.empty()) return PULSE_ERROR_STATE;
        if (vfs::IsVfsPath(tab->current_path)) {
            if (!vfs::ParentVfsPath(tab->current_path) && !tab->CanGoBack()) return PULSE_ERROR_STATE;
        } else if (fs::IsVirtualPath(tab->current_path) && !IsRecycleTab(tab) &&
                   !fs::IsDevicePath(tab->current_path) && !tab->CanGoBack()) {
            return PULSE_ERROR_STATE;
        }
        GoUp(*app);
        return PULSE_OK;
    };
    backend.nav_refresh = [owner](const CallerBinding& caller) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        const app::Tab* tab = ActiveTab(*app);
        if (!tab) return PULSE_ERROR_STATE;
        if (IsSettingsTab(tab)) return PULSE_ERROR_UNAVAILABLE;
        RefreshActiveTab(*app, RefreshReason::Explicit);
        InvalidateRect(owner, nullptr, FALSE);
        return PULSE_OK;
    };
    backend.tab_new = [owner](const CallerBinding& caller) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        OpenNewTab(*app);
        InvalidateRect(owner, nullptr, FALSE);
        return PULSE_OK;
    };
    backend.tab_close_active = [owner](const CallerBinding& caller) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        const auto& items = app->window_tabs.items;
        const size_t active = app->window_tabs.active;
        // Hard guard: never close the last tab or a pinned tab, and never close the host window.
        if (items.size() <= 1 || active >= items.size() || !items[active] || items[active]->pinned) {
            return PULSE_ERROR_STATE;
        }
        const size_t before = items.size();
        CloseActiveTab(*app);
        return app->window_tabs.items.size() < before ? PULSE_OK : PULSE_ERROR_STATE;
    };
    backend.tab_duplicate = [owner](const CallerBinding& caller) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app || !app->window_tabs.Active()) return PULSE_ERROR_STATE;
        const int active = static_cast<int>(app->window_tabs.active);
        if (!app->tabs.RunTabCommand(app->window_tabs, active, app::CmdTabDuplicate)) {
            return PULSE_ERROR_STATE;
        }
        InvalidateRect(owner, nullptr, FALSE);
        return PULSE_OK;
    };
    backend.tab_activate = [owner](const CallerBinding& caller, uint32_t index) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        if (index >= app->window_tabs.items.size()) return PULSE_ERROR_ARGUMENT;
        SwitchTab(*app, static_cast<size_t>(index));
        return PULSE_OK;
    };
    backend.tab_set_pinned = [owner](const CallerBinding& caller, uint32_t index, bool pinned) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        if (index >= app->window_tabs.items.size() || !app->window_tabs.items[index]) {
            return PULSE_ERROR_ARGUMENT;
        }
        if (app->window_tabs.items[index]->pinned == pinned) return PULSE_OK;
        if (!app->tabs.RunTabCommand(app->window_tabs, static_cast<int>(index), app::CmdTabPin)) {
            return PULSE_ERROR_STATE;
        }
        InvalidateRect(owner, nullptr, FALSE);
        return PULSE_OK;
    };
    backend.tab_set_color = [owner](const CallerBinding& caller, uint32_t index, uint32_t color) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        if (index >= app->window_tabs.items.size() || !app->window_tabs.items[index]) {
            return PULSE_ERROR_ARGUMENT;
        }
        const int cmd = color == PULSE_ACTION_TAB_COLOR_NONE
            ? static_cast<int>(app::CmdTabColorNone)
            : static_cast<int>(app::CmdTabColorBase) + static_cast<int>(color - 1u);
        if (!app->tabs.RunTabCommand(app->window_tabs, static_cast<int>(index), cmd)) {
            return PULSE_ERROR_STATE;
        }
        InvalidateRect(owner, nullptr, FALSE);
        return PULSE_OK;
    };
    backend.tab_query_state = [owner](const CallerBinding& caller, PulseTabState& out) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        out = {};
        out.size = sizeof(PulseTabState);
        out.count = static_cast<uint32_t>(app->window_tabs.items.size());
        if (const app::LayoutTab* active = app->window_tabs.Active()) {
            out.active_index = static_cast<uint32_t>(app->window_tabs.active);
            out.active_pinned = active->pinned ? 1u : 0u;
            out.active_color = TabColorEnumFromRgb(active->marker_rgb);
        }
        return PULSE_OK;
    };
    backend.set_layout = [owner](const CallerBinding& caller, uint32_t layout_preset) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        app::LayoutPreset preset = app::LayoutPreset::Single;
        if (!LayoutPresetFromAbi(layout_preset, preset)) return PULSE_ERROR_ARGUMENT;
        if (IsSettingsTab(ActiveTab(*app)) && preset != app::LayoutPreset::Single) {
            return PULSE_ERROR_UNAVAILABLE;
        }
        ApplyLayoutPreset(*app, preset);
        return PULSE_OK;
    };
    backend.pane_focus = [owner](const CallerBinding& caller, uint32_t pane_index) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        const auto panes = app::actions::PanesOnScreen(LiveLayout(*app));
        if (pane_index >= panes.size() || !panes[pane_index]) return PULSE_ERROR_ARGUMENT;
        FocusPane(*app, panes[pane_index]);
        return PULSE_OK;
    };
    backend.pane_query_state = [owner](const CallerBinding& caller, PulsePaneState& out) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        const app::LayoutTab& layout = LiveLayout(*app);
        const auto panes = app::actions::PanesOnScreen(layout);
        out = {};
        out.size = sizeof(PulsePaneState);
        out.layout_preset = LayoutPresetToAbi(layout.layout);
        out.count = static_cast<uint32_t>(panes.size());
        for (size_t i = 0; i < panes.size(); ++i) {
            if (panes[i] == app->pane) {
                out.focused_index = static_cast<uint32_t>(i);
                break;
            }
        }
        return PULSE_OK;
    };
    backend.view_set_mode = [owner](const CallerBinding& caller, uint32_t mode) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        ui::ViewMode view_mode = ui::ViewMode::Details;
        if (!ViewModeFromAbi(mode, view_mode)) return PULSE_ERROR_ARGUMENT;
        app::Tab* tab = nullptr;
        const PulseStatus valid = ValidateLoadedOrdinaryTab(*app, tab);
        if (valid != PULSE_OK) return valid;
        ChooseViewMode(*app, view_mode);
        return PULSE_OK;
    };
    backend.view_set_sort = [owner](const CallerBinding& caller, uint32_t column, bool descending) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        ui::SortColumn sort_column = ui::SortColumn::Name;
        if (!SortColumnFromAbi(column, sort_column)) return PULSE_ERROR_ARGUMENT;
        app::Tab* tab = nullptr;
        const PulseStatus valid = ValidateLoadedOrdinaryTab(*app, tab);
        if (valid != PULSE_OK) return valid;
        SetSort(*app, sort_column, descending ? ui::SortDirection::Desc : ui::SortDirection::Asc);
        return PULSE_OK;
    };
    backend.selection_select_all = [owner](const CallerBinding& caller) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        app::Tab* tab = nullptr;
        const PulseStatus valid = ValidateLoadedOrdinaryTab(*app, tab);
        if (valid != PULSE_OK) return valid;
        std::vector<int> matches;
        app::CollectFilterMatches(*tab, &app->places, matches);
        tab->SelectIndices(matches);
        if (tab->selected_index >= 0) EnsureRowVisible(*app, *tab, tab->selected_index);
        InvalidateRect(owner, nullptr, FALSE);
        return PULSE_OK;
    };
    backend.selection_invert = [owner](const CallerBinding& caller) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        app::Tab* tab = nullptr;
        const PulseStatus valid = ValidateLoadedOrdinaryTab(*app, tab);
        if (valid != PULSE_OK) return valid;
        std::vector<int> matches;
        app::CollectFilterMatches(*tab, &app->places, matches);
        tab->InvertIndices(matches);
        if (tab->selected_index >= 0) EnsureRowVisible(*app, *tab, tab->selected_index);
        InvalidateRect(owner, nullptr, FALSE);
        return PULSE_OK;
    };
    backend.selection_clear = [owner](const CallerBinding& caller) -> PulseStatus {
        AppState* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        app::Tab* tab = nullptr;
        const PulseStatus valid = ValidateLoadedOrdinaryTab(*app, tab);
        if (valid != PULSE_OK) return valid;
        tab->ClearSelection();
        InvalidateRect(owner, nullptr, FALSE);
        return PULSE_OK;
    };
    const auto tracker = std::make_shared<ActionWorkspaceTracker>();
    backend.can_watch_workspace = [](const CallerBinding& caller) {
        const auto* manifest = PackageManifest(caller.Package().slot);
        return manifest && AllowsWorkspaceEvents(*manifest);
    };
    backend.workspace_changes = [owner, tracker](const CallerBinding& caller, PulseActionWorkspaceEvent& out) {
        const auto* state = ResolveLiveOwner(owner, caller);
        if (!state) return PULSE_ERROR_STATE;
        tracker->Observe(state->window_tabs, state->pane, out);
        return PULSE_OK;
    };
    backend.clear_workspace_changes = [tracker] { *tracker = {}; };
    backend.can_read_workspace = [](const CallerBinding& caller) {
        const auto* manifest = PackageManifest(caller.Package().slot);
        return manifest && AllowsActionWorkspace(*manifest);
    };
    backend.workspace_read = [owner](const CallerBinding& caller, uint32_t index, ActionWorkspaceResult& result) -> PulseStatus {
        const auto* state = ResolveLiveOwner(owner, caller);
        if (!state) return PULSE_ERROR_STATE;
        const auto& tabs = state->window_tabs;
        if (index >= tabs.items.size() || !tabs.items[index]) return PULSE_ERROR_ARGUMENT;
        const auto& tab = *tabs.items[index];
        result.info.tab_count = static_cast<uint32_t>(tabs.items.size());
        result.info.active = index == tabs.active;
        result.info.pinned = tab.pinned;
        result.info.color = TabColorEnumFromRgb(tab.marker_rgb);
        result.info.layout = LayoutPresetToAbi(tab.layout);
        const auto panes = app::actions::PanesOnScreen(tab);
        return DescribeActionPanes(panes, index == tabs.active ? state->pane : tab.FocusedPane(), result);
    };
    auto secondary = std::make_shared<ActionsView>();
    backend.pane_read = [owner, secondary](const CallerBinding& caller, uint32_t index, uint32_t pane, bool begin,
                                           uint32_t offset, uint32_t limit, ActionViewResult& result) -> PulseStatus {
        const auto* state = ResolveLiveOwner(owner, caller);
        if (!state) return PULSE_ERROR_STATE;
        const auto& tabs = state->window_tabs.items;
        const auto invalid = begin ? PULSE_ERROR_ARGUMENT : PULSE_ERROR_STATE;
        if (index >= tabs.size() || !tabs[index]) return invalid;
        const auto panes = app::actions::PanesOnScreen(*tabs[index]);
        if (pane >= panes.size()) return invalid;
        return secondary->Read(panes[pane], &state->places, begin, offset, limit, result);
    };
    auto view = std::make_shared<ActionsView>();
    backend.view_set_filter = [owner, view](const CallerBinding& caller, const std::wstring& text) -> PulseStatus {
        auto* state = ResolveLiveOwner(owner, caller);
        if (!state || state->filterEditing) return PULSE_ERROR_STATE;
        ui::PaneViewModel model;
        const auto status = view->Validate(state->pane, &state->places, model);
        if (status != PULSE_OK) return status;
        auto& tab = state->pane->view;
        if (tab.filter_text == text) return PULSE_OK;
        CancelScrollAnimation(*state);
        ApplyActionFilter(tab, text);
        state->scrollTargetY = 0;
        InvalidateRect(owner, nullptr, FALSE);
        return PULSE_OK;
    };
    backend.view_set_group = [owner, view](const CallerBinding& caller, uint32_t group,
                                           const std::wstring& column) -> PulseStatus {
        auto* state = ResolveLiveOwner(owner, caller);
        if (!state || state->filterEditing) return PULSE_ERROR_STATE;
        ui::PaneViewModel model;
        const auto status = view->Validate(state->pane, &state->places, model);
        if (status != PULSE_OK) return status;
        if (model.compare_active) return PULSE_ERROR_UNAVAILABLE;
        const auto by = ResolveActionGroup(model, group, caller.Package().id, column);
        if (!by) return PULSE_ERROR_UNAVAILABLE;
        SetGroupBy(*state, static_cast<int>(*by));
        return PULSE_OK;
    };
    backend.can_read_view = [](const CallerBinding& caller) {
        const auto* manifest = PackageManifest(caller.Package().slot);
        return manifest && AllowsActionView(*manifest);
    };
    backend.view_read = [owner, view](const CallerBinding& caller, bool begin, uint32_t offset,
                                      uint32_t limit, ActionViewResult& out) -> PulseStatus {
        auto* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        return view->Read(app->pane, &app->places, begin, offset, limit, out);
    };
    backend.view_reveal = [owner, view](const CallerBinding& caller, uint32_t row) -> PulseStatus {
        auto* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        int source = -1;
        const auto status = view->Reveal(app->pane, &app->places, row, source);
        if (status != PULSE_OK) return status;
        EnsureRowVisible(*app, app->pane->view, source);
        InvalidateRect(owner, nullptr, FALSE);
        return PULSE_OK;
    };
    backend.selection_apply = [owner, view](const CallerBinding& caller, uint32_t mode,
                                            std::span<const uint32_t> rows) -> PulseStatus {
        auto* app = ResolveLiveOwner(owner, caller);
        if (!app) return PULSE_ERROR_STATE;
        const auto status = view->Apply(app->pane, &app->places, mode, rows);
        if (status == PULSE_OK) InvalidateRect(owner, nullptr, FALSE);
        return status;
    };
    return backend;
}

ActionsAdapter::ActionsAdapter(AppState& owner, CallerBinding caller,
                               std::shared_ptr<DiagnosticsSink> diagnostics)
    : ActionsAdapter(std::move(caller), MakeActionsBackend(owner.hwnd), std::move(diagnostics)) {}

} // namespace pulse::extensions::native
