#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include <windows.h>
namespace pulse { struct AppState; namespace ui { struct WindowViewModel; } }
namespace pulse::extensions::native {
void SyncSettingsPagesHost(AppState& owner, const ui::WindowViewModel& vm);
// Pushes the freshly rendered/captured EmbeddedSurface to only the currently visible
// native settings panel(s) in the same frame (no Mount, no parked tabs).
void SyncActiveSettingsSurface(AppState& owner);
// True while a native extension settings page is visible on `owner` (not hiding/parked).
bool NativeSettingsPageVisible(HWND owner);
// True while the visible native extension settings page's tree is actively smooth-scrolling.
bool NativeSettingsPageScrolling(HWND owner);
// The owner presented a frame: views of a page it left move out now, over the frame that replaces them.
void SettingsPagesFramePresented(HWND owner);
void CloseSettingsPagesHost(HWND owner);
// The store's 设置 button: show this runtime package's page the next time the
// plugin settings page is synced (ignored if the package has no page).
void RequestSettingsPagesPackage(HWND owner, size_t package);
// Bind a package-specific settings URI before the shared detail header is built.
void BindSettingsPagesPath(HWND owner, std::wstring_view path);
void RequestSettingsPagesContextMenu(HWND owner, size_t package);
// The package the page was opened for (its name heads the page), or empty when it lists them all.
std::wstring FocusedSettingsTitle(HWND owner);
// The 插件设置 list page has no package that contributes settings: the page shows an empty state.
bool NativeSettingsEmpty(HWND owner);
// The package the page was opened for (empty id when it lists them all), its tab and whether it has a 右键菜单 tab.
struct FocusedSettingsTab { uint64_t page = 0; std::string id; std::wstring title; };
struct FocusedSettingsInfo {
    std::string package_id;
    int mode = 0;
    bool has_menu = false;
    std::vector<FocusedSettingsTab> plugin_tabs;
    int active_plugin_tab = 0;
    uint32_t status_kind = 0;
    std::wstring status_text;
};
FocusedSettingsInfo FocusedSettings(HWND owner);
// The titles of a package's own extra settings tabs (支持格式, ...), after its first page; empty
// until the package has created them. The store detail page lists them like the settings page does.
std::vector<std::wstring> PackageSettingsExtraTabTitles(HWND owner, size_t package);
// The header's tabs: 0 常用设置, 1 右键菜单.
void SetFocusedSettingsMode(HWND owner, int mode);
void SetFocusedSettingsPluginTab(HWND owner, int tab_index);
// How far (px) the package header above the page has scrolled away with the page.
float FocusedSettingsHeaderScroll(HWND owner);
// The wheel over that header scrolls the page (and the header with it); false when no page takes it.
bool ForwardSettingsHeaderWheel(HWND owner, WPARAM wparam, float scale);
}
