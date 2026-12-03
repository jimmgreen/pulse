#pragma once
// Pre-popup dynamic context menu hook for pulse.commands V3:
// - Dedicated persistent per-provider worker thread (NEVER runs plugin callbacks on UI thread).
// - Parallel fan-out across active registered providers with a single shared 30 ms deadline.
// - Late results are discarded immediately (is_cancelled() becomes non-zero).
// - 3 consecutive timeouts automatically trip a 30-second circuit breaker per provider.
// - Allocates ephemeral menu tokens in [0x30000000..0x3000FFFF].
// - Zero GUI DLL and zero runtime_log dependencies (kernel32 + STL only).

#include "commands_adapter.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::extensions::native {

inline constexpr uint32_t kDefaultMenuHookTimeoutMs = PULSE_MENU_PROVIDER_TIMEOUT_MS;
inline constexpr uint32_t kMenuHookCircuitBreakerThreshold = 3u;
inline constexpr uint32_t kDefaultMenuHookCircuitCooldownMs = 30000u;
inline constexpr size_t kMaxMenuHookSelectionPaths = PULSE_MENU_PROVIDER_MAX_SELECTION_PATHS;
inline constexpr size_t kMaxDynamicMenuItemsPerProvider = PULSE_MENU_PROVIDER_MAX_DYNAMIC_ITEMS;
inline constexpr size_t kMaxOverridesPerProvider = PULSE_MENU_PROVIDER_MAX_OVERRIDES;

struct MenuHookOverride {
    std::string package_id;
    std::string command_id;
    uint32_t mask = 0;
    bool visible = true;
    bool enabled = true;
    bool checked = false;
    std::string title;
    std::string detail;
};

struct MenuHookTimeoutEvent {
    std::string package_id;
    uint64_t elapsed_ms = 0;
    uint32_t consecutive_timeouts = 0;
    bool circuit_tripped = false;
    bool skipped_busy = false;
};

struct MenuHookQueryResult {
    std::vector<MenuHookOverride> overrides;
    std::vector<CommandInfo> dynamic_items;
    std::vector<MenuHookTimeoutEvent> timed_out_providers;
    size_t circuit_skipped_count = 0;
};

struct MenuProviderRegistration {
    HWND owner = nullptr;
    DWORD owner_thread = 0;
    std::string package_id;
    PulseMenuProviderFn query = nullptr;
    void* user = nullptr;
    std::function<bool()> alive;
    std::shared_ptr<std::atomic<uint32_t>> session_active_calls;
};

// Pure merge helper: applies dynamic overrides to matching package commands in `entries`
// and appends ephemeral dynamic menu items.
void ApplyMenuHookResult(std::vector<CommandInfo>& entries,
                         const MenuHookQueryResult& hook_result,
                         bool selection_valid);

class ContextMenuHookRegistry {
public:
    static ContextMenuHookRegistry& Instance();

    ContextMenuHookRegistry() = default;
    ~ContextMenuHookRegistry();
    ContextMenuHookRegistry(const ContextMenuHookRegistry&) = delete;
    ContextMenuHookRegistry& operator=(const ContextMenuHookRegistry&) = delete;

    // Max 1 provider per (owner, package_id). Returns PULSE_ERROR_STATE on duplicate.
    PulseStatus RegisterProvider(MenuProviderRegistration reg, PulseMenuProviderHandle& out_handle);
    // wait=true blocks until any running worker callback for this provider returns.
    bool UnregisterProvider(PulseMenuProviderHandle handle, bool wait = false);

    bool HasProviders(HWND owner, std::string_view only_package = {}) const;

    // Captures immutable selection (capped at 64 paths), fans out to persistent worker
    // threads in parallel, waits up to a single shared `budget_ms` (default 30 ms) deadline.
    MenuHookQueryResult Query(HWND owner,
                              const CommandSelection& selection,
                              std::string_view only_package = {},
                              uint32_t budget_ms = kDefaultMenuHookTimeoutMs);

    bool HasDynamicToken(HWND owner, int token) const;
    std::string Identity(HWND owner, int token) const;
    bool InvokeDynamic(HWND owner, int token);
    void ClearOwnerEphemeral(HWND owner);

    // Circuit breaker inspection & test hooks.
    bool IsCircuitOpen(PulseMenuProviderHandle handle) const;
    uint32_t ConsecutiveTimeouts(PulseMenuProviderHandle handle) const;
    void SetCircuitCooldownMsForTesting(uint32_t cooldown_ms) noexcept;

private:
    struct Provider;
    struct EphemeralItem;

    mutable std::mutex mutex_;
    uint64_t next_handle_ = 1;
    uint32_t next_token_offset_ = 0;
    std::atomic<uint32_t> circuit_cooldown_ms_{kDefaultMenuHookCircuitCooldownMs};
    std::map<PulseMenuProviderHandle, std::shared_ptr<Provider>> providers_;
    std::map<HWND, std::map<int, std::shared_ptr<EphemeralItem>>> ephemeral_by_owner_;
};

} // namespace pulse::extensions::native
