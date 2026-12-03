#include "sidebar_registry.h"
#include "vfs_path.h"

#include <algorithm>
#include <set>
#include <utility>

namespace pulse::extensions::sidebar {
namespace {

bool IsAsciiAlpha(wchar_t ch) noexcept {
    return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z');
}

bool IsPathSep(wchar_t ch) noexcept {
    return ch == L'\\' || ch == L'/';
}

} // namespace

bool IsAllowedNavigationPath(std::wstring_view path) noexcept {
    if (path.empty() || path.size() > 4096) return false;
    for (const wchar_t ch : path) {
        if (ch < 0x20 || ch == 0x7F) return false;
    }
    if (path == L"pulse:this-pc") return true;
    if (vfs::IsVfsPath(path)) return vfs::ParseVfsPath(path).has_value();

    // Local absolute drive path: "<Letter>:\..." or "<Letter>:/..."
    if (path.size() < 3 || !IsAsciiAlpha(path[0]) || path[1] != L':' || !IsPathSep(path[2])) {
        return false;
    }
    size_t seg_start = 3;
    for (size_t i = 3; i <= path.size(); ++i) {
        const bool end = (i == path.size());
        if (!end) {
            const wchar_t ch = path[i];
            if (ch == L':' || ch == L'<' || ch == L'>' || ch == L'"' ||
                ch == L'|' || ch == L'?' || ch == L'*') {
                return false;
            }
        }
        if (end || IsPathSep(path[i])) {
            const std::wstring_view seg = path.substr(seg_start, i - seg_start);
            if (seg == L"..") return false;
            seg_start = i + 1;
        }
    }
    return true;
}

Registry& Registry::Instance() {
    static Registry instance;
    return instance;
}

bool Registry::MatchesWindow(uintptr_t section_window, uintptr_t query_window) noexcept {
    if (query_window == 0) return section_window == 0;
    return section_window == query_window || section_window == 0;
}

size_t Registry::CountForWindowLocked(uintptr_t window_key) const noexcept {
    size_t count = 0;
    for (const auto& sec : sections_) {
        if (MatchesWindow(sec.window_key, window_key)) ++count;
    }
    return count;
}

bool Registry::GlobalQuotaAllowsLocked(uintptr_t window_key) const noexcept {
    if (window_key != 0) return CountForWindowLocked(window_key) < kMaxGlobalSections;
    if (CountForWindowLocked(0) >= kMaxGlobalSections) return false;
    // Adding a global section (window_key == 0) increases every window's visible count by 1.
    std::set<uintptr_t> distinct_windows;
    for (const auto& sec : sections_) {
        if (sec.window_key != 0) distinct_windows.insert(sec.window_key);
    }
    for (const uintptr_t win : distinct_windows) {
        if (CountForWindowLocked(win) >= kMaxGlobalSections) return false;
    }
    return true;
}

void Registry::NotifyChanged(std::function<void()> callback) noexcept {
    if (!callback) return;
    try { callback(); } catch (...) {}
}

PulseStatus Registry::RegisterSection(SectionRegistration reg, uint64_t& out_handle) {
    out_handle = 0;
    if (reg.package_id.empty() || reg.id.empty() || reg.title.empty()) return PULSE_ERROR_ARGUMENT;

    std::function<void()> changed_cb;
    {
        std::lock_guard lock(mutex_);
        size_t pkg_count = 0;
        for (const auto& sec : sections_) {
            if (sec.window_key == reg.window_key && sec.package_id == reg.package_id) {
                if (sec.id == reg.id) return PULSE_ERROR_STATE;
                ++pkg_count;
            }
        }
        if (pkg_count >= kMaxSectionsPerPackage) return PULSE_ERROR_STATE;
        if (!GlobalQuotaAllowsLocked(reg.window_key)) return PULSE_ERROR_STATE;

        SectionEntry entry;
        entry.handle = next_handle_++;
        entry.owner = reg.owner;
        entry.window_key = reg.window_key;
        entry.package_id = std::move(reg.package_id);
        entry.id = std::move(reg.id);
        entry.title = std::move(reg.title);
        entry.rail_title = std::move(reg.rail_title);
        entry.icon_id = reg.icon_id;
        entry.icon_tone = reg.icon_tone;
        entry.collapsed = reg.collapsed;
        out_handle = entry.handle;
        sections_.push_back(std::move(entry));
        revision_.fetch_add(1, std::memory_order_acq_rel);
        changed_cb = changed_;
    }
    NotifyChanged(std::move(changed_cb));
    return PULSE_OK;
}

bool Registry::UnregisterSection(uint64_t section_handle) {
    if (section_handle == 0) return false;
    std::function<void()> changed_cb;
    {
        std::lock_guard lock(mutex_);
        const auto it = std::find_if(sections_.begin(), sections_.end(),
            [section_handle](const SectionEntry& s) { return s.handle == section_handle; });
        if (it == sections_.end()) return false;
        sections_.erase(it);
        revision_.fetch_add(1, std::memory_order_acq_rel);
        changed_cb = changed_;
    }
    NotifyChanged(std::move(changed_cb));
    return true;
}

void Registry::RemoveOwner(uint64_t owner) {
    if (owner == 0) return;
    std::function<void()> changed_cb;
    {
        std::lock_guard lock(mutex_);
        const size_t removed = std::erase_if(sections_,
            [owner](const SectionEntry& s) { return s.owner == owner; });
        if (removed == 0) return;
        revision_.fetch_add(1, std::memory_order_acq_rel);
        changed_cb = changed_;
    }
    NotifyChanged(std::move(changed_cb));
}

PulseStatus Registry::UpsertItem(uint64_t section_handle, ItemRegistration reg) {
    if (section_handle == 0 || reg.id.empty() || reg.label.empty()) return PULSE_ERROR_ARGUMENT;
    if (!reg.parent_id.empty()) {
        if (reg.parent_id == reg.id) return PULSE_ERROR_ARGUMENT;
        if (reg.expandable || reg.expanded || reg.on_toggle_expand) return PULSE_ERROR_ARGUMENT;
    }

    std::function<void()> changed_cb;
    {
        std::lock_guard lock(mutex_);
        const auto sec_it = std::find_if(sections_.begin(), sections_.end(),
            [section_handle](const SectionEntry& s) { return s.handle == section_handle; });
        if (sec_it == sections_.end()) return PULSE_ERROR_STATE;

        auto& items = sec_it->items;
        if (!reg.parent_id.empty()) {
            const auto parent_it = std::find_if(items.begin(), items.end(),
                [&](const ItemEntry& item) { return item.id == reg.parent_id; });
            // Parent must exist and be top-level (max 2-level tree: indent 0/1).
            if (parent_it == items.end() || !parent_it->parent_id.empty()) {
                return PULSE_ERROR_ARGUMENT;
            }
        }

        const auto existing_it = std::find_if(items.begin(), items.end(),
            [&](const ItemEntry& item) { return item.id == reg.id; });
        if (existing_it != items.end()) {
            // Reparenting a root item that already has children would create depth 3.
            if (!reg.parent_id.empty() && existing_it->parent_id.empty()) {
                const bool has_children = std::any_of(items.begin(), items.end(),
                    [&](const ItemEntry& item) { return item.parent_id == reg.id; });
                if (has_children) return PULSE_ERROR_STATE;
            }
            existing_it->parent_id = std::move(reg.parent_id);
            existing_it->label = std::move(reg.label);
            existing_it->detail = std::move(reg.detail);
            existing_it->badge = std::move(reg.badge);
            existing_it->badge_tone = reg.badge_tone;
            existing_it->icon_id = reg.icon_id;
            existing_it->icon_tone = reg.icon_tone;
            existing_it->action_kind = reg.action_kind;
            existing_it->target_path = std::move(reg.target_path);
            existing_it->expandable = reg.expandable;
            existing_it->expanded = reg.expanded;
            existing_it->on_activate = std::move(reg.on_activate);
            existing_it->on_toggle_expand = std::move(reg.on_toggle_expand);
        } else {
            if (items.size() >= kMaxItemsPerSection) return PULSE_ERROR_STATE;
            ItemEntry entry;
            entry.handle = next_handle_++;
            entry.id = std::move(reg.id);
            entry.parent_id = std::move(reg.parent_id);
            entry.label = std::move(reg.label);
            entry.detail = std::move(reg.detail);
            entry.badge = std::move(reg.badge);
            entry.badge_tone = reg.badge_tone;
            entry.icon_id = reg.icon_id;
            entry.icon_tone = reg.icon_tone;
            entry.action_kind = reg.action_kind;
            entry.target_path = std::move(reg.target_path);
            entry.expandable = reg.expandable;
            entry.expanded = reg.expanded;
            entry.on_activate = std::move(reg.on_activate);
            entry.on_toggle_expand = std::move(reg.on_toggle_expand);
            items.push_back(std::move(entry));
        }

        revision_.fetch_add(1, std::memory_order_acq_rel);
        changed_cb = changed_;
    }
    NotifyChanged(std::move(changed_cb));
    return PULSE_OK;
}

bool Registry::RemoveItem(uint64_t section_handle, std::string_view item_id) {
    if (section_handle == 0 || item_id.empty()) return false;
    std::function<void()> changed_cb;
    {
        std::lock_guard lock(mutex_);
        const auto sec_it = std::find_if(sections_.begin(), sections_.end(),
            [section_handle](const SectionEntry& s) { return s.handle == section_handle; });
        if (sec_it == sections_.end()) return false;

        auto& items = sec_it->items;
        const auto it = std::find_if(items.begin(), items.end(),
            [item_id](const ItemEntry& item) { return item.id == item_id; });
        if (it == items.end()) return false;

        const bool was_root = it->parent_id.empty();
        const std::string removed_id = it->id;
        items.erase(it);
        if (was_root) {
            std::erase_if(items, [&](const ItemEntry& child) { return child.parent_id == removed_id; });
        }
        revision_.fetch_add(1, std::memory_order_acq_rel);
        changed_cb = changed_;
    }
    NotifyChanged(std::move(changed_cb));
    return true;
}

PulseStatus Registry::SetItemBadge(uint64_t section_handle, std::string_view item_id,
                                   std::wstring badge, uint32_t badge_tone) {
    if (section_handle == 0 || item_id.empty() || badge_tone > PULSE_SIDEBAR_TONE_DANGER) {
        return PULSE_ERROR_ARGUMENT;
    }
    std::function<void()> changed_cb;
    {
        std::lock_guard lock(mutex_);
        const auto sec_it = std::find_if(sections_.begin(), sections_.end(),
            [section_handle](const SectionEntry& s) { return s.handle == section_handle; });
        if (sec_it == sections_.end()) return PULSE_ERROR_STATE;

        const auto item_it = std::find_if(sec_it->items.begin(), sec_it->items.end(),
            [item_id](const ItemEntry& item) { return item.id == item_id; });
        if (item_it == sec_it->items.end()) return PULSE_ERROR_ARGUMENT;

        item_it->badge = std::move(badge);
        item_it->badge_tone = badge_tone;
        revision_.fetch_add(1, std::memory_order_acq_rel);
        changed_cb = changed_;
    }
    NotifyChanged(std::move(changed_cb));
    return PULSE_OK;
}

std::vector<SectionView> Registry::BuildSections(uintptr_t window_key) const {
    std::vector<SectionView> out;
    std::lock_guard lock(mutex_);
    for (const auto& sec : sections_) {
        if (!MatchesWindow(sec.window_key, window_key)) continue;
        if (out.size() >= kMaxGlobalSections) break;

        SectionView view;
        view.section_id = kExtensionSidebarSectionIdBase + static_cast<int>(out.size());
        view.handle = sec.handle;
        view.package_id = sec.package_id;
        view.id = sec.id;
        view.stable_key = sec.package_id + "/" + sec.id;
        view.title = sec.title;
        view.rail_title = sec.rail_title;
        view.icon_id = sec.icon_id;
        view.icon_tone = sec.icon_tone;
        view.collapsed = sec.collapsed;

        for (const auto& root : sec.items) {
            if (!root.parent_id.empty()) continue;
            const bool has_children = std::any_of(sec.items.begin(), sec.items.end(),
                [&](const ItemEntry& c) { return c.parent_id == root.id; });

            ItemView rv;
            rv.handle = root.handle;
            rv.section_handle = sec.handle;
            rv.id = root.id;
            rv.label = root.label;
            rv.detail = root.detail;
            rv.badge = root.badge;
            rv.badge_tone = root.badge_tone;
            rv.icon_id = root.icon_id;
            rv.icon_tone = root.icon_tone;
            rv.action_kind = root.action_kind;
            rv.target_path = root.target_path;
            rv.indent = 0;
            rv.expandable = root.expandable || has_children;
            rv.expanded = root.expanded;
            view.items.push_back(std::move(rv));

            if (root.expanded && has_children) {
                for (const auto& child : sec.items) {
                    if (child.parent_id != root.id) continue;
                    ItemView cv;
                    cv.handle = child.handle;
                    cv.section_handle = sec.handle;
                    cv.id = child.id;
                    cv.parent_id = child.parent_id;
                    cv.label = child.label;
                    cv.detail = child.detail;
                    cv.badge = child.badge;
                    cv.badge_tone = child.badge_tone;
                    cv.icon_id = child.icon_id;
                    cv.icon_tone = child.icon_tone;
                    cv.action_kind = child.action_kind;
                    cv.target_path = child.target_path;
                    cv.indent = 1;
                    cv.expandable = false;
                    cv.expanded = false;
                    view.items.push_back(std::move(cv));
                }
            }
        }
        out.push_back(std::move(view));
    }
    return out;
}

ActivationResult Registry::ActivateItem(uint64_t item_handle) {
    if (item_handle == 0) return {};
    ActivationResult result;
    std::function<void()> callback;
    {
        std::lock_guard lock(mutex_);
        for (const auto& sec : sections_) {
            for (const auto& item : sec.items) {
                if (item.handle != item_handle) continue;
                if (item.action_kind == PULSE_SIDEBAR_ACTION_NAVIGATE && !item.target_path.empty()) {
                    result.kind = ActivationKind::Navigate;
                    result.target_path = item.target_path;
                } else if (item.action_kind == PULSE_SIDEBAR_ACTION_COMMAND && item.on_activate) {
                    result.kind = ActivationKind::Command;
                    callback = item.on_activate;
                }
                break;
            }
            if (result.kind != ActivationKind::None) break;
        }
    }
    if (callback) {
        try { callback(); } catch (...) {}
    }
    return result;
}

bool Registry::ToggleExpand(uint64_t item_handle) {
    if (item_handle == 0) return false;
    bool new_expanded = false;
    std::function<void(bool)> toggle_cb;
    std::function<void()> changed_cb;
    {
        std::lock_guard lock(mutex_);
        bool found = false;
        for (auto& sec : sections_) {
            for (auto& item : sec.items) {
                if (item.handle != item_handle) continue;
                if (!item.parent_id.empty()) return false;
                const bool has_children = std::any_of(sec.items.begin(), sec.items.end(),
                    [&](const ItemEntry& c) { return c.parent_id == item.id; });
                if (!item.expandable && !has_children) return false;
                item.expanded = !item.expanded;
                new_expanded = item.expanded;
                toggle_cb = item.on_toggle_expand;
                revision_.fetch_add(1, std::memory_order_acq_rel);
                changed_cb = changed_;
                found = true;
                break;
            }
            if (found) break;
        }
        if (!found) return false;
    }
    NotifyChanged(std::move(changed_cb));
    if (toggle_cb) {
        try { toggle_cb(new_expanded); } catch (...) {}
    }
    return true;
}

bool Registry::ToggleSectionCollapsed(uint64_t section_handle) {
    if (section_handle == 0) return false;
    std::function<void()> changed_cb;
    {
        std::lock_guard lock(mutex_);
        const auto it = std::find_if(sections_.begin(), sections_.end(),
            [section_handle](const SectionEntry& s) { return s.handle == section_handle; });
        if (it == sections_.end()) return false;
        it->collapsed = !it->collapsed;
        revision_.fetch_add(1, std::memory_order_acq_rel);
        changed_cb = changed_;
    }
    NotifyChanged(std::move(changed_cb));
    return true;
}

bool Registry::SetSectionCollapsed(uint64_t section_handle, bool collapsed) {
    if (section_handle == 0) return false;
    std::function<void()> changed_cb;
    {
        std::lock_guard lock(mutex_);
        const auto it = std::find_if(sections_.begin(), sections_.end(),
            [section_handle](const SectionEntry& s) { return s.handle == section_handle; });
        if (it == sections_.end()) return false;
        if (it->collapsed != collapsed) {
            it->collapsed = collapsed;
            revision_.fetch_add(1, std::memory_order_acq_rel);
            changed_cb = changed_;
        }
    }
    NotifyChanged(std::move(changed_cb));
    return true;
}

bool Registry::ToggleSectionCollapsedBySectionId(uintptr_t window_key, int section_id) {
    if (!IsExtensionSidebarSectionId(section_id)) return false;
    const size_t target_idx = static_cast<size_t>(section_id - kExtensionSidebarSectionIdBase);
    if (target_idx >= kMaxGlobalSections) return false;

    std::function<void()> changed_cb;
    {
        std::lock_guard lock(mutex_);
        size_t seen = 0;
        bool toggled = false;
        for (auto& sec : sections_) {
            if (!MatchesWindow(sec.window_key, window_key)) continue;
            if (seen == target_idx) {
                sec.collapsed = !sec.collapsed;
                revision_.fetch_add(1, std::memory_order_acq_rel);
                changed_cb = changed_;
                toggled = true;
                break;
            }
            ++seen;
        }
        if (!toggled) return false;
    }
    NotifyChanged(std::move(changed_cb));
    return true;
}

size_t Registry::SectionCount(uintptr_t window_key) const {
    std::lock_guard lock(mutex_);
    return CountForWindowLocked(window_key);
}

size_t Registry::ItemCount(uint64_t section_handle) const {
    std::lock_guard lock(mutex_);
    const auto it = std::find_if(sections_.begin(), sections_.end(),
        [section_handle](const SectionEntry& s) { return s.handle == section_handle; });
    return it != sections_.end() ? it->items.size() : 0;
}

bool Registry::HasSection(uint64_t section_handle) const {
    std::lock_guard lock(mutex_);
    return std::any_of(sections_.begin(), sections_.end(),
        [section_handle](const SectionEntry& s) { return s.handle == section_handle; });
}

void Registry::SetChangedCallback(std::function<void()> changed) {
    std::lock_guard lock(mutex_);
    changed_ = std::move(changed);
}

} // namespace pulse::extensions::sidebar
