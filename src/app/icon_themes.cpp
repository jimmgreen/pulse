#include "icon_themes.h"

#include "app_state.h"
#include "window_registry.h"
#include "extensions/icon_registry.h"
#include "extensions/manifest.h"
#include "extensions/runtime.h"
#include "../common/json_utils.h"
#include "../common/localization.h"
#include "../ui/icon_theme_cache.h"

#include <utility>

namespace pulse {
namespace {

std::wstring Localized(const extensions::ManifestLocalizedText& value) {
    const auto language = l10n::effective_language();
    if (language == l10n::Language::EnUS) return json::Wide(value.en.empty() ? value.zh : value.en);
    if (language == l10n::Language::ZhTW) {
        if (!value.tw.empty()) return json::Wide(value.tw);
        if (!value.zh.empty()) return l10n::HantText(json::Wide(value.zh));
        return json::Wide(value.en);
    }
    return json::Wide(value.zh.empty() ? value.en : value.zh);
}

std::wstring g_synced_icon_theme_key;
uint64_t g_synced_icon_theme_generation = 0;

const InstalledIconTheme* FindIconTheme(const std::vector<InstalledIconTheme>& themes, const std::wstring& key) {
    for (const auto& item : themes) {
        if (item.key == key) return &item;
    }
    return nullptr;
}

ui::ActiveIconTheme::Entry ResolveEntry(const extensions::ManifestIconRef& ref, const std::string& package_id) {
    ui::ActiveIconTheme::Entry out;
    switch (ref.kind) {
    case extensions::ManifestIconRefKind::BuiltinIcon:
        out.kind = ui::ActiveIconTheme::Entry::Kind::ExtensionIcon;
        out.extension_icon_id = ref.builtin_icon;
        break;
    case extensions::ManifestIconRefKind::CustomIcon:
        if (const auto resolved = extensions::icons::GlobalRegistry().ResolveName(package_id, ref.custom_icon)) {
            out.kind = ui::ActiveIconTheme::Entry::Kind::ExtensionIcon;
            out.extension_icon_id = *resolved;
        }
        break;
    case extensions::ManifestIconRefKind::SvgAsset:
        if (!ref.svg_path.empty()) {
            out.kind = ui::ActiveIconTheme::Entry::Kind::SvgAsset;
            out.svg_rel_path = ref.svg_path;
        }
        break;
    default:
        break;
    }
    return out;
}

}  // namespace

std::vector<InstalledIconTheme> InstalledIconThemes() {
    std::vector<InstalledIconTheme> out;
    for (size_t package = 0; package < extensions::PackageCount(); ++package) {
        const auto* manifest = extensions::PackageManifest(package);
        if (!manifest || !extensions::PackageEnabled(package)) continue;
        for (const auto& icon_theme : manifest->icon_themes) {
            InstalledIconTheme item;
            item.key = json::Wide(manifest->id) + L"/" + json::Wide(icon_theme.id);
            item.name = Localized(icon_theme.name);
            item.package_name = json::Wide(manifest->name);
            item.package = package;
            item.icon_theme = &icon_theme;
            out.push_back(std::move(item));
        }
    }
    return out;
}

std::shared_ptr<const ui::ActiveIconTheme> BuildActiveIconTheme(
    const extensions::ManifestIconThemeContribution& theme,
    std::wstring key,
    std::string package_id,
    std::wstring package_dir,
    uint64_t package_generation) {
    auto active = std::make_shared<ui::ActiveIconTheme>();
    active->key = std::move(key);
    active->package_id = std::move(package_id);
    active->package_dir = std::move(package_dir);
    active->package_generation = package_generation;
    active->base = theme.base;
    active->default_file = ResolveEntry(theme.default_file, active->package_id);
    active->default_folder = ResolveEntry(theme.default_folder, active->package_id);
    active->default_folder_open = ResolveEntry(theme.default_folder_open, active->package_id);
    active->file_extensions.reserve(theme.file_extensions.size());
    for (const auto& m : theme.file_extensions) {
        auto entry = ResolveEntry(m.icon, active->package_id);
        if (entry.Valid()) active->file_extensions.emplace(m.key, std::move(entry));
    }
    active->file_names.reserve(theme.file_names.size());
    for (const auto& m : theme.file_names) {
        auto entry = ResolveEntry(m.icon, active->package_id);
        if (entry.Valid()) active->file_names.emplace(m.key, std::move(entry));
    }
    active->folder_names.reserve(theme.folder_names.size());
    for (const auto& m : theme.folder_names) {
        auto entry = ResolveEntry(m.icon, active->package_id);
        if (entry.Valid()) active->folder_names.emplace(m.key, std::move(entry));
    }
    return active;
}

bool SyncIconThemePack(AppState& s) {
    const auto themes = InstalledIconThemes();
    const InstalledIconTheme* chosen = s.appPrefs.ui_icon_theme.empty()
        ? nullptr
        : FindIconTheme(themes, s.appPrefs.ui_icon_theme);
    // Developer mode: show the developer package's first icon theme live when none is chosen.
    if (!chosen && s.appPrefs.ui_icon_theme.empty() && extensions::DevelopmentMode()) {
        for (const auto& item : themes) {
            if (item.package == 0) {
                chosen = &item;
                break;
            }
        }
    }
    const std::wstring key = chosen ? chosen->key : std::wstring();
    const uint64_t generation = chosen ? extensions::PackageGeneration(chosen->package) : 0;
    if (key == g_synced_icon_theme_key && generation == g_synced_icon_theme_generation) return false;

    g_synced_icon_theme_key = key;
    g_synced_icon_theme_generation = generation;
    if (chosen && chosen->icon_theme) {
        const auto* manifest = extensions::PackageManifest(chosen->package);
        const std::string pkg_id = manifest ? manifest->id : std::string();
        ui::SetActiveIconTheme(BuildActiveIconTheme(
            *chosen->icon_theme,
            key,
            pkg_id,
            extensions::PackageDirectory(chosen->package),
            generation));
    } else {
        ui::SetActiveIconTheme(nullptr);
    }

    app::ForEachWindowSharingCore(s, [](AppState& window) {
        if (window.hwnd) InvalidateRect(window.hwnd, nullptr, FALSE);
    });
    return true;
}

void ChooseIconThemePack(AppState& s, const std::wstring& key) {
    const auto themes = InstalledIconThemes();
    const InstalledIconTheme* chosen = key.empty() ? nullptr : FindIconTheme(themes, key);
    if (!key.empty() && !chosen) return;
    s.appPrefs.ui_icon_theme = key;
    if (!s.isolatedTest) s.appPrefs.Save();
    SyncIconThemePack(s);
}

std::wstring IconThemePackLabel(const AppState& s) {
    (void)s;
    // The 图标主题 dropdown's label: the active icon theme, else system icons.
    if (const auto active = ui::ActiveIconThemeSnapshot())
        for (const auto& item : InstalledIconThemes())
            if (item.key == active->key) return item.name;
    return l10n::Get(l10n::StringId::IconThemeBuiltin);
}

}  // namespace pulse
