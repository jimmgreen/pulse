#include "../../app_runtime.h"
#include "../../app_navigation.h"
#include "../../../fs/fs_enum.h"
#include "directories_adapter.h"
#include <algorithm>
#include <atomic>

namespace pulse::extensions::native {
namespace {
uint64_t NewTabToken() {
    static std::atomic<uint64_t> next{0};
    return next.fetch_add(1, std::memory_order_relaxed) + 1;
}
app::Tab *FindTab(AppState &state, uint64_t token) {
    app::Tab *found = nullptr;
    ForEachPane(state, [&](app::Pane &pane) {
        app::Tab *tab = pane.ActiveTab();
        if (tab && tab->native_refresh_token == token) found = tab;
    });
    return found;
}
bool Caller(const HWND window, const CallerBinding &binding) {
    return IsWindow(window) && binding.Owner().key == reinterpret_cast<uintptr_t>(window) &&
        ValidateCallerBinding(binding);
}
DirectoriesBackend Backend(AppState &owner) {
    const HWND window = owner.hwnd;
    DirectoriesBackend backend;
    backend.live = [window](const CallerBinding &caller) {
        return Caller(window, caller);
    };
    backend.open_item = [window](const CallerBinding &caller, const std::wstring &path, bool folder) -> PulseStatus {
        if (!Caller(window, caller)) return PULSE_ERROR_STATE;
        auto *state = reinterpret_cast<AppState *>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (!state) return PULSE_ERROR_STATE;
        if (folder) NavigateTo(*state, path);
        else OpenPath(*state, path);
        return PULSE_OK;
    };
    // Accepts only the caller window's active tab, at the exact folder and
    // pulse.context navigation revision the plugin observed. A queued pass may
    // be joined; if enumeration already started, a fresh pass is required so a
    // later caller cannot be satisfied by a listing older than its request.
    backend.refresh_current = [window](const CallerBinding &caller, const std::wstring &path,
                                       uint64_t *generation, uint64_t *tab_token) -> PulseStatus {
        if (!generation || !tab_token || !Caller(window, caller)) return PULSE_ERROR_STATE;
        *generation = 0;
        *tab_token = 0;
        auto *state = reinterpret_cast<AppState *>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (!state) return PULSE_ERROR_STATE;
        app::Tab *tab = ActiveTab(*state);
        if (!tab || tab->current_path.empty() || tab->loading || !tab->snapshot) return PULSE_ERROR_STATE;
        const auto normalized = fs::NormalizePath(path);
        if (normalized.empty() || _wcsicmp(tab->current_path.c_str(), normalized.c_str()) != 0)
            return PULSE_ERROR_STATE;
        // Join only a pass that has not begun enumerating. Once a worker has
        // started, a later request must start a fresh pass: joining would
        // otherwise return a listing that predates the caller's change. The
        // started marker persists until the UI consumes the result, covering
        // the window between enumeration finishing and application.
        const bool pass_started = tab->pending_generation != 0 && state->worker.HasStarted(tab->pending_generation);
        if (tab->pending_generation == 0 || pass_started)
            RefreshPath(*state, tab->current_path, RefreshReason::Background);
        if (tab->pending_generation == 0) return PULSE_ERROR_STATE;
        if (!tab->native_refresh_token) tab->native_refresh_token = NewTabToken();
        *generation = tab->pending_generation;
        *tab_token = tab->native_refresh_token;
        return PULSE_OK;
    };
    backend.refresh_current_status = [window](const CallerBinding &caller, const std::wstring &path,
                                              uint64_t generation, uint64_t tab_token,
                                              RefreshCurrentProgress &progress) -> PulseStatus {
        if (!generation || !tab_token || !Caller(window, caller)) return PULSE_ERROR_STATE;
        auto *state = reinterpret_cast<AppState *>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (!state) return PULSE_ERROR_STATE;
        app::Tab *tab = FindTab(*state, tab_token);
        const auto normalized = fs::NormalizePath(path);
        if (!tab || normalized.empty() || _wcsicmp(tab->current_path.c_str(), normalized.c_str()) != 0) {
            progress.state = RefreshCurrentState::Stale;
            return PULSE_OK;
        }
        if (tab->applied_generation >= generation && tab->last_listing_error != ERROR_CANCELLED) {
            progress.state = RefreshCurrentState::Completed;
            progress.rows = tab->EntryCount();
            return PULSE_OK;
        }
        if (tab->pending_generation != 0) {
            progress.state = RefreshCurrentState::Pending;
            return PULSE_OK;
        }
        if (tab->applied_generation >= generation) {
            progress.state = RefreshCurrentState::Stale;
            progress.system_error = ERROR_CANCELLED;
            return PULSE_OK;
        }
        if (tab->last_listing_error == ERROR_CANCELLED) {
            progress.state = RefreshCurrentState::Stale;
            progress.system_error = ERROR_CANCELLED;
            return PULSE_OK;
        }
        progress.state = RefreshCurrentState::Failed;
        progress.system_error = tab->last_listing_error;
        return PULSE_OK;
    };
    return backend;
}
} // namespace
DirectoriesAdapter::DirectoriesAdapter(AppState &owner, CallerBinding caller)
    : DirectoriesAdapter(std::move(caller), Backend(owner)) {}
} // namespace pulse::extensions::native
