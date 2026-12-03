#include "context_menu_hook.h"
#include "crash_guard.h"
#include "../icon_registry.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <set>
#include <thread>
#include <utility>

namespace pulse::extensions::native {
namespace {

bool IsValidUtf8(std::string_view text) noexcept {
    if (text.empty()) return true;
    if (text.size() > 0x7FFFFFFFu) return false;
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                               static_cast<int>(text.size()), nullptr, 0) > 0;
}

bool ValidAsciiId(std::string_view id) noexcept {
    if (id.empty() || id.size() > 64 || id == "." || id == "..") return false;
    for (const char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

bool CopyUtf8(PulseStringView view, size_t max_bytes, bool required, std::string& out) {
    out.clear();
    if (view.length == 0) return !required;
    if (!view.data || view.length > max_bytes) return false;
    const std::string_view sv(view.data, view.length);
    for (const unsigned char ch : sv) {
        if (ch < 0x20u || ch == 0x7Fu) return false;
    }
    if (!IsValidUtf8(sv)) return false;
    out.assign(sv);
    return true;
}

PulseStringView ToView(const std::string& text) noexcept {
    return PulseStringView{text.empty() ? "" : text.data(), static_cast<uint32_t>(text.size())};
}

struct FrozenSelection {
    std::string directory;
    struct Entry {
        std::string path;
        std::string name;
        uint32_t flags = 0;
    };
    std::vector<Entry> entries;
    std::vector<PulseContextSelectionEntry> raw_entries;
    PulseContextSelectionSnapshot snapshot{};
    bool valid = false;

    static std::shared_ptr<FrozenSelection> Capture(const CommandSelection& source) {
        auto frozen = std::make_shared<FrozenSelection>();
        frozen->valid = source.valid;
        frozen->directory = source.directory;
        const size_t count = (std::min)(source.entries.size(), kMaxMenuHookSelectionPaths);
        frozen->entries.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            frozen->entries.push_back(Entry{
                source.entries[i].path,
                source.entries[i].name,
                source.entries[i].directory ? static_cast<uint32_t>(PULSE_CONTEXT_ENTRY_DIRECTORY) : 0u,
            });
        }
        frozen->raw_entries.reserve(frozen->entries.size());
        for (const auto& e : frozen->entries) {
            frozen->raw_entries.push_back(PulseContextSelectionEntry{
                sizeof(PulseContextSelectionEntry),
                e.flags,
                ToView(e.path),
                ToView(e.name),
            });
        }
        frozen->snapshot.size = sizeof(PulseContextSelectionSnapshot);
        frozen->snapshot.selection_revision = 0;
        frozen->snapshot.directory = ToView(frozen->directory);
        frozen->snapshot.entries = frozen->raw_entries.empty() ? nullptr : frozen->raw_entries.data();
        frozen->snapshot.entry_count = static_cast<uint32_t>(frozen->raw_entries.size());
        return frozen;
    }
};

struct RawDynamicItem {
    std::string id;
    std::string title;
    std::string detail;
    std::string group;
    uint32_t icon = 0;
    uint32_t group_icon = 0;
    uint32_t flags = 0;
    bool enabled = true;
    PulseCommandFn invoke = nullptr;
    void* user = nullptr;
};

struct BatchCoordinator {
    std::mutex mu;
    std::condition_variable cv;
    bool closed = false;
    size_t remaining = 0;
};

struct QueryTicket {
    std::shared_ptr<const FrozenSelection> selection;
    std::shared_ptr<BatchCoordinator> coordinator;
    std::atomic<bool> cancelled{false};
    bool finished = false;
    bool completed = false;
    std::vector<MenuHookOverride> overrides;
    std::vector<RawDynamicItem> dynamic_items;
};

} // namespace

struct ContextMenuHookRegistry::Provider : std::enable_shared_from_this<Provider> {
    PulseMenuProviderHandle handle = 0;
    HWND owner = nullptr;
    DWORD owner_thread = 0;
    std::string package_id;
    PulseMenuProviderFn query = nullptr;
    void* user = nullptr;
    std::function<bool()> alive;
    std::shared_ptr<std::atomic<uint32_t>> session_active_calls;

    std::atomic<bool> removed{false};

