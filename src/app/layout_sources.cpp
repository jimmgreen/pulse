#include "layout_sources.h"

#include "app_commands.h"
#include "app_state.h"
#include "ui_layout.h"
#include "extensions/manifest.h"
#include "extensions/runtime.h"
#include "../common/json_utils.h"
#include "../common/json_value.h"
#include "../common/localization.h"
#include "../ui/FluentTokens.h"

#include <algorithm>
#include <array>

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

std::wstring Fill(l10n::StringId id, std::wstring_view field, const std::wstring& value) {
    std::wstring text = l10n::Get(id);
    if (const size_t at = text.find(field); at != std::wstring::npos) text.replace(at, field.size(), value);
    return text;
}

int ModeIndex(std::wstring_view mode) { return mode == L"zen" ? 0 : mode == L"standard" ? 1 : 2; }

const LayoutSource* FindSource(const std::vector<LayoutSource>& sources, const std::wstring& key) {
    for (const auto& source : sources)
        if (source.key == key) return &source;
    return nullptr;
}

// 密度 (concept v6 DENSITY): toolbar row, list row and the gap around the panes.
struct Density { int bar, row, spacing; };
constexpr std::array<Density, 3> kDensities{{{36, 28, 2}, {44, 34, 4}, {48, 40, 6}}};

}  // namespace

std::vector<LayoutSource> AvailableLayoutSources(const AppState& s) {
    std::vector<LayoutSource> out;
    for (size_t package = 0; package < extensions::PackageCount(); ++package) {
        const auto* manifest = extensions::PackageManifest(package);
        if (!manifest || !extensions::PackageEnabled(package)) continue;
        for (const auto& layout : manifest->layouts) {
            LayoutSource source;
            source.key = L"pack:" + json::Wide(manifest->id) + L"/" + json::Wide(layout.id);
            source.label = Localized(layout.name);
            source.profile = json::Wide(layout.profile);
            // The theme that names this layout lends its name and accent; else
            // any theme of the package with an accent gives the dot.
            const extensions::ManifestThemeContribution* theme = nullptr;
            for (const auto& t : manifest->themes)
                if (t.layout == layout.id) { theme = &t; break; }
            if (theme) source.label = Localized(theme->name);
            if (!theme || !theme->has_accent)
                for (const auto& t : manifest->themes)
                    if (t.has_accent) { theme = &t; break; }
            if (theme && theme->has_accent) {
                source.has_dot = true;
                source.dot = ui::HexColor(theme->accent_rgb);
            }
            out.push_back(std::move(source));
        }
    }
    for (size_t i = 0; i < s.appPrefs.ui_saved_layouts.size(); ++i) {
        LayoutSource source;
        source.key = L"saved:" + std::to_wstring(i);
        source.profile = s.appPrefs.ui_saved_layouts[i];
        source.label = json::ExtractString(source.profile, L"name", L"");
        if (source.label.empty()) source.label = Fill(l10n::StringId::LayoutPanelSavedName, L"{n}", std::to_wstring(i + 1));
        source.saved = true;
        out.push_back(std::move(source));
    }
    return out;
}

std::wstring LayoutBaseLabel(const AppState& s, bool* preset) {
    const std::wstring& key = s.appPrefs.ui_layout_source;
    if (!key.empty()) {
        const auto sources = AvailableLayoutSources(s);
        if (const LayoutSource* source = FindSource(sources, key)) {
            if (preset) *preset = false;
            return Fill(source->saved ? l10n::StringId::LayoutPanelQuoted : l10n::StringId::LayoutPanelPackBase,
                        L"{name}", source->label);
        }
    }
    if (preset) *preset = true;
    static constexpr l10n::StringId kNames[] = {l10n::StringId::SetupModeZen, l10n::StringId::SetupModeStandard,
                                                l10n::StringId::SetupModePro};
    return Fill(l10n::StringId::LayoutPanelQuoted, L"{name}", l10n::Get(kNames[ModeIndex(s.appPrefs.ui_mode)]));
}

