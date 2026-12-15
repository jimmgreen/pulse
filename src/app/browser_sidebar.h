#pragma once

#include "../ui/ui_view_model.h"
#include "../ui/drive_capacity.h"

namespace pulse::app {
struct SidebarModel;
class PlacesCatalog;

// A collapsed rail needs a name promptly. A labelled row only needs the
// full path when the user has paused over it.
inline constexpr unsigned SidebarPathTooltipDelayMs(bool rail) { return rail ? 150u : 600u; }

// Canonical navigation rows. The main window adds live actions and virtual
// roots. A picker receives only the supported paths through its places feed.
struct BrowserSidebar {
    ui::SidebarGroup access, cloud, networks;
    size_t first_pin = static_cast<size_t>(-1);
};

BrowserSidebar BuildBrowserSidebar(const SidebarModel& sidebar, const PlacesCatalog* places,
                                   uint32_t quick_access_hidden_mask, bool include_library_rows = false);

// Worker only. Preserve mapped and removable roots without probing their media.
std::vector<ui::SidebarItem> PickerSidebarDrives();

inline void ApplyDriveCapacity(auto& item, uint64_t available, uint64_t total) {
    const uint64_t free = (std::min)(available, total);
    item.detail = ui::DriveSidebarDetail(free, total);
    if (total == 0) return;
    item.used_ratio = static_cast<float>(static_cast<double>(total - free) / static_cast<double>(total));
    item.free_bytes = free;
    item.total_bytes = total;
    item.danger = ui::CapacityLevelFor(item.used_ratio, free) == ui::CapacityLevel::Critical;
}

} // namespace pulse::app