    std::mutex worker_mu;
    std::condition_variable worker_cv;
    bool stop = false;
    bool busy = false;
    std::shared_ptr<QueryTicket> pending_ticket;
    std::shared_ptr<QueryTicket> active_ticket;
    uint32_t consecutive_timeouts = 0;
    std::chrono::steady_clock::time_point circuit_open_until{};
    std::thread worker;

    static void WorkerMain(std::shared_ptr<Provider> self) {
        for (;;) {
            std::shared_ptr<QueryTicket> ticket;
            {
                std::unique_lock lock(self->worker_mu);
                self->worker_cv.wait(lock, [&] { return self->stop || self->pending_ticket != nullptr; });
                if (self->stop && !self->pending_ticket) return;
                ticket = std::move(self->pending_ticket);
                self->active_ticket = ticket;
            }

            if (self->session_active_calls) {
                self->session_active_calls->fetch_add(1, std::memory_order_acq_rel);
            }

            struct LocalCollector {
                Provider* provider = nullptr;
                QueryTicket* ticket = nullptr;
                bool callback_returned = false;
                std::vector<MenuHookOverride> overrides;
                std::vector<RawDynamicItem> items;
                std::set<std::string> seen_override_ids;
                std::set<std::string> seen_item_ids;

                static uint32_t PULSE_CALL IsCancelled(void* ctx) {
                    auto* col = static_cast<LocalCollector*>(ctx);
                    if (!col || !col->provider || !col->ticket) return 1u;
                    return (col->ticket->cancelled.load(std::memory_order_acquire) ||
                            col->provider->removed.load(std::memory_order_acquire)) ? 1u : 0u;
                }

                static PulseStatus PULSE_CALL OverrideCommand(void* ctx, const PulseMenuCommandOverride* src) {
                    auto* col = static_cast<LocalCollector*>(ctx);
                    if (!col || !src) return PULSE_ERROR_ARGUMENT;
                    if (col->callback_returned) return PULSE_ERROR_STATE;
                    if (col->ticket->cancelled.load(std::memory_order_acquire) ||
                        col->provider->removed.load(std::memory_order_acquire)) {
                        return PULSE_ERROR_STATE;
                    }
                    if (src->size < sizeof(PulseMenuCommandOverride) || src->reserved != 0) return PULSE_ERROR_ARGUMENT;
                    if (src->mask == 0 || (src->mask & ~static_cast<uint32_t>(PULSE_MENU_OVERRIDE_ALL)) != 0u) {
                        return PULSE_ERROR_ARGUMENT;
                    }
                    if (!src->command_id.data || src->command_id.length == 0) return PULSE_ERROR_ARGUMENT;
                    const std::string_view cmd_id(src->command_id.data, src->command_id.length);
                    if (!ValidAsciiId(cmd_id)) return PULSE_ERROR_ARGUMENT;
                    if (col->overrides.size() >= kMaxOverridesPerProvider) return PULSE_ERROR_UNAVAILABLE;

                    MenuHookOverride ov;
                    ov.package_id = col->provider->package_id;
                    ov.command_id.assign(cmd_id);
                    ov.mask = src->mask;
                    ov.visible = src->visible != 0;
                    ov.enabled = src->enabled != 0;
                    ov.checked = src->checked != 0;
                    if ((src->mask & PULSE_MENU_OVERRIDE_TITLE) != 0u) {
                        if (!CopyUtf8(src->title, 128, true, ov.title)) return PULSE_ERROR_ARGUMENT;
                    }
                    if ((src->mask & PULSE_MENU_OVERRIDE_DETAIL) != 0u) {
                        if (!CopyUtf8(src->detail, 160, false, ov.detail)) return PULSE_ERROR_ARGUMENT;
                    }
                    if (!col->seen_override_ids.insert(ov.command_id).second) return PULSE_ERROR_STATE;
                    col->overrides.push_back(std::move(ov));
                    return PULSE_OK;
                }

                static PulseStatus PULSE_CALL AddItem(void* ctx, const PulseDynamicMenuItem* src) {
                    auto* col = static_cast<LocalCollector*>(ctx);
                    if (!col || !src) return PULSE_ERROR_ARGUMENT;
                    if (col->callback_returned) return PULSE_ERROR_STATE;
                    if (col->ticket->cancelled.load(std::memory_order_acquire) ||
                        col->provider->removed.load(std::memory_order_acquire)) {
                        return PULSE_ERROR_STATE;
                    }
                    if (src->size < sizeof(PulseDynamicMenuItem) || src->reserved != 0) return PULSE_ERROR_ARGUMENT;
                    if ((src->flags & ~static_cast<uint32_t>(PULSE_DYNAMIC_MENU_ALLOWED_FLAGS)) != 0u) {
                        return PULSE_ERROR_ARGUMENT;
                    }
                    if (src->enabled != 0 && !src->invoke) return PULSE_ERROR_ARGUMENT;
                    if (!src->id.data || src->id.length == 0) return PULSE_ERROR_ARGUMENT;
                    const std::string_view item_id(src->id.data, src->id.length);
                    if (!ValidAsciiId(item_id)) return PULSE_ERROR_ARGUMENT;
                    if (col->items.size() >= kMaxDynamicMenuItemsPerProvider) return PULSE_ERROR_UNAVAILABLE;

                    RawDynamicItem item;
                    item.id.assign(item_id);
                    if (!CopyUtf8(src->title, 128, true, item.title)) return PULSE_ERROR_ARGUMENT;
                    if (!CopyUtf8(src->detail, 160, false, item.detail)) return PULSE_ERROR_ARGUMENT;
                    if (!CopyUtf8(src->group, 32, false, item.group)) return PULSE_ERROR_ARGUMENT;
                    if (!icons::GlobalRegistry().Exists(src->icon)) return PULSE_ERROR_ARGUMENT;
                    item.icon = src->icon;
                    std::string icon_name;
                    if (!CopyUtf8(src->icon_name, 96, false, icon_name)) return PULSE_ERROR_ARGUMENT;
                    if (!icon_name.empty()) {
                        const auto resolved = icons::GlobalRegistry().ResolveName(col->provider->package_id, icon_name);
                        if (!resolved) return PULSE_ERROR_ARGUMENT;
                        item.icon = *resolved;
                    }
                    if (src->group_icon != 0) {
                        if (!icons::GlobalRegistry().Exists(src->group_icon)) return PULSE_ERROR_ARGUMENT;
                        item.group_icon = src->group_icon;
                    }
                    item.flags = src->flags;
                    item.enabled = src->enabled != 0;
                    item.invoke = src->invoke;
                    item.user = src->user;
                    if (!col->seen_item_ids.insert(item.id).second) return PULSE_ERROR_STATE;
                    col->items.push_back(std::move(item));
                    return PULSE_OK;
                }
            } collector;
            collector.provider = self.get();
            collector.ticket = ticket.get();

            PulseMenuQuery q{};
            q.size = sizeof(q);
            q.reserved = 0;
            q.selection = &ticket->selection->snapshot;
            q.context = &collector;
            q.is_cancelled = LocalCollector::IsCancelled;
            q.override_command = LocalCollector::OverrideCommand;
            q.add_item = LocalCollector::AddItem;

            PulseStatus status = PULSE_ERROR_STATE;
            if (!ticket->cancelled.load(std::memory_order_acquire) &&
                !self->removed.load(std::memory_order_acquire)) {
                try {
                    const crash_guard::CallScope call_scope(self->package_id.c_str());
                    status = self->query(self->user, &q);
                } catch (...) {
                    status = PULSE_ERROR_STATE;
                }
            }
            collector.callback_returned = true;

            if (self->session_active_calls) {
                self->session_active_calls->fetch_sub(1, std::memory_order_acq_rel);
            }

            {
                std::lock_guard lock(ticket->coordinator->mu);
                if (!ticket->coordinator->closed) {
                    ticket->finished = true;
                    if (!ticket->cancelled.load(std::memory_order_acquire) &&
                        !self->removed.load(std::memory_order_acquire) &&
                        status == PULSE_OK) {
                        ticket->overrides = std::move(collector.overrides);
                        ticket->dynamic_items = std::move(collector.items);
                        ticket->completed = true;
                    }
                }
                if (ticket->coordinator->remaining > 0) --ticket->coordinator->remaining;
            }
            ticket->coordinator->cv.notify_all();

            {
                std::lock_guard lock(self->worker_mu);
                self->active_ticket.reset();
                self->busy = false;
                if (self->stop) {
                    self->worker_cv.notify_all();
                    return;
                }
            }
            self->worker_cv.notify_all();
        }
    }
};

struct ContextMenuHookRegistry::EphemeralItem {
    int token = 0;
    std::string package_id;
    std::string identity;
    bool enabled = false;
    PulseCommandFn invoke = nullptr;
    void* user = nullptr;
    std::weak_ptr<Provider> provider;
    std::shared_ptr<const FrozenSelection> selection;
};

void ApplyMenuHookResult(std::vector<CommandInfo>& entries,
                         const MenuHookQueryResult& hook_result,
                         bool selection_valid) {
    for (const MenuHookOverride& ov : hook_result.overrides) {
        const std::string target_identity = "native:" + ov.package_id + ":" + ov.command_id;
        for (CommandInfo& info : entries) {
            if (info.package != ov.package_id || info.identity != target_identity) continue;
            if ((ov.mask & PULSE_MENU_OVERRIDE_VISIBLE) != 0u) {
                if (!ov.visible) {
                    info.flags |= PULSE_COMMAND_HIDDEN;
                    info.enabled = false;
                } else {
                    const bool was_hidden = (info.flags & PULSE_COMMAND_HIDDEN) != 0u;
                    info.flags &= ~static_cast<uint32_t>(PULSE_COMMAND_HIDDEN);
                    if (was_hidden && (ov.mask & PULSE_MENU_OVERRIDE_ENABLED) == 0u) {
                        info.enabled = selection_valid;
                    }
                }
            }
            if ((ov.mask & PULSE_MENU_OVERRIDE_ENABLED) != 0u) {
                info.enabled = ov.enabled && ((info.flags & PULSE_COMMAND_HIDDEN) == 0u);
            }
            if ((ov.mask & PULSE_MENU_OVERRIDE_TITLE) != 0u) {
                info.title = ov.title;
            }
            if ((ov.mask & PULSE_MENU_OVERRIDE_DETAIL) != 0u) {
                info.detail = ov.detail;
            }
            if ((ov.mask & PULSE_MENU_OVERRIDE_CHECKED) != 0u) {
                if (ov.checked) info.flags |= PULSE_COMMAND_CHECKED;
                else info.flags &= ~static_cast<uint32_t>(PULSE_COMMAND_CHECKED);
            }
        }
    }
    for (const CommandInfo& item : hook_result.dynamic_items) {
        entries.push_back(item);
    }
}

ContextMenuHookRegistry& ContextMenuHookRegistry::Instance() {
    static auto& instance = *new ContextMenuHookRegistry();
    return instance;
}

ContextMenuHookRegistry::~ContextMenuHookRegistry() {
    std::vector<std::shared_ptr<Provider>> to_stop;
    {
        std::lock_guard lock(mutex_);
        for (auto& [h, p] : providers_) {
            (void)h;
            p->removed.store(true, std::memory_order_release);
            to_stop.push_back(std::move(p));
        }
        providers_.clear();
        ephemeral_by_owner_.clear();
    }
    for (auto& p : to_stop) {
        {
            std::lock_guard lock(p->worker_mu);
            p->stop = true;
            if (p->pending_ticket) p->pending_ticket->cancelled.store(true, std::memory_order_release);
            if (p->active_ticket) p->active_ticket->cancelled.store(true, std::memory_order_release);
            p->pending_ticket.reset();
        }
        p->worker_cv.notify_all();
        if (p->worker.joinable()) p->worker.join();
    }
}

PulseStatus ContextMenuHookRegistry::RegisterProvider(MenuProviderRegistration reg,
                                                      PulseMenuProviderHandle& out_handle) {
    out_handle = 0;
    if (!ValidAsciiId(reg.package_id) || !reg.query) return PULSE_ERROR_ARGUMENT;

    auto provider = std::make_shared<Provider>();
    provider->owner = reg.owner;
    provider->owner_thread = reg.owner_thread ? reg.owner_thread : GetCurrentThreadId();
    provider->package_id = std::move(reg.package_id);
    provider->query = reg.query;
    provider->user = reg.user;
    provider->alive = std::move(reg.alive);
    provider->session_active_calls = std::move(reg.session_active_calls);

    {
        std::lock_guard lock(mutex_);
        for (const auto& [h, existing] : providers_) {
            (void)h;
            if (existing->owner == provider->owner && existing->package_id == provider->package_id) {
                return PULSE_ERROR_STATE;
            }
        }
        const PulseMenuProviderHandle handle = next_handle_++;
        provider->handle = handle;
        try {
            provider->worker = std::thread([provider] { Provider::WorkerMain(provider); });
        } catch (...) {
            return PULSE_ERROR_UNAVAILABLE;
        }
        providers_.emplace(handle, std::move(provider));
        out_handle = handle;
    }
    return PULSE_OK;
}

bool ContextMenuHookRegistry::UnregisterProvider(PulseMenuProviderHandle handle, bool wait) {
    std::shared_ptr<Provider> provider;
    {
        std::lock_guard lock(mutex_);
        const auto it = providers_.find(handle);
        if (it == providers_.end()) return false;
        provider = std::move(it->second);
        providers_.erase(it);
        if (const auto eph = ephemeral_by_owner_.find(provider->owner); eph != ephemeral_by_owner_.end()) {
            std::erase_if(eph->second, [&](const auto& pair) {
                return pair.second && pair.second->provider.lock() == provider;
            });
            if (eph->second.empty()) ephemeral_by_owner_.erase(eph);
        }
    }
    provider->removed.store(true, std::memory_order_release);
    {
        std::lock_guard lock(provider->worker_mu);
        provider->stop = true;
        if (provider->pending_ticket) provider->pending_ticket->cancelled.store(true, std::memory_order_release);
        if (provider->active_ticket) provider->active_ticket->cancelled.store(true, std::memory_order_release);
        provider->pending_ticket.reset();
    }
    provider->worker_cv.notify_all();
    if (provider->worker.joinable()) {
        if (wait && provider->worker.get_id() != std::this_thread::get_id()) {
            provider->worker.join();
        } else {
            provider->worker.detach();
        }
    }
    return true;
}

bool ContextMenuHookRegistry::HasProviders(HWND owner, std::string_view only_package) const {
    std::lock_guard lock(mutex_);
    for (const auto& [h, p] : providers_) {
        (void)h;
        if (p->owner != owner || p->removed.load(std::memory_order_acquire)) continue;
        if (!only_package.empty() && p->package_id != only_package) continue;
        return true;
    }
    return false;
}

MenuHookQueryResult ContextMenuHookRegistry::Query(HWND owner,
                                                   const CommandSelection& selection,
                                                   std::string_view only_package,
                                                   uint32_t budget_ms) {
    MenuHookQueryResult result;
    std::vector<std::shared_ptr<Provider>> candidates;
    {
        std::lock_guard lock(mutex_);
        ephemeral_by_owner_.erase(owner);
        for (const auto& [h, p] : providers_) {
            (void)h;
            if (p->owner != owner || p->removed.load(std::memory_order_acquire)) continue;
            if (!only_package.empty() && p->package_id != only_package) continue;
            candidates.push_back(p);
        }
    }
    if (candidates.empty()) return result;

    const auto frozen = FrozenSelection::Capture(selection);
    const auto start = std::chrono::steady_clock::now();
    const uint32_t effective_budget = budget_ms ? budget_ms : kDefaultMenuHookTimeoutMs;
    const auto deadline = start + std::chrono::milliseconds(effective_budget);
    const uint32_t cooldown_ms = circuit_cooldown_ms_.load(std::memory_order_acquire);

    auto coordinator = std::make_shared<BatchCoordinator>();
    struct Dispatched {
        std::shared_ptr<Provider> provider;
        std::shared_ptr<QueryTicket> ticket;
    };
    std::vector<Dispatched> dispatched;
    dispatched.reserve(candidates.size());

    for (const auto& p : candidates) {
        if (p->removed.load(std::memory_order_acquire) || (p->alive && !p->alive())) continue;
        bool skip_circuit = false;
        bool skip_busy = false;
        uint32_t busy_timeouts = 0;
        bool busy_tripped = false;
        std::shared_ptr<QueryTicket> ticket;
        {
            std::lock_guard lock(p->worker_mu);
            if (p->stop) continue;
            if (p->circuit_open_until > start) {
                skip_circuit = true;
            } else if (p->busy) {
                skip_busy = true;
                ++p->consecutive_timeouts;
                busy_timeouts = p->consecutive_timeouts;
                if (p->consecutive_timeouts >= kMenuHookCircuitBreakerThreshold) {
                    p->circuit_open_until = start + std::chrono::milliseconds(cooldown_ms);
                    p->consecutive_timeouts = 0;
                    busy_tripped = true;
                }
            } else {
                ticket = std::make_shared<QueryTicket>();
                ticket->selection = frozen;
                ticket->coordinator = coordinator;
                p->pending_ticket = ticket;
                p->busy = true;
            }
        }
        if (skip_circuit) {
            ++result.circuit_skipped_count;
            continue;
        }
        if (skip_busy) {
            result.timed_out_providers.push_back(MenuHookTimeoutEvent{
                p->package_id,
                0,
                busy_timeouts,
                busy_tripped,
                true,
            });
            continue;
        }
        {
            std::lock_guard lock(coordinator->mu);
            ++coordinator->remaining;
        }
        dispatched.push_back(Dispatched{p, std::move(ticket)});
        p->worker_cv.notify_one();
    }

    if (!dispatched.empty()) {
        std::unique_lock lock(coordinator->mu);
        coordinator->cv.wait_until(lock, deadline, [&] { return coordinator->remaining == 0; });
        coordinator->closed = true;
    }

    const auto finished_at = std::chrono::steady_clock::now();
    const uint64_t elapsed_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(finished_at - start).count());

