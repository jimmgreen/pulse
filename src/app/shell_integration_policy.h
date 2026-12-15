#pragma once
#include "app_prefs.h"

namespace pulse::app {

// A stale association is useful for diagnostics, never as permission to
// keep handling requests after a user has opted out.
struct ShellIntegrationPolicy {
    bool folders = false;          // User's choice for local folder opens.
    bool direct_folders = false;   // Shell windows and direct open/reveal requests.
    bool observe_folders = false;  // Other apps that open Explorer themselves.
    bool this_pc = false;
    bool recycle_bin = false;
    bool win_e = false;
};

inline ShellIntegrationPolicy ShellPolicyFor(const AppPrefs& prefs) noexcept {
    if (!prefs.integration_enabled) return {};
    return {
        .folders = prefs.integration_folders,
        .direct_folders = prefs.integration_folders && prefs.open_folders_in_pulse,
        .observe_folders = prefs.take_over_explorer_windows,
        .this_pc = prefs.integration_this_pc,
        .recycle_bin = prefs.integration_recycle_bin,
        .win_e = prefs.integration_win_e && prefs.take_over_win_e,
    };
}

} // namespace pulse::app