int LayoutBaseChanges(const AppState& s) {
    const app::AppPrefs& p = s.appPrefs;
    const auto sources = p.ui_layout_source.empty() ? std::vector<LayoutSource>{} : AvailableLayoutSources(s);
    const LayoutSource* source = FindSource(sources, p.ui_layout_source);
    const std::wstring base = source ? UiProfileBase(source->profile) : std::wstring();
    if (base.empty()) return static_cast<int>(app::UiLayoutDiff(p).size());
    // The base: its starting point with the layout laid over it, as ApplyLayoutSource makes it.
    app::AppPrefs then = p;
    app::ApplyUiPreset(then, base);
    uint32_t mask = s.sidebarHiddenMask;
    ReadUiProfileInto(then, mask, source->profile);
    const std::wstring view = json::ExtractString(source->profile, L"default_view", L"");
    const app::UiLayout now_layout = app::CurrentUiLayout(p);
    const app::UiLayout base_layout = app::CurrentUiLayout(then);
    int changes = 0;
    for (int key = 0; key < app::kUiLayoutKeyCount; ++key) {
        const auto k = static_cast<app::UiLayoutKey>(key);
        if (k == app::UiLayoutKey::View && view.empty()) continue;  // the folder view is the user's unless the layout sets it
        if (k == app::UiLayoutKey::View)
            changes += view == L"large-icons" ? now_layout.view != ui::ViewMode::LargeIcons
                                              : (now_layout.view == ui::ViewMode::Details) != (view == L"details");
        else if (app::UiLayoutKeyDiffers(now_layout, base_layout, k))
            ++changes;
    }
    changes += (p.sidebar_width != then.sidebar_width) + (p.ui_search_width != then.ui_search_width) +
               (p.ui_spacing != then.ui_spacing) + (p.ui_bar_height != then.ui_bar_height) +
               (p.toolbar_tools != then.toolbar_tools) + (s.sidebarHiddenMask != mask);
    return changes;
}

void ApplyLayoutSource(AppState& s, const std::wstring& key) {
    const auto sources = AvailableLayoutSources(s);
    const LayoutSource* source = FindSource(sources, key);
    if (!source) return;
    const std::wstring base = UiProfileBase(source->profile);
    if (base.empty()) return;
    const std::wstring profile = source->profile;  // sources go stale once prefs change
    SwitchUiMode(s, ModeIndex(base));
    ApplyUiProfile(s, profile);
    s.appPrefs.ui_layout_source = key;
    if (!s.isolatedTest) s.appPrefs.Save();
    RefreshLayoutSurfaces(s);
}

void RestoreLayoutBase(AppState& s) {
    const std::wstring key = s.appPrefs.ui_layout_source;
    if (!key.empty()) {
        const auto sources = AvailableLayoutSources(s);
        if (FindSource(sources, key)) {
            ApplyLayoutSource(s, key);
            return;
        }
    }
    SwitchUiMode(s, ModeIndex(s.appPrefs.ui_mode));
    RefreshLayoutSurfaces(s);
}

void SaveCurrentLayout(AppState& s) {
    auto& saved = s.appPrefs.ui_saved_layouts;
    // 我的布局 n: one past the highest n already used, so names stay unique.
    int next = 1;
    for (const auto& profile : saved) {
        const std::wstring name = json::ExtractString(profile, L"name", L"");
        const std::wstring prefix = Fill(l10n::StringId::LayoutPanelSavedName, L"{n}", L"");
        if (!prefix.empty() && name.starts_with(prefix)) next = (std::max)(next, _wtoi(name.c_str() + prefix.size()) + 1);
    }
    const std::wstring name = Fill(l10n::StringId::LayoutPanelSavedName, L"{n}", std::to_wstring(next));
    std::wstring escaped;
    json::Escape(name, escaped);
    std::wstring profile = BuildUiProfile(s);
    profile.insert(profile.find(L'{') + 1, L"\n  \"name\": \"" + escaped + L"\",");
    if (saved.size() >= 8) {
        saved.erase(saved.begin());
        // The source index of a saved layout moves down with it.
        if (s.appPrefs.ui_layout_source.starts_with(L"saved:")) s.appPrefs.ui_layout_source.clear();
    }
    saved.push_back(std::move(profile));
    s.appPrefs.ui_layout_source = L"saved:" + std::to_wstring(saved.size() - 1);
    if (!s.isolatedTest) s.appPrefs.Save();
    RefreshLayoutSurfaces(s);
}

int LayoutDensity(const AppState& s) {
    const app::AppPrefs& p = s.appPrefs;
    for (size_t i = 0; i < kDensities.size(); ++i)
        if (p.ui_bar_height == kDensities[i].bar && p.row_height == kDensities[i].row && p.ui_spacing == kDensities[i].spacing)
            return static_cast<int>(i);
    return -1;
}

void SetLayoutDensity(AppState& s, int density) {
    if (density < 0 || density >= static_cast<int>(kDensities.size())) return;
    const Density d = kDensities[static_cast<size_t>(density)];
    SetLayoutSize(s, 5, d.bar, false);
    SetLayoutSize(s, 4, d.spacing, false);
    SetLayoutSize(s, 1, d.row, true);  // saves once, with all three
}

}  // namespace pulse
