#pragma once
// Custom sidebar sections and two-level trees (pulse.sidebar V1).
// Windowless, thread-safe, and free of GUI DLL dependencies so both Pulse and
// pulse_plugin_harness can link it directly.

#include "../../../sdk/native/include/pulse/sidebar.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::extensions::sidebar {

inline constexpr size_t kMaxSectionsPerPackage = 2;
inline constexpr size_t kMaxItemsPerSection = 32;
inline constexpr size_t kMaxGlobalSections = 8;
inline constexpr int kExtensionSidebarSectionIdBase = 100;

inline constexpr bool IsExtensionSidebarSectionId(int section_id) noexcept {
    return section_id >= kExtensionSidebarSectionIdBase;
}

inline uintptr_t WindowKeyFromHandle(const void* hwnd) noexcept {
    return reinterpret_cast<uintptr_t>(hwnd);
}

// Navigation path allowlist for PULSE_SIDEBAR_ACTION_NAVIGATE:
// - Local absolute drive paths ("C:\...", "D:/...") without control chars,
//   illegal filename characters, secondary colons, or ".." traversal segments.
// - Valid "pulse:vfs:..." URIs (validated via vfs::ParseVfsPath).
// - Exact lowercase "pulse:this-pc".
// Rejects UNC paths, relative paths, device paths, and all other "pulse:" URIs.
bool IsAllowedNavigationPath(std::wstring_view path) noexcept;

struct SectionRegistration {
    uint64_t owner = 0;
    uintptr_t window_key = 0;
    std::string package_id;
    std::string id;
    std::wstring title;
    std::wstring rail_title;
    uint32_t icon_id = 0;
    uint32_t icon_tone = PULSE_SIDEBAR_TONE_DEFAULT;
    bool collapsed = false;
};

struct ItemRegistration {
    std::string id;
    std::string parent_id; // Empty for top-level (indent 0), else existing top-level item id (indent 1).
    std::wstring label;
    std::wstring detail;
    std::wstring badge;
    uint32_t badge_tone = PULSE_SIDEBAR_TONE_DEFAULT;
    uint32_t icon_id = 0;
    uint32_t icon_tone = PULSE_SIDEBAR_TONE_DEFAULT;
    uint32_t action_kind = PULSE_SIDEBAR_ACTION_NONE;
    std::wstring target_path;
    bool expandable = false;
    bool expanded = false;
    std::function<void()> on_activate;
    std::function<void(bool expanded)> on_toggle_expand;
};

// Flattened view of one visible item for app_model.cpp / ui_sidebar.cpp.
struct ItemView {
    uint64_t handle = 0;         // Unique item handle (stored in SidebarItem::extension_item_handle).
    uint64_t section_handle = 0;
    std::string id;
    std::string parent_id;
    std::wstring label;
    std::wstring detail;
    std::wstring badge;
    uint32_t badge_tone = PULSE_SIDEBAR_TONE_DEFAULT;
    uint32_t icon_id = 0;        // Resolved PulseIconId (0 = none).
    uint32_t icon_tone = PULSE_SIDEBAR_TONE_DEFAULT;
    uint32_t action_kind = PULSE_SIDEBAR_ACTION_NONE;
    std::wstring target_path;
    int indent = 0;              // 0 (root) or 1 (child).
    bool expandable = false;
    bool expanded = false;
};

// View of one custom plugin sidebar section (section_id = 100 + idx).
struct SectionView {
    int section_id = kExtensionSidebarSectionIdBase;
    uint64_t handle = 0;
    std::string package_id;
    std::string id;
    std::string stable_key;      // "<package_id>/<id>"
    std::wstring title;
    std::wstring rail_title;
    uint32_t icon_id = 0;
    uint32_t icon_tone = PULSE_SIDEBAR_TONE_DEFAULT;
    bool collapsed = false;
    std::vector<ItemView> items; // Visible two-level tree; children omitted while parent collapsed.
};

