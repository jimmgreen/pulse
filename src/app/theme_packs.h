#pragma once
// theme_packs.h - Theme packs (manifest contributes.themes): which installed
// themes there are, which one is active, choosing one, and the theme template
// developers start from. The colors and optional geometry metrics are laid over
// every window by ui::MakeTheme (FluentTokens.h ActiveThemePalette).
#include "../ui/theme_look.h"
#include "../ui/window_effect_support.h"
#include "../ui/window_glass_settings.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pulse {
struct AppState;
namespace app { struct AppPrefs; }
namespace extensions { struct ManifestThemeContribution; }
namespace ui {
struct EffectiveMaterialConfig;
struct ThemePalette;
}

struct InstalledTheme {
    std::wstring key;           // "package.id/theme.id", as AppPrefs::ui_theme stores it
    std::wstring name;          // in the UI language
    std::wstring package_name;
    size_t package = 0;         // extensions runtime index
    const extensions::ManifestThemeContribution* theme = nullptr;  // valid until packages change
};

// Themes of the enabled packages, in package order.
std::vector<InstalledTheme> InstalledThemes();
// True when the package's name only repeats the theme's (in any language, as
// a pack named "Slate" with the theme 青灰 / Slate): menus and cards then
// leave it out instead of showing an English name under a Chinese one.
bool PackageNameRepeatsTheme(const InstalledTheme& theme);
// The palette a theme contribution describes, including safely resolved wallpaper
// paths and optional material recipe when package_dir is provided.
std::unique_ptr<ui::ThemePalette> ThemePaletteFrom(
    const extensions::ManifestThemeContribution& theme,
    std::wstring key,
    std::wstring package_dir = {},
    uint64_t package_generation = 0);
// Resolves effective window wallpaper & material by overlaying the active theme
// pack recipe onto user AppPrefs without mutating AppPrefs.
ui::EffectiveMaterialConfig EffectiveThemeMaterial(const app::AppPrefs& prefs, bool dark) noexcept;
// Just the window effect of that: the active theme pack's, else the user's (cheap, for per-frame checks).
ui::WindowEffect EffectiveWindowEffect(const app::AppPrefs& prefs) noexcept;
// The 液态玻璃 settings in effect: the user's with the active theme pack's recipe on top.
ui::WindowGlassSettings EffectiveWindowGlass(const app::AppPrefs& prefs);
// Makes AppPrefs::ui_theme the active palette (in developer mode with no
// theme chosen, the developer package's first theme, so its manifest shows
// live). Cheap when nothing changed; when the palette changes, every window
// takes its accent again and repaints. True when it changed.
bool SyncThemePack(AppState& s);
// Makes 主题弹窗 › 微调's look prefs (对比度 / 选中样式 / 标签页 / 图标) current in every
// window; true when something changed.
bool SyncThemeLook(AppState& s);
// The look in effect: each 微调 choice, else the active pack's appearance, else
// Pulse's standard look (every field set).
ui::ThemeAppearance EffectiveThemeLook(const app::AppPrefs& p);
// "" goes back to Pulse's colors. A theme made for light or dark switches to
// that look. Its layout is left to 应用主题包 (theme_pack_apply.h).
void ChooseThemePack(AppState& s, const std::wstring& key);
// What a theme pack brings, for 应用主题包: its name, its file icons
// ("package/iconTheme", empty for none) and its layout (empty for none).
struct ThemePackOffer {
    std::wstring key;
    std::wstring name;
    std::wstring icon_theme;
    std::wstring layout_name;
    std::wstring layout_profile;  // the 界面方案 JSON
    std::wstring layout_source;   // its layout_sources.h key ("pack:<package>/<layout>")
    // The layout's optionalExtensions: each one's name and whether it is on.
    struct Extension {
        std::wstring name;
        bool enabled = false;
    };
    std::vector<Extension> extensions;
};
std::optional<ThemePackOffer> DescribeThemePack(const std::wstring& key);
// The theme choices in effect (colours and their 微调 accent, the look, the
// command and file icons, 浅色 / 深色), so a 试用 can put them back.
struct ThemeSelection {
    std::wstring theme;
    std::wstring accent;
    std::wstring command_icons;
    std::wstring icon_theme;
    int contrast = -1;
    int selection = -1;
    int tabs = -1;
    int icon_two_tone = -1;
    int icon_stroke = -1;
    int theme_mode = -1;
    bool effect_override = false;
};
ThemeSelection CurrentThemeSelection(const AppState& s);
void RestoreThemeSelection(AppState& s, const ThemeSelection& selection);
// 组合 › 命令图标: "pulse" for Pulse's set, else a theme key; the colours' own
// pack goes back to following it.
void ChooseCommandIconPack(AppState& s, const std::wstring& key);
// The dropdown's label: the active theme's name, or Pulse's colors.
std::wstring ThemePackLabel(const AppState& s);
// A theme pack folder whose manifest.json lists every token of both looks as
// the window shows them now, ready to edit; opens the folder. False on cancel
// or a write failure (which is reported).
bool ExportThemeTemplate(AppState& s);
// The manifest ExportThemeTemplate writes, for the given accent.
std::wstring BuildThemeTemplateManifest(const std::wstring& id, const std::wstring& name, unsigned accent_rgb);

}  // namespace pulse
