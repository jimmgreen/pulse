#pragma once
#include "../../../../sdk/native/include/pulse/actions.h"
#include "../runtime.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <span>

namespace pulse {
struct AppState;
}

namespace pulse::extensions::native {

class DiagnosticsSink;

// Own all text and rows until the synchronous plugin callback returns.
struct ActionViewResult {
    PulseActionViewPage page{};
    std::string directory;
    std::string filter;
    std::vector<std::string> names;
    std::vector<PulseActionViewItem> items;
};

bool AllowsActionView(const Manifest& manifest) noexcept;

bool AllowsActionWorkspace(const Manifest& manifest) noexcept;
bool AllowsWorkspaceEvents(const Manifest& manifest) noexcept;

struct ActionWorkspaceResult {
    PulseActionWorkspace info{};
    std::vector<PulseActionPane> panes;
    std::vector<std::string> directories;
};

struct ActionsBackend {
    std::function<bool(const CallerBinding&)> can_watch_workspace;
    std::function<PulseStatus(const CallerBinding&, PulseActionWorkspaceEvent&)> workspace_changes;
    std::function<void()> clear_workspace_changes;
    std::function<bool(const CallerBinding&)> can_read_workspace;
    std::function<PulseStatus(const CallerBinding&, uint32_t, ActionWorkspaceResult&)> workspace_read;
    std::function<PulseStatus(const CallerBinding&, uint32_t, uint32_t, bool, uint32_t, uint32_t,
                              ActionViewResult&)> pane_read;
    std::function<PulseStatus(const CallerBinding&, const std::wstring&)> view_set_filter;
    std::function<PulseStatus(const CallerBinding&, uint32_t, const std::wstring&)> view_set_group;
    std::function<bool(const CallerBinding&)> live;
    std::function<PulseStatus(const CallerBinding&)> nav_back;
    std::function<PulseStatus(const CallerBinding&)> nav_forward;
    std::function<PulseStatus(const CallerBinding&)> nav_up;
    std::function<PulseStatus(const CallerBinding&)> nav_refresh;
    std::function<PulseStatus(const CallerBinding&)> tab_new;
    std::function<PulseStatus(const CallerBinding&)> tab_close_active;
    std::function<PulseStatus(const CallerBinding&)> tab_duplicate;
    std::function<PulseStatus(const CallerBinding&, uint32_t)> tab_activate;
    std::function<PulseStatus(const CallerBinding&, uint32_t, bool)> tab_set_pinned;
    std::function<PulseStatus(const CallerBinding&, uint32_t, uint32_t)> tab_set_color;
    std::function<PulseStatus(const CallerBinding&, PulseTabState&)> tab_query_state;
    std::function<PulseStatus(const CallerBinding&, uint32_t)> set_layout;
    std::function<PulseStatus(const CallerBinding&, uint32_t)> pane_focus;
    std::function<PulseStatus(const CallerBinding&, PulsePaneState&)> pane_query_state;
    std::function<PulseStatus(const CallerBinding&, uint32_t)> view_set_mode;
    std::function<PulseStatus(const CallerBinding&, uint32_t, bool)> view_set_sort;
    std::function<PulseStatus(const CallerBinding&)> selection_select_all;
    std::function<PulseStatus(const CallerBinding&)> selection_invert;
    std::function<PulseStatus(const CallerBinding&)> selection_clear;
    std::function<bool(const CallerBinding&)> can_read_view;
    std::function<PulseStatus(const CallerBinding&, bool, uint32_t, uint32_t, ActionViewResult&)> view_read;
    std::function<PulseStatus(const CallerBinding&, uint32_t)> view_reveal;
    std::function<PulseStatus(const CallerBinding&, uint32_t, std::span<const uint32_t>)> selection_apply;
};

class ActionsAdapter final {
public:
    ActionsAdapter(AppState& owner, CallerBinding caller,
                   std::shared_ptr<DiagnosticsSink> diagnostics = nullptr);
    ActionsAdapter(CallerBinding caller, ActionsBackend backend,
                   std::shared_ptr<DiagnosticsSink> diagnostics = nullptr);
    ~ActionsAdapter();
    ActionsAdapter(const ActionsAdapter&) = delete;
    ActionsAdapter& operator=(const ActionsAdapter&) = delete;

    void SetDiagnostics(std::shared_ptr<DiagnosticsSink> sink);
    PulseActionsV1 Table() const noexcept;
    PulseStatus Query(uint32_t version, void* out_table, uint32_t out_size) const noexcept;
    void SetWake(std::function<void()> wake);
    bool HasSubscriptions() const noexcept;
    void Poll() noexcept;
    bool CallbackActive() const noexcept;
    void Close() noexcept;

private:
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace pulse::extensions::native
