#pragma once
// Multi-plugin coexisting extension dock container.
// Maintains up to ui::kMaxExtensionDockPanels (8) docked panels per owner window
// across SIDEBAR, SIDEBAR_RIGHT, and BOTTOM placements.
// Intentionally free of Win32/GUI DLL dependencies so headless tests can link it directly.

#include "../../../ui/extension_dock_types.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pulse::extensions::native {

inline uintptr_t DockOwnerKeyFromHandle(const void* hwnd) noexcept {
    return reinterpret_cast<uintptr_t>(hwnd);
}

struct DockPanelCallbacks {
    // Called when this panel becomes the active docked tab.
    // tab_strip_hosted is true when >= 2 panels share the dock (32 DIP Tab Strip shown).
    // dispatch_mount is true on host-initiated activation / fallback, false on synchronous
    // plugin mount.set() calls so mount events coalesce to the next SyncHost turn.
    std::function<void(bool tab_strip_hosted, bool dispatch_mount)> on_activate;

    // Called when another panel becomes active in the same owner's dock.
    // The panel should hide (SW_HIDE) while preserving HWND, control tree, state, and subscriptions.
    std::function<void()> on_deactivate;

    // Called when the panel stays active while tab-strip presence flips (e.g. 2 -> 1 panels).
    std::function<void(bool tab_strip_hosted)> on_layout_changed;

    // Called when the user clicks the tab's close button (×).
    std::function<void()> on_request_close;

    // Updates host dock visibility and dock-side override (-1 follow pref, 0 right, 1 bottom).
    std::function<void(bool visible, int dock_override)> on_host_visibility;
};

struct DockPanelEntry {
    uint64_t panel_id = 0;
    std::string package_id;
    std::wstring title;
    uint32_t icon_id = 0;
    uint32_t placement = 1; // PULSE_UI_MOUNT_SIDEBAR / SIDEBAR_RIGHT / BOTTOM.
    int dock_override = -1; // -1 follow user pref, 0 right, 1 bottom.
    DockPanelCallbacks callbacks;
};

class DockContainer {
public:
    static DockContainer& Instance();

    static constexpr size_t kMaxPanelsPerOwner = ui::kMaxExtensionDockPanels;

    DockContainer() = default;
    ~DockContainer() = default;
    DockContainer(const DockContainer&) = delete;
    DockContainer& operator=(const DockContainer&) = delete;

    // Legacy declared sidebar blocks native dock acquisition for the owner.
    void SetLegacySidebar(uintptr_t owner, bool occupied);
    bool HasLegacySidebar(uintptr_t owner) const;

    // True when `panel_id` can be docked in `owner` (no legacy sidebar, and either
    // already present in `owner` or fewer than kMaxPanelsPerOwner panels present).
    bool CanDock(uintptr_t owner, uint64_t panel_id) const;

    bool Occupied(uintptr_t owner) const;
    size_t PanelCount(uintptr_t owner) const;
    bool Contains(uintptr_t owner, uint64_t panel_id) const;
    bool IsActive(uintptr_t owner, uint64_t panel_id) const;
    uint64_t ActivePanelId(uintptr_t owner) const;
    int ActiveDockOverride(uintptr_t owner) const;

    // Adds a new docked panel or updates an existing one, making it active.
    bool DockOrActivate(uintptr_t owner, DockPanelEntry entry, bool dispatch_mount = false);

    // Removes a docked panel (close, move to WINDOW/WORKSPACE, or Stop).
    // Automatically activates an adjacent panel if the removed one was active;
    // hides the host dock once the panel count reaches zero.
    bool Remove(uintptr_t owner, uint64_t panel_id, bool keep_host_visible = false);

    // Host/user interactions from the Tab Strip (app_input_press.cpp / session.cpp).
    bool ActivateTab(uintptr_t owner, size_t index);
    bool ActivatePanel(uintptr_t owner, uint64_t panel_id);
    bool CloseTab(uintptr_t owner, size_t index);
    bool ClosePanel(uintptr_t owner, uint64_t panel_id);

    // Metadata updates for an already docked panel.
    bool UpdateTitle(uintptr_t owner, uint64_t panel_id, std::wstring title);
    bool UpdateIcon(uintptr_t owner, uint64_t panel_id, uint32_t icon_id);
    bool UpdateHostVisibilityCallback(uintptr_t owner, uint64_t panel_id,
                                      std::function<void(bool, int)> on_host_visibility);

    // View data for MainRenderer / WindowViewModel (tabs + active_index + dock_override).
    ui::ExtensionDockView View(uintptr_t owner) const;

    uint64_t Revision(uintptr_t owner) const;
    uint64_t GlobalRevision() const noexcept { return global_revision_; }

    // Drops all entries for an owner without invoking close callbacks (owner teardown).
    void ClearOwner(uintptr_t owner);

    void SetChangedCallback(std::function<void(uintptr_t owner)> changed);

private:
    struct OwnerState {
        std::vector<DockPanelEntry> panels;
        int active_index = -1;
        uint64_t revision = 0;
    };

    void NotifyChanged(uintptr_t owner);

    std::unordered_map<uintptr_t, OwnerState> owners_;
    std::unordered_set<uintptr_t> legacy_owners_;
    uint64_t global_revision_ = 0;
    std::function<void(uintptr_t)> changed_;
};

} // namespace pulse::extensions::native
