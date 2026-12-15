// extension_settings_target.h - where 设置 leads for an installed, enabled package.
#pragma once

#include "extensions/manifest.h"

namespace pulse::app {

// A native package has a plugin settings page (常用设置, 右键菜单 and its own tabs). A declarative pack
// has no such page: the plugin settings page lists native packages only, so sending a theme pack there
// showed whichever plugin came first. Its colour themes land in 外观 › 主题包, its icon themes in
// 外观 › 图标主题; a pack contributing neither offers no 设置.
enum class PackageSettingsTarget { None, PluginPage, ThemePacks, IconThemes };

inline PackageSettingsTarget PackageSettingsTargetFor(const extensions::Manifest& manifest) noexcept {
    if (manifest.native) return PackageSettingsTarget::PluginPage;
    if (!manifest.themes.empty()) return PackageSettingsTarget::ThemePacks;
    if (!manifest.icon_themes.empty()) return PackageSettingsTarget::IconThemes;
    return PackageSettingsTarget::None;
}

}  // namespace pulse::app