    constexpr uint32_t kTokenSpan =
        static_cast<uint32_t>(kLastDynamicMenuToken - kFirstDynamicMenuToken + 1);

    std::map<int, std::shared_ptr<EphemeralItem>> new_ephemerals;
    {
        std::lock_guard reg_lock(mutex_);
        for (auto& d : dispatched) {
            bool finished = false;
            bool completed = false;
            std::vector<MenuHookOverride> ovs;
            std::vector<RawDynamicItem> items;
            {
                std::lock_guard lock(coordinator->mu);
                finished = d.ticket->finished;
                completed = d.ticket->completed;
                if (completed) {
                    ovs = std::move(d.ticket->overrides);
                    items = std::move(d.ticket->dynamic_items);
                }
            }
            if (!finished) {
                d.ticket->cancelled.store(true, std::memory_order_release);
                uint32_t timeouts = 0;
                bool tripped = false;
                {
                    std::lock_guard lock(d.provider->worker_mu);
                    ++d.provider->consecutive_timeouts;
                    timeouts = d.provider->consecutive_timeouts;
                    if (d.provider->consecutive_timeouts >= kMenuHookCircuitBreakerThreshold) {
                        d.provider->circuit_open_until = finished_at + std::chrono::milliseconds(cooldown_ms);
                        d.provider->consecutive_timeouts = 0;
                        tripped = true;
                    }
                }
                result.timed_out_providers.push_back(MenuHookTimeoutEvent{
                    d.provider->package_id,
                    elapsed_ms,
                    timeouts,
                    tripped,
                    false,
                });
                continue;
            }
            {
                std::lock_guard lock(d.provider->worker_mu);
                d.provider->consecutive_timeouts = 0;
            }
            if (!completed) continue;
            for (auto& ov : ovs) result.overrides.push_back(std::move(ov));
            for (auto& raw : items) {
                const int token = kFirstDynamicMenuToken + static_cast<int>(next_token_offset_ % kTokenSpan);
                next_token_offset_ = (next_token_offset_ + 1u) % kTokenSpan;
                const std::string identity = "native:" + d.provider->package_id + ":dynamic:" + raw.id;

                auto record = std::make_shared<EphemeralItem>();
                record->token = token;
                record->package_id = d.provider->package_id;
                record->identity = identity;
                record->enabled = raw.enabled;
                record->invoke = raw.invoke;
                record->user = raw.user;
                record->provider = d.provider;
                record->selection = frozen;
                new_ephemerals[token] = std::move(record);

                CommandInfo info;
                info.token = token;
                info.identity = identity;
                info.title = std::move(raw.title);
                info.package = d.provider->package_id;
                info.group = std::move(raw.group);
                info.detail = std::move(raw.detail);
                info.icon = raw.icon;
                info.group_icon = raw.group_icon;
                info.flags = raw.flags;
                info.enabled = raw.enabled;
                result.dynamic_items.push_back(std::move(info));
            }
        }
        if (!new_ephemerals.empty()) {
            ephemeral_by_owner_[owner] = std::move(new_ephemerals);
        }
    }

