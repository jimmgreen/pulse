#pragma once
// icon_themes.h - Icon theme packs (manifest contributes.iconThemes): discovery,
// resolution to ui::ActiveIconTheme, preference syncing, and user selection.
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace pulse {
struct AppState;
namespace extensions { struct ManifestIconThemeContribution; }
namespace ui { struct ActiveIconTheme; }

struct InstalledIconTheme {
    std::wstring key;           // "package.id/icon-theme.id", as AppPrefs::ui_icon_theme stores it
    std::wstring name;          // in the UI language
    std::wstring package_name;
    size_t package = 0;         // extensions runtime index
    const extensions::ManifestIconThemeContribution* icon_theme = nullptr;  // valid until packages change
};

// Icon themes of the enabled packages, in package order.
std::vector<InstalledIconTheme> InstalledIconThemes();

// Builds an immutable ActiveIconTheme snapshot from a manifest contribution and
// its package context (resolves "icon:<id>" against extensions::icons::GlobalRegistry).
std::shared_ptr<const ui::ActiveIconTheme> BuildActiveIconTheme(
    const extensions::ManifestIconThemeContribution& theme,
    std::wstring key,
    std::string package_id,
    std::wstring package_dir,
    uint64_t package_generation = 0);

// Makes AppPrefs::ui_icon_theme the active icon theme (in developer mode with no
// icon theme chosen, activates the developer package's first icon theme so edits
// show live). Cheap when unchanged; repaints every window sharing core on change.
bool SyncIconThemePack(AppState& s);

// "" restores Pulse/Windows default file and folder icons.
void ChooseIconThemePack(AppState& s, const std::wstring& key);

// Localized name of the active icon theme, or empty when using system/default icons.
std::wstring IconThemePackLabel(const AppState& s);

}  // namespace pulse
