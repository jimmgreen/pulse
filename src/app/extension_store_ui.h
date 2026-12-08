#pragma once
#include <filesystem>
#include <string>
#include <vector>
#include <string_view>

namespace pulse { struct AppState; struct AppCore; }
namespace pulse::ui { struct WindowViewModel; }
namespace pulse {
void FillExtensionStoreView(AppState& state, ui::WindowViewModel& vm);
bool ExtensionStoreAction(AppState& state, int action);
bool IsExtensionPackageFilePath(std::wstring_view path);
bool OpenExtensionPackageInStore(AppState& state, const std::wstring& path);
void TickExtensionStoreUi(AppState& state);
void ReleaseExtensionStoreOwner(AppState& state);
void StopExtensionStore(AppCore& core);
// The store root the install/management services use (empty when unavailable).
std::filesystem::path ExtensionStoreRoot(AppState& state);
// Ids a developer folder may not use: store registry entries and loaded store packages.
std::vector<std::string> DeveloperTakenIds(AppState& state);
// What 设置 opens for a running, enabled package: a native package's plugin settings page, or the
// 外观 row a declarative pack's colour themes (主题包) or icon themes (图标主题) land in. False when
// the package has nowhere to open (then it offers no 设置).
bool OpenPackageSettings(AppState& state, size_t package);
// Whether that package's settings are a plugin settings page (with tabs and a 右键菜单 view).
bool PackageHasPluginSettings(size_t package);
}