    return result;
}

bool ContextMenuHookRegistry::HasDynamicToken(HWND owner, int token) const {
    if (token < kFirstDynamicMenuToken || token > kLastDynamicMenuToken) return false;
    std::lock_guard lock(mutex_);
    const auto it = ephemeral_by_owner_.find(owner);
    return it != ephemeral_by_owner_.end() && it->second.contains(token);
}

std::string ContextMenuHookRegistry::Identity(HWND owner, int token) const {
    if (token < kFirstDynamicMenuToken || token > kLastDynamicMenuToken) return {};
    std::lock_guard lock(mutex_);
    const auto it = ephemeral_by_owner_.find(owner);
    if (it == ephemeral_by_owner_.end()) return {};
    const auto found = it->second.find(token);
    if (found == it->second.end() || !found->second) return {};
    return found->second->identity;
}

bool ContextMenuHookRegistry::InvokeDynamic(HWND owner, int token) {
    if (token < kFirstDynamicMenuToken || token > kLastDynamicMenuToken) return false;
    std::shared_ptr<EphemeralItem> record;
    {
        std::lock_guard lock(mutex_);
        const auto it = ephemeral_by_owner_.find(owner);
        if (it == ephemeral_by_owner_.end()) return false;
        const auto found = it->second.find(token);
        if (found == it->second.end()) return false;
        record = found->second;
    }
    if (!record || !record->enabled || !record->invoke || !record->selection) return true;
    const auto provider = record->provider.lock();
    if (!provider || provider->removed.load(std::memory_order_acquire)) return true;
    if (GetCurrentThreadId() != provider->owner_thread) return true;
    if (provider->alive && !provider->alive()) return true;

    struct ActiveGuard {
        std::shared_ptr<std::atomic<uint32_t>> counter;
        explicit ActiveGuard(std::shared_ptr<std::atomic<uint32_t>> c) : counter(std::move(c)) {
            if (counter) counter->fetch_add(1, std::memory_order_acq_rel);
        }
        ~ActiveGuard() {
            if (counter) counter->fetch_sub(1, std::memory_order_acq_rel);
        }
    } guard(provider->session_active_calls);

    try {
        const crash_guard::CallScope call_scope(record->package_id.c_str());
        record->invoke(record->user, static_cast<PulseCommandId>(token), &record->selection->snapshot);
    } catch (...) {
    }
    return true;
}

