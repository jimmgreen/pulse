#pragma once
#include <cstdint>

namespace pulse::app {

// Intent belongs to a specific tab and listing, even when panes share a worker request.
struct FolderPermission {
    enum class Action { ShowBanner, PromptIfNeeded, ReuseOnly };

    uint64_t interactive = 0;
    uint64_t authorizing = 0;
    bool authorized_snapshot = false;

    bool InFlight(uint64_t pending) const {
        return pending && pending == authorizing;
    }

    Action OnDenied(uint64_t generation, bool foreground, bool same_snapshot) const {
        if (foreground && generation && interactive == generation) return Action::PromptIfNeeded;
        if (authorized_snapshot && same_snapshot) return Action::ReuseOnly;
        return Action::ShowBanner;
    }
};

} // namespace pulse::app
