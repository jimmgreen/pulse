#include "sidebar_adapter.h"
#include "diagnostics_adapter.h"
#include "../icon_registry.h"
#include "../vfs_path.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

namespace pulse::extensions::native {
namespace {

std::string_view View(PulseStringView view) noexcept {
    return view.data && view.length ? std::string_view(view.data, view.length) : std::string_view{};
}

bool ValidId(std::string_view id) noexcept {
    if (id.empty() || id.size() > 64 || id == "." || id == "..") return false;
    for (const char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

bool ValidUtf8Text(PulseStringView view, size_t max_bytes, bool required, std::wstring& out) {
    out.clear();
    if (view.length == 0) return !required;
    if (!view.data || view.length > max_bytes) return false;
    const std::string_view raw(view.data, view.length);
    for (const unsigned char ch : raw) {
        if (ch < 0x20u || ch == 0x7Fu) return false;
    }
    return vfs::Utf8ToWideStrict(raw, out) && (!required || !out.empty());
}

struct ActiveCallGuard {
    std::atomic<uint32_t>& counter;
    explicit ActiveCallGuard(std::atomic<uint32_t>& value) noexcept : counter(value) {
        counter.fetch_add(1, std::memory_order_acq_rel);
    }
    ~ActiveCallGuard() noexcept {
        counter.fetch_sub(1, std::memory_order_acq_rel);
    }
    ActiveCallGuard(const ActiveCallGuard&) = delete;
    ActiveCallGuard& operator=(const ActiveCallGuard&) = delete;
};

} // namespace

struct SidebarAdapter::State : std::enable_shared_from_this<State> {
    std::thread::id ui_thread = std::this_thread::get_id();
    std::string package_id;
    std::function<bool()> alive;
    mutable std::mutex diagnostics_mutex;
    std::shared_ptr<DiagnosticsSink> diagnostics;
    mutable std::mutex wake_mutex;
    std::function<void()> wake;
    sidebar::Registry* registry = nullptr;
    uint64_t owner_key = 0;
    uintptr_t window_key = 0;
    std::atomic<bool> closed{false};
    std::atomic<uint32_t> active_calls{0};
    mutable std::mutex owned_mutex;
    std::set<PulseSidebarSectionHandle> owned_sections;

    State(std::string pkg, std::function<bool()> live, std::shared_ptr<DiagnosticsSink> sink,
          std::function<void()> wake_fn, sidebar::Registry* reg, uintptr_t win_key)
        : package_id(std::move(pkg)),
          alive(std::move(live)),
          diagnostics(std::move(sink)),
          wake(std::move(wake_fn)),
          registry(reg ? reg : &sidebar::Registry::Instance()),
          window_key(win_key) {
        static std::atomic<uint64_t> next_owner{1};
        owner_key = next_owner.fetch_add(1, std::memory_order_relaxed);
    }

    bool OnUiThread() const noexcept { return std::this_thread::get_id() == ui_thread; }

    bool ValidUiThread() const {
        return OnUiThread() && !closed.load(std::memory_order_acquire) && (!alive || alive());
    }

    bool OwnsSection(PulseSidebarSectionHandle section) const {
        if (section == 0) return false;
        std::lock_guard lock(owned_mutex);
        return !closed.load(std::memory_order_acquire) && owned_sections.contains(section);
    }

    PulseStatus Fail(PulseStatus status, std::string_view op, std::string_view subject,
                     std::string_view field, std::string_view msg) const {
        std::shared_ptr<DiagnosticsSink> sink;
        {
            std::lock_guard lock(diagnostics_mutex);
            sink = diagnostics;
        }
        if (sink) sink->Record(status, PULSE_SIDEBAR_INTERFACE, op, subject, field, msg);
        return status;
    }

    void NotifyWake() const noexcept {
        std::function<void()> fn;
        {
            std::lock_guard lock(wake_mutex);
            fn = wake;
        }
        if (fn) {
            try { fn(); } catch (...) {}
        }
    }

    PulseStatus ResolveOptionalIcon(std::string_view op, std::string_view subject,
                                    PulseStringView icon_view, uint32_t& out_icon_id) const {
        out_icon_id = 0;
        if (icon_view.length == 0) return PULSE_OK;
        if (!icon_view.data || icon_view.length > 96) {
            return Fail(PULSE_ERROR_ARGUMENT, op, subject, "icon", "icon must be 0..96 bytes");
        }
        std::string_view token = View(icon_view);
        if (token.starts_with("icon:")) token.remove_prefix(5);
        if (token.empty()) {
            return Fail(PULSE_ERROR_ARGUMENT, op, subject, "icon", "icon name after \"icon:\" prefix is empty");
        }
        const auto resolved = icons::GlobalRegistry().ResolveName(package_id, token);
        if (!resolved) {
            return Fail(PULSE_ERROR_ARGUMENT, op, subject, "icon",
                        "icon is not a built-in icon, a package icon, \"<package>/<name>\" or \"#<id>\"");
        }
        out_icon_id = *resolved;
        return PULSE_OK;
    }

    template <class F>
    static PulseStatus GuardUi(void* context, std::string_view op, F action) noexcept {
        if (!context) return PULSE_ERROR_ARGUMENT;
        try {
            auto self = static_cast<State*>(context)->shared_from_this();
            if (!self->OnUiThread()) {
                return self->Fail(PULSE_ERROR_STATE, op, "", "thread",
                                  "this pulse.sidebar operation must be called on the owner UI thread");
            }
            if (!self->ValidUiThread()) return PULSE_ERROR_STATE;
            return action(*self);
        } catch (...) {
            return PULSE_ERROR_STATE;
        }
    }

    static PulseStatus PULSE_CALL RegisterSection(void* context, const PulseSidebarSectionDesc* desc,
                                                  PulseSidebarSectionHandle* out_handle) noexcept {
        if (out_handle) *out_handle = 0;
        return GuardUi(context, "register_section", [&](State& self) -> PulseStatus {
            if (!desc || !out_handle) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "register_section", "", "desc",
                                 "desc and out_handle are required");
            }
            if (desc->size < sizeof(PulseSidebarSectionDesc)) {
                return self.Fail(PULSE_ERROR_ABI, "register_section", "", "size",
                                 "desc.size is smaller than PulseSidebarSectionDesc");
            }
            if (desc->reserved != 0) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "register_section", "", "reserved",
                                 "reserved must be 0");
            }
            if ((desc->flags & ~static_cast<uint32_t>(PULSE_SIDEBAR_SECTION_COLLAPSED)) != 0u) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "register_section", "", "flags",
                                 "flags has undocumented bits");
            }
            if (desc->icon_tone > PULSE_SIDEBAR_TONE_DANGER) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "register_section", "", "icon_tone",
                                 "icon_tone must be one of PULSE_SIDEBAR_TONE_*");
            }
            const std::string id(View(desc->id));
            if (!ValidId(id)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "register_section", id, "id",
                                 "id must be 1..64 ASCII [A-Za-z0-9._-] bytes");
            }
            std::wstring title;
            if (!ValidUtf8Text(desc->title, 64, true, title)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "register_section", id, "title",
                                 "title must be 1..64 valid UTF-8 bytes without control characters");
            }
            std::wstring rail_title;
            if (!ValidUtf8Text(desc->rail_title, 32, false, rail_title)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "register_section", id, "rail_title",
                                 "rail_title must be 0..32 valid UTF-8 bytes without control characters");
            }
            uint32_t icon_id = 0;
            const PulseStatus icon_st = self.ResolveOptionalIcon("register_section", id, desc->icon, icon_id);
            if (icon_st != PULSE_OK) return icon_st;

            sidebar::SectionRegistration reg;
            reg.owner = self.owner_key;
            reg.window_key = self.window_key;
            reg.package_id = self.package_id;
            reg.id = id;
            reg.title = std::move(title);
            reg.rail_title = std::move(rail_title);
            reg.icon_id = icon_id;
            reg.icon_tone = desc->icon_tone;
            reg.collapsed = (desc->flags & PULSE_SIDEBAR_SECTION_COLLAPSED) != 0u;

            uint64_t handle = 0;
            const PulseStatus st = self.registry->RegisterSection(std::move(reg), handle);
            if (st != PULSE_OK) {
                return self.Fail(st, "register_section", id, "id",
                                 st == PULSE_ERROR_STATE
                                     ? "duplicate section id, per-package limit (2), or global section limit (8) reached"
                                     : "invalid section registration");
            }
            {
                std::lock_guard lock(self.owned_mutex);
                self.owned_sections.insert(handle);
            }
            *out_handle = handle;
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL UnregisterSection(void* context, PulseSidebarSectionHandle section) noexcept {
        return GuardUi(context, "unregister_section", [&](State& self) -> PulseStatus {
            bool removed_owned = false;
            {
                std::lock_guard lock(self.owned_mutex);
                removed_owned = self.owned_sections.erase(section) != 0;
            }
            if (!removed_owned) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "unregister_section", "", "section",
                                 "unknown or unowned section handle");
            }
            self.registry->UnregisterSection(section);
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL UpsertItem(void* context, PulseSidebarSectionHandle section,
                                             const PulseSidebarItemDesc* desc) noexcept {
        return GuardUi(context, "upsert_item", [&](State& self) -> PulseStatus {
            if (!desc) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", "", "desc", "desc is required");
            }
            if (desc->size < sizeof(PulseSidebarItemDesc)) {
                return self.Fail(PULSE_ERROR_ABI, "upsert_item", "", "size",
                                 "desc.size is smaller than PulseSidebarItemDesc");
            }
            if (!self.OwnsSection(section)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", "", "section",
                                 "unknown or unowned section handle");
            }
            if (desc->reserved != 0) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", "", "reserved", "reserved must be 0");
            }
            const uint32_t allowed_flags = PULSE_SIDEBAR_ITEM_EXPANDABLE | PULSE_SIDEBAR_ITEM_EXPANDED;
            if ((desc->flags & ~allowed_flags) != 0u) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", "", "flags",
                                 "flags has undocumented bits");
            }
            const std::string id(View(desc->id));
            if (!ValidId(id)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", id, "id",
                                 "id must be 1..64 ASCII [A-Za-z0-9._-] bytes");
            }
            std::string parent_id;
            if (desc->parent_id.length > 0) {
                parent_id.assign(View(desc->parent_id));
                if (!ValidId(parent_id) || parent_id == id) {
                    return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", id, "parent_id",
                                     "parent_id must be a valid top-level item id distinct from id");
                }
                if (desc->flags != 0u || desc->on_toggle_expand != nullptr) {
                    return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", id, "flags",
                                     "child items (indent 1) cannot be expandable in a 2-level sidebar tree");
                }
            }
            if (desc->icon_tone > PULSE_SIDEBAR_TONE_DANGER) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", id, "icon_tone",
                                 "icon_tone must be one of PULSE_SIDEBAR_TONE_*");
            }
            if (desc->badge_tone > PULSE_SIDEBAR_TONE_DANGER) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", id, "badge_tone",
                                 "badge_tone must be one of PULSE_SIDEBAR_TONE_*");
            }
            std::wstring label;
            if (!ValidUtf8Text(desc->label, 96, true, label)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", id, "label",
                                 "label must be 1..96 valid UTF-8 bytes without control characters");
            }
            std::wstring detail;
            if (!ValidUtf8Text(desc->detail, 256, false, detail)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", id, "detail",
                                 "detail must be 0..256 valid UTF-8 bytes without control characters");
            }
            std::wstring badge;
            if (!ValidUtf8Text(desc->badge_text, 32, false, badge)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", id, "badge_text",
                                 "badge_text must be 0..32 valid UTF-8 bytes without control characters");
            }
            uint32_t icon_id = 0;
            const PulseStatus icon_st = self.ResolveOptionalIcon("upsert_item", id, desc->icon, icon_id);
            if (icon_st != PULSE_OK) return icon_st;

            std::wstring target_path;
            if (desc->action_kind == PULSE_SIDEBAR_ACTION_NONE) {
                if (desc->target_path.length != 0 || desc->on_activate != nullptr) {
                    return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", id, "action_kind",
                                     "ACTION_NONE must not set target_path or on_activate");
                }
            } else if (desc->action_kind == PULSE_SIDEBAR_ACTION_NAVIGATE) {
                if (desc->on_activate != nullptr) {
                    return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", id, "on_activate",
                                     "ACTION_NAVIGATE must not set on_activate");
                }
                if (!ValidUtf8Text(desc->target_path, 4096, true, target_path) ||
                    !sidebar::IsAllowedNavigationPath(target_path)) {
                    return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", id, "target_path",
                                     "target_path must be a local absolute path, valid pulse:vfs: URI, or pulse:this-pc");
                }
            } else if (desc->action_kind == PULSE_SIDEBAR_ACTION_COMMAND) {
                if (desc->target_path.length != 0) {
                    return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", id, "target_path",
                                     "ACTION_COMMAND must not set target_path");
                }
                if (!desc->on_activate) {
                    return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", id, "on_activate",
                                     "ACTION_COMMAND requires a non-null on_activate callback");
                }
            } else {
                return self.Fail(PULSE_ERROR_ARGUMENT, "upsert_item", id, "action_kind",
                                 "action_kind must be one of PULSE_SIDEBAR_ACTION_*");
            }

            sidebar::ItemRegistration reg;
            reg.id = id;
            reg.parent_id = std::move(parent_id);
            reg.label = std::move(label);
            reg.detail = std::move(detail);
            reg.badge = std::move(badge);
            reg.badge_tone = desc->badge_tone;
            reg.icon_id = icon_id;
            reg.icon_tone = desc->icon_tone;
            reg.action_kind = desc->action_kind;
            reg.target_path = std::move(target_path);
            reg.expandable = (desc->flags & PULSE_SIDEBAR_ITEM_EXPANDABLE) != 0u;
            reg.expanded = (desc->flags & PULSE_SIDEBAR_ITEM_EXPANDED) != 0u;

            std::weak_ptr<State> weak = self.weak_from_this();
            if (desc->on_activate) {
                const auto fn = desc->on_activate;
                void* const user = desc->user;
                reg.on_activate = [weak, fn, user, section, stable_id = id]() {
                    const auto locked = weak.lock();
                    if (!locked || !locked->ValidUiThread() || !locked->OwnsSection(section)) return;
                    const ActiveCallGuard guard(locked->active_calls);
                    const PulseStringView view{stable_id.data(), static_cast<uint32_t>(stable_id.size())};
                    try { fn(user, section, view); } catch (...) {}
                };
            }
            if (desc->on_toggle_expand) {
                const auto fn = desc->on_toggle_expand;
                void* const user = desc->user;
                reg.on_toggle_expand = [weak, fn, user, section, stable_id = id](bool expanded) {
                    const auto locked = weak.lock();
                    if (!locked || !locked->ValidUiThread() || !locked->OwnsSection(section)) return;
                    const ActiveCallGuard guard(locked->active_calls);
                    const PulseStringView view{stable_id.data(), static_cast<uint32_t>(stable_id.size())};
                    try { fn(user, section, view, expanded ? 1u : 0u); } catch (...) {}
                };
            }

            const PulseStatus st = self.registry->UpsertItem(section, std::move(reg));
            if (st != PULSE_OK) {
                return self.Fail(st, "upsert_item", id,
                                 st == PULSE_ERROR_ARGUMENT ? "parent_id" : "",
                                 st == PULSE_ERROR_ARGUMENT
                                     ? "parent_id not found or exceeds max 2-level tree depth"
                                     : "section item limit (32) reached or cannot reparent node with children");
            }
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL RemoveItem(void* context, PulseSidebarSectionHandle section,
                                             PulseStringView item_id) noexcept {
        return GuardUi(context, "remove_item", [&](State& self) -> PulseStatus {
            if (!self.OwnsSection(section)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "remove_item", "", "section",
                                 "unknown or unowned section handle");
            }
            const std::string id(View(item_id));
            if (!ValidId(id)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "remove_item", id, "item_id",
                                 "item_id must be 1..64 ASCII [A-Za-z0-9._-] bytes");
            }
            if (!self.registry->RemoveItem(section, id)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "remove_item", id, "item_id",
                                 "item not found in section");
            }
            return PULSE_OK;
        });
    }

    // Any-thread safe badge updater.
    static PulseStatus PULSE_CALL SetItemBadge(void* context, PulseSidebarSectionHandle section,
                                               PulseStringView item_id, PulseStringView badge_text,
                                               uint32_t badge_tone) noexcept {
        if (!context) return PULSE_ERROR_ARGUMENT;
        try {
            auto self = static_cast<State*>(context)->shared_from_this();
            if (self->closed.load(std::memory_order_acquire)) return PULSE_ERROR_STATE;
            if (self->OnUiThread() && self->alive && !self->alive()) return PULSE_ERROR_STATE;

            if (badge_tone > PULSE_SIDEBAR_TONE_DANGER) {
                return self->Fail(PULSE_ERROR_ARGUMENT, "set_item_badge", "", "badge_tone",
                                  "badge_tone must be one of PULSE_SIDEBAR_TONE_*");
            }
            const std::string id(View(item_id));
            if (!ValidId(id)) {
                return self->Fail(PULSE_ERROR_ARGUMENT, "set_item_badge", id, "item_id",
                                  "item_id must be 1..64 ASCII [A-Za-z0-9._-] bytes");
            }
            std::wstring badge_wide;
            if (!ValidUtf8Text(badge_text, 32, false, badge_wide)) {
                return self->Fail(PULSE_ERROR_ARGUMENT, "set_item_badge", id, "badge_text",
                                  "badge_text must be 0..32 valid UTF-8 bytes without control characters");
            }
            {
                std::lock_guard lock(self->owned_mutex);
                if (self->closed.load(std::memory_order_acquire)) return PULSE_ERROR_STATE;
                if (!self->owned_sections.contains(section)) {
                    return self->Fail(PULSE_ERROR_ARGUMENT, "set_item_badge", id, "section",
                                      "unknown or unowned section handle");
                }
            }
            const PulseStatus st = self->registry->SetItemBadge(section, id, std::move(badge_wide), badge_tone);
            if (st != PULSE_OK) {
                return self->Fail(st, "set_item_badge", id, "item_id",
                                  st == PULSE_ERROR_STATE ? "section is no longer registered"
                                                          : "item not found in section");
            }
            self->NotifyWake();
            return PULSE_OK;
        } catch (...) {
            return PULSE_ERROR_STATE;
        }
    }
};

