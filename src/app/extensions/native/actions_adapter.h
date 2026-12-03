#pragma once
#include "../../../../sdk/native/include/pulse/actions.h"
#include "../runtime.h"
#include <cstdint>
#include <functional>
#include <memory>

namespace pulse {
struct AppState;
}

namespace pulse::extensions::native {

class DiagnosticsSink;

struct ActionsBackend {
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
    void Close() noexcept;

private:
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace pulse::extensions::native