void ContextMenuHookRegistry::ClearOwnerEphemeral(HWND owner) {
    std::lock_guard lock(mutex_);
    ephemeral_by_owner_.erase(owner);
}

bool ContextMenuHookRegistry::IsCircuitOpen(PulseMenuProviderHandle handle) const {
    std::shared_ptr<Provider> p;
    {
        std::lock_guard lock(mutex_);
        const auto it = providers_.find(handle);
        if (it == providers_.end()) return false;
        p = it->second;
    }
    std::lock_guard lock(p->worker_mu);
    return p->circuit_open_until > std::chrono::steady_clock::now();
}

uint32_t ContextMenuHookRegistry::ConsecutiveTimeouts(PulseMenuProviderHandle handle) const {
    std::shared_ptr<Provider> p;
    {
        std::lock_guard lock(mutex_);
        const auto it = providers_.find(handle);
        if (it == providers_.end()) return 0;
        p = it->second;
    }
    std::lock_guard lock(p->worker_mu);
    return p->consecutive_timeouts;
}

void ContextMenuHookRegistry::SetCircuitCooldownMsForTesting(uint32_t cooldown_ms) noexcept {
    circuit_cooldown_ms_.store(cooldown_ms ? cooldown_ms : kDefaultMenuHookCircuitCooldownMs,
                               std::memory_order_release);
}

} // namespace pulse::extensions::native
