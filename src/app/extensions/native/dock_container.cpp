#include "dock_container.h"

#include <algorithm>
#include <utility>

namespace pulse::extensions::native {

DockContainer& DockContainer::Instance() {
    static DockContainer instance;
    return instance;
}

void DockContainer::NotifyChanged(uintptr_t owner) {
    if (!changed_) return;
    const auto cb = changed_;
    try { cb(owner); } catch (...) {}
}

void DockContainer::SetLegacySidebar(uintptr_t owner, bool occupied) {
    if (owner == 0) return;
    if (occupied) legacy_owners_.insert(owner);
    else legacy_owners_.erase(owner);
}

bool DockContainer::HasLegacySidebar(uintptr_t owner) const {
    return owner != 0 && legacy_owners_.contains(owner);
}

bool DockContainer::CanDock(uintptr_t owner, uint64_t panel_id) const {
    if (owner == 0 || legacy_owners_.contains(owner)) return false;
    const auto it = owners_.find(owner);
    if (it == owners_.end()) return true;
    const auto& panels = it->second.panels;
    if (panel_id != 0 && std::any_of(panels.begin(), panels.end(),
            [panel_id](const DockPanelEntry& e) { return e.panel_id == panel_id; })) {
        return true;
    }
    return panels.size() < kMaxPanelsPerOwner;
}

bool DockContainer::Occupied(uintptr_t owner) const {
    const auto it = owners_.find(owner);
    return it != owners_.end() && !it->second.panels.empty();
}

size_t DockContainer::PanelCount(uintptr_t owner) const {
    const auto it = owners_.find(owner);
    return it != owners_.end() ? it->second.panels.size() : 0;
}

bool DockContainer::Contains(uintptr_t owner, uint64_t panel_id) const {
    if (panel_id == 0) return false;
    const auto it = owners_.find(owner);
    if (it == owners_.end()) return false;
    return std::any_of(it->second.panels.begin(), it->second.panels.end(),
        [panel_id](const DockPanelEntry& e) { return e.panel_id == panel_id; });
}

bool DockContainer::IsActive(uintptr_t owner, uint64_t panel_id) const {
    if (panel_id == 0) return false;
    const auto it = owners_.find(owner);
    if (it == owners_.end()) return false;
    const auto& st = it->second;
    if (st.active_index < 0 || static_cast<size_t>(st.active_index) >= st.panels.size()) return false;
    return st.panels[static_cast<size_t>(st.active_index)].panel_id == panel_id;
}

uint64_t DockContainer::ActivePanelId(uintptr_t owner) const {
    const auto it = owners_.find(owner);
    if (it == owners_.end()) return 0;
    const auto& st = it->second;
    if (st.active_index < 0 || static_cast<size_t>(st.active_index) >= st.panels.size()) return 0;
    return st.panels[static_cast<size_t>(st.active_index)].panel_id;
}

int DockContainer::ActiveDockOverride(uintptr_t owner) const {
    const auto it = owners_.find(owner);
    if (it == owners_.end()) return -1;
    const auto& st = it->second;
    if (st.active_index < 0 || static_cast<size_t>(st.active_index) >= st.panels.size()) return -1;
    return st.panels[static_cast<size_t>(st.active_index)].dock_override;
}

bool DockContainer::DockOrActivate(uintptr_t owner, DockPanelEntry entry, bool dispatch_mount) {
    if (owner == 0 || entry.panel_id == 0 || legacy_owners_.contains(owner)) return false;

    auto& st = owners_[owner];
    const uint64_t target_id = entry.panel_id;
    const auto existing = std::find_if(st.panels.begin(), st.panels.end(),
        [target_id](const DockPanelEntry& e) { return e.panel_id == target_id; });

    std::function<void()> deactivate_cb;
    size_t target_index = 0;

    if (existing != st.panels.end()) {
        target_index = static_cast<size_t>(existing - st.panels.begin());
        if (st.active_index >= 0 && static_cast<size_t>(st.active_index) < st.panels.size() &&
            static_cast<size_t>(st.active_index) != target_index) {
            deactivate_cb = st.panels[static_cast<size_t>(st.active_index)].callbacks.on_deactivate;
        }
        *existing = std::move(entry);
    } else {
        if (st.panels.size() >= kMaxPanelsPerOwner) {
            if (st.panels.empty()) owners_.erase(owner);
            return false;
        }
        if (st.active_index >= 0 && static_cast<size_t>(st.active_index) < st.panels.size()) {
            deactivate_cb = st.panels[static_cast<size_t>(st.active_index)].callbacks.on_deactivate;
        }
        target_index = st.panels.size();
        st.panels.push_back(std::move(entry));
    }

    st.active_index = static_cast<int>(target_index);
    const bool hosted = st.panels.size() >= 2;
    const int ov = st.panels[target_index].dock_override;
    auto host_cb = st.panels[target_index].callbacks.on_host_visibility;
    auto activate_cb = st.panels[target_index].callbacks.on_activate;
    ++st.revision;
    ++global_revision_;

    if (deactivate_cb) {
        try { deactivate_cb(); } catch (...) {}
    }
    if (IsActive(owner, target_id)) {
        if (host_cb) {
            try { host_cb(true, ov); } catch (...) {}
        }
        if (IsActive(owner, target_id) && activate_cb) {
            try { activate_cb(hosted, dispatch_mount); } catch (...) {}
        }
    }
    NotifyChanged(owner);
    return true;
}

bool DockContainer::Remove(uintptr_t owner, uint64_t panel_id, bool keep_host_visible) {
    if (owner == 0 || panel_id == 0) return false;
    const auto it = owners_.find(owner);
    if (it == owners_.end()) return false;

    auto& st = it->second;
    const auto found = std::find_if(st.panels.begin(), st.panels.end(),
        [panel_id](const DockPanelEntry& e) { return e.panel_id == panel_id; });
    if (found == st.panels.end()) return false;

    const size_t removed_idx = static_cast<size_t>(found - st.panels.begin());
    const bool was_active = (static_cast<int>(removed_idx) == st.active_index);
    const bool was_multi = (st.panels.size() >= 2);
    auto removed_host_cb = found->callbacks.on_host_visibility;

    st.panels.erase(found);

    if (st.panels.empty()) {
        owners_.erase(it);
        ++global_revision_;
        if (!keep_host_visible && removed_host_cb) {
            try { removed_host_cb(false, -1); } catch (...) {}
        }
        NotifyChanged(owner);
        return true;
    }

    const bool now_multi = (st.panels.size() >= 2);
    if (was_active) {
        // Activate adjacent panel: prefer the panel that slid into removed_idx, else the left neighbor.
        const size_t next_idx = removed_idx < st.panels.size() ? removed_idx : (st.panels.size() - 1);
        st.active_index = static_cast<int>(next_idx);
        const uint64_t next_id = st.panels[next_idx].panel_id;
        const int next_ov = st.panels[next_idx].dock_override;
        auto next_host_cb = st.panels[next_idx].callbacks.on_host_visibility;
        auto next_activate_cb = st.panels[next_idx].callbacks.on_activate;
        ++st.revision;
        ++global_revision_;

        if (next_host_cb) {
            try { next_host_cb(true, next_ov); } catch (...) {}
        } else if (removed_host_cb) {
            try { removed_host_cb(true, next_ov); } catch (...) {}
        }
        if (IsActive(owner, next_id) && next_activate_cb) {
            try { next_activate_cb(now_multi, true); } catch (...) {}
        }
        NotifyChanged(owner);
        return true;
    }

    // Background tab removed: adjust active_index to keep the same panel active.
    if (static_cast<int>(removed_idx) < st.active_index) {
        --st.active_index;
    }
    ++st.revision;
    ++global_revision_;

    if (was_multi != now_multi && st.active_index >= 0 &&
        static_cast<size_t>(st.active_index) < st.panels.size()) {
        const size_t active_idx = static_cast<size_t>(st.active_index);
        const uint64_t active_id = st.panels[active_idx].panel_id;
        const int active_ov = st.panels[active_idx].dock_override;
        auto active_host_cb = st.panels[active_idx].callbacks.on_host_visibility;
        auto active_layout_cb = st.panels[active_idx].callbacks.on_layout_changed;

        if (active_host_cb) {
            try { active_host_cb(true, active_ov); } catch (...) {}
        }
        if (IsActive(owner, active_id) && active_layout_cb) {
            try { active_layout_cb(now_multi); } catch (...) {}
        }
    }
    NotifyChanged(owner);
    return true;
}

bool DockContainer::ActivateTab(uintptr_t owner, size_t index) {
    const auto it = owners_.find(owner);
    if (it == owners_.end() || index >= it->second.panels.size()) return false;
    auto& st = it->second;
    if (st.active_index == static_cast<int>(index)) return true;

    std::function<void()> deactivate_cb;
    if (st.active_index >= 0 && static_cast<size_t>(st.active_index) < st.panels.size()) {
        deactivate_cb = st.panels[static_cast<size_t>(st.active_index)].callbacks.on_deactivate;
    }
    st.active_index = static_cast<int>(index);
    const uint64_t target_id = st.panels[index].panel_id;
    const bool hosted = st.panels.size() >= 2;
    const int ov = st.panels[index].dock_override;
    auto host_cb = st.panels[index].callbacks.on_host_visibility;
    auto activate_cb = st.panels[index].callbacks.on_activate;
    ++st.revision;
    ++global_revision_;

    if (deactivate_cb) {
        try { deactivate_cb(); } catch (...) {}
    }
    if (IsActive(owner, target_id)) {
        if (host_cb) {
            try { host_cb(true, ov); } catch (...) {}
        }
        if (IsActive(owner, target_id) && activate_cb) {
            try { activate_cb(hosted, true); } catch (...) {}
        }
    }
    NotifyChanged(owner);
    return true;
}

bool DockContainer::ActivatePanel(uintptr_t owner, uint64_t panel_id) {
    if (panel_id == 0) return false;
    const auto it = owners_.find(owner);
    if (it == owners_.end()) return false;
    const auto& panels = it->second.panels;
    const auto found = std::find_if(panels.begin(), panels.end(),
        [panel_id](const DockPanelEntry& e) { return e.panel_id == panel_id; });
    if (found == panels.end()) return false;
    return ActivateTab(owner, static_cast<size_t>(found - panels.begin()));
}

bool DockContainer::CloseTab(uintptr_t owner, size_t index) {
    uint64_t panel_id = 0;
    {
        const auto it = owners_.find(owner);
        if (it == owners_.end() || index >= it->second.panels.size()) return false;
        panel_id = it->second.panels[index].panel_id;
    }
    return ClosePanel(owner, panel_id);
}

bool DockContainer::ClosePanel(uintptr_t owner, uint64_t panel_id) {
    if (panel_id == 0) return false;
    std::function<void()> close_cb;
    {
        const auto it = owners_.find(owner);
        if (it == owners_.end()) return false;
        const auto& panels = it->second.panels;
        const auto found = std::find_if(panels.begin(), panels.end(),
            [panel_id](const DockPanelEntry& e) { return e.panel_id == panel_id; });
        if (found == panels.end()) return false;
        close_cb = found->callbacks.on_request_close;
    }
    if (close_cb) {
        try { close_cb(); } catch (...) {}
    }
    if (Contains(owner, panel_id)) Remove(owner, panel_id);
    return true;
}

bool DockContainer::UpdateTitle(uintptr_t owner, uint64_t panel_id, std::wstring title) {
    const auto it = owners_.find(owner);
    if (it == owners_.end()) return false;
    for (auto& panel : it->second.panels) {
        if (panel.panel_id != panel_id) continue;
        if (panel.title != title) {
            panel.title = std::move(title);
            ++it->second.revision;
            ++global_revision_;
            NotifyChanged(owner);
        }
        return true;
    }
    return false;
}

bool DockContainer::UpdateIcon(uintptr_t owner, uint64_t panel_id, uint32_t icon_id) {
    const auto it = owners_.find(owner);
    if (it == owners_.end()) return false;
    for (auto& panel : it->second.panels) {
        if (panel.panel_id != panel_id) continue;
        if (panel.icon_id != icon_id) {
            panel.icon_id = icon_id;
            ++it->second.revision;
            ++global_revision_;
            NotifyChanged(owner);
        }
        return true;
    }
    return false;
}

bool DockContainer::UpdateHostVisibilityCallback(uintptr_t owner, uint64_t panel_id,
                                                 std::function<void(bool, int)> on_host_visibility) {
    const auto it = owners_.find(owner);
    if (it == owners_.end()) return false;
    for (auto& panel : it->second.panels) {
        if (panel.panel_id != panel_id) continue;
        panel.callbacks.on_host_visibility = std::move(on_host_visibility);
        return true;
    }
    return false;
}

ui::ExtensionDockView DockContainer::View(uintptr_t owner) const {
    ui::ExtensionDockView view;
    const auto it = owners_.find(owner);
    if (it == owners_.end() || it->second.panels.empty()) return view;
    const auto& st = it->second;
    view.active_index = st.active_index;
    view.revision = st.revision;
    if (st.active_index >= 0 && static_cast<size_t>(st.active_index) < st.panels.size()) {
        view.dock_override = st.panels[static_cast<size_t>(st.active_index)].dock_override;
    }
    view.tabs.reserve(st.panels.size());
    for (size_t i = 0; i < st.panels.size(); ++i) {
        const auto& p = st.panels[i];
        ui::ExtensionDockTab tab;
        tab.panel_id = p.panel_id;
        tab.package_id = p.package_id;
        tab.title = p.title;
        tab.icon_id = p.icon_id;
        tab.placement = p.placement;
        tab.active = (static_cast<int>(i) == st.active_index);
        view.tabs.push_back(std::move(tab));
    }
    return view;
}

uint64_t DockContainer::Revision(uintptr_t owner) const {
    const auto it = owners_.find(owner);
    return it != owners_.end() ? it->second.revision : 0;
}

void DockContainer::ClearOwner(uintptr_t owner) {
    const bool erased = owners_.erase(owner) != 0;
    legacy_owners_.erase(owner);
    if (erased) {
        ++global_revision_;
        NotifyChanged(owner);
    }
}

void DockContainer::SetChangedCallback(std::function<void(uintptr_t owner)> changed) {
    changed_ = std::move(changed);
}

} // namespace pulse::extensions::native