enum class ActivationKind : uint8_t {
    None = 0,
    Navigate = 1,
    Command = 2,
};

struct ActivationResult {
    ActivationKind kind = ActivationKind::None;
    std::wstring target_path;    // Non-empty when kind == Navigate.
};

class Registry {
public:
    static Registry& Instance();

    Registry() = default;
    ~Registry() = default;
    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;

    // Registers a custom section. Returns PULSE_ERROR_STATE on duplicate id,
    // per-package limit (2), or global per-window limit (8).
    PulseStatus RegisterSection(SectionRegistration reg, uint64_t& out_handle);
    bool UnregisterSection(uint64_t section_handle);
    void RemoveOwner(uint64_t owner);

    // Inserts or updates an item in `section_handle` (max 32 items, max depth 2).
    PulseStatus UpsertItem(uint64_t section_handle, ItemRegistration reg);
    // Removes an item (and its direct children if it is a top-level item).
    bool RemoveItem(uint64_t section_handle, std::string_view item_id);
    // Any-thread safe badge update; bumps Revision() and invokes changed callback.
    PulseStatus SetItemBadge(uint64_t section_handle, std::string_view item_id,
                             std::wstring badge, uint32_t badge_tone);

    // Builds an immutable snapshot of sections visible in `window_key`
    // (window_key == 0 returns global sections; non-zero returns matching + global).
    // Assigns section_id = kExtensionSidebarSectionIdBase + idx (100..107).
    std::vector<SectionView> BuildSections(uintptr_t window_key = 0) const;

    // UI-thread click & expand dispatchers for app_input_press.cpp.
    ActivationResult ActivateItem(uint64_t item_handle);
    bool ToggleExpand(uint64_t item_handle);
    bool ToggleSectionCollapsed(uint64_t section_handle);
    bool SetSectionCollapsed(uint64_t section_handle, bool collapsed);
    bool ToggleSectionCollapsedBySectionId(uintptr_t window_key, int section_id);

    size_t SectionCount(uintptr_t window_key = 0) const;
    size_t ItemCount(uint64_t section_handle) const;
    bool HasSection(uint64_t section_handle) const;

    uint64_t Revision() const noexcept { return revision_.load(std::memory_order_acquire); }
    void SetChangedCallback(std::function<void()> changed);

private:
    struct ItemEntry {
        uint64_t handle = 0;
        std::string id;
        std::string parent_id;
        std::wstring label;
        std::wstring detail;
        std::wstring badge;
        uint32_t badge_tone = PULSE_SIDEBAR_TONE_DEFAULT;
        uint32_t icon_id = 0;
        uint32_t icon_tone = PULSE_SIDEBAR_TONE_DEFAULT;
        uint32_t action_kind = PULSE_SIDEBAR_ACTION_NONE;
        std::wstring target_path;
        bool expandable = false;
        bool expanded = false;
        std::function<void()> on_activate;
        std::function<void(bool expanded)> on_toggle_expand;
    };

    struct SectionEntry {
        uint64_t handle = 0;
        uint64_t owner = 0;
        uintptr_t window_key = 0;
        std::string package_id;
        std::string id;
        std::wstring title;
        std::wstring rail_title;
        uint32_t icon_id = 0;
        uint32_t icon_tone = PULSE_SIDEBAR_TONE_DEFAULT;
        bool collapsed = false;
        std::vector<ItemEntry> items;
    };

    static bool MatchesWindow(uintptr_t section_window, uintptr_t query_window) noexcept;
    size_t CountForWindowLocked(uintptr_t window_key) const noexcept;
    bool GlobalQuotaAllowsLocked(uintptr_t window_key) const noexcept;
    void NotifyChanged(std::function<void()> callback) noexcept;

    mutable std::mutex mutex_;
    std::vector<SectionEntry> sections_;
    uint64_t next_handle_ = 1;
    std::atomic<uint64_t> revision_{1};
    std::function<void()> changed_;
};

} // namespace pulse::extensions::sidebar