SidebarAdapter::SidebarAdapter(std::string package_id, std::function<bool()> alive,
                               std::shared_ptr<DiagnosticsSink> diagnostics,
                               std::function<void()> wake, sidebar::Registry* registry,
                               uintptr_t window_key)
    : state_(std::make_shared<State>(std::move(package_id), std::move(alive), std::move(diagnostics),
                                     std::move(wake), registry, window_key)) {}

SidebarAdapter::SidebarAdapter(const void* owner_hwnd, std::string package_id,
                               std::function<bool()> alive,
                               std::shared_ptr<DiagnosticsSink> diagnostics,
                               std::function<void()> wake, sidebar::Registry* registry)
    : SidebarAdapter(std::move(package_id), std::move(alive), std::move(diagnostics),
                     std::move(wake), registry, sidebar::WindowKeyFromHandle(owner_hwnd)) {}

SidebarAdapter::~SidebarAdapter() { Close(); }

void SidebarAdapter::SetDiagnostics(std::shared_ptr<DiagnosticsSink> sink) {
    if (!state_) return;
    std::lock_guard lock(state_->diagnostics_mutex);
    state_->diagnostics = std::move(sink);
}

PulseStatus SidebarAdapter::Query(uint32_t version, void* out, uint32_t size) const noexcept {
    try {
        if (!state_ || !state_->ValidUiThread()) return PULSE_ERROR_STATE;
        if (version != PULSE_SIDEBAR_VERSION_1) return PULSE_ERROR_ABI;
        if (!out || size < sizeof(PulseSidebarV1)) return PULSE_ERROR_ARGUMENT;
        const PulseSidebarV1 table{
            sizeof(PulseSidebarV1),
            PULSE_SIDEBAR_VERSION_1,
            state_.get(),
            State::RegisterSection,
            State::UnregisterSection,
            State::UpsertItem,
            State::RemoveItem,
            State::SetItemBadge,
        };
        std::memcpy(out, &table, sizeof(table));
        return PULSE_OK;
    } catch (...) {
        return PULSE_ERROR_STATE;
    }
}

void SidebarAdapter::Close() noexcept {
    if (!state_ || !state_->OnUiThread()) return;
    if (state_->closed.exchange(true, std::memory_order_acq_rel)) return;
    {
        std::lock_guard lock(state_->owned_mutex);
        state_->owned_sections.clear();
    }
    try {
        state_->registry->RemoveOwner(state_->owner_key);
    } catch (...) {}
}

bool SidebarAdapter::CallbackActive() const noexcept {
    return state_ && state_->active_calls.load(std::memory_order_acquire) > 0;
}

} // namespace pulse::extensions::native
