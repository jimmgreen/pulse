// extension_columns_ui.h - extension columns and icon badges (pulse.columns)
// in the file list: which providers a pane shows, their user widths, and the
// column-menu rows that hide or show them.
#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace pulse {
struct AppState;
namespace ui {
struct FluentMenuItem;
struct SidebarGroup;
struct SidebarItem;
}

namespace app {

// Hooks the pane decorator, sort/group sources and VFS sidebar appender; call once at startup.
void InstallExtensionColumns();

// AppPrefs: "<package>/<id>" keys of hidden providers, "<key>|<dip>" widths.
void SetExtensionColumnPrefs(const std::vector<std::wstring>& hidden, const std::vector<std::wstring>& widths);
std::vector<std::wstring> ExtensionColumnWidthPrefs();
// A drag resized a column (DIP; 0 = back to the extension's width).
void SetExtensionColumnWidth(const std::wstring& key, float dip);

// Registry::Revision(): moves when values arrive or providers change.
uint64_t ExtensionColumnsRevision();
// VfsRegistry::Revision(): moves when VFS mounts are registered or unregistered.
uint64_t ExtensionVfsRevision();

// Hooks defined in app_model.cpp so standalone model tests do not need to link
// column_registry.cpp or vfs_registry.cpp; registered by InstallExtensionColumns().
using VfsSidebarAppender = void (*)(std::vector<ui::SidebarItem>& out);
void SetVfsSidebarAppender(VfsSidebarAppender appender) noexcept;
using ExtensionSidebarAppender = void (*)(uintptr_t window_key, std::vector<ui::SidebarGroup>& out);
void SetExtensionSidebarAppender(ExtensionSidebarAppender appender) noexcept;
using ExtensionRevisionSource = uint64_t (*)();
void SetExtensionRevisionSource(ExtensionRevisionSource source) noexcept;

// Column menu rows for the registered providers (popup-local commands
// kExtensionColumnToggleBase + n); empty without providers.
inline constexpr int kExtensionColumnToggleBase = 33200;
std::vector<ui::FluentMenuItem> BuildExtensionColumnMenuRows(const std::vector<std::wstring>& hidden,
                                                             const std::vector<std::wstring>& shown_keys);
// The hidden list after choosing `command`; false when it is not one of those rows.
bool ApplyExtensionColumnCommand(std::vector<std::wstring>& hidden, int command);

} // namespace app

// The pane's resize finished: store changed extension widths in AppPrefs.
void SaveExtensionColumnWidths(AppState& s);

// Paced live re-sort for panes sorted or grouped by an extension column.
// Returns true while another pass is still pending (paced / input busy).
bool ResortForExtensionColumns(AppState& s);

} // namespace pulse
