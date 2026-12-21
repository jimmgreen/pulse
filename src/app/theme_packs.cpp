#include "theme_packs.h"

#include "app_commands.h"
#include "app_state.h"
#include "app_navigation.h"
#include "icon_themes.h"
#include "window_registry.h"
#include "ui_layout.h"
#include "extensions/manifest.h"
#include "extensions/package_store.h"
#include "extensions/runtime.h"
#include "../common/json_utils.h"
#include "../common/json_value.h"
#include "../common/localization.h"
#include "../common/utf8_file.h"
#include "../ui/FluentTokens.h"
#include "../ui/theme_tokens.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <optional>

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

// What SyncThemePack last made active: the key and its package's generation
// (a developer manifest reload bumps it), so an unchanged frame does nothing.
// It starts as Pulse's own colors, which need no work.
std::wstring g_synced_key;
uint64_t g_synced_generation = 0;

const InstalledTheme* FindTheme(const std::vector<InstalledTheme>& themes, const std::wstring& key) {
    for (const auto& theme : themes)
        if (theme.key == key) return &theme;
    return nullptr;
}

std::wstring Hex(const D2D1_COLOR_F& c) {
    const auto byte = [](float v) { return static_cast<unsigned>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
    wchar_t text[16]{};
    if (byte(c.a) == 255u) swprintf_s(text, L"#%02X%02X%02X", byte(c.r), byte(c.g), byte(c.b));
    else swprintf_s(text, L"#%02X%02X%02X%02X", byte(c.r), byte(c.g), byte(c.b), byte(c.a));
    return text;
}

std::wstring TokenObject(const ui::Theme& theme, const wchar_t* indent) {
    std::wstring o = L"{";
    for (size_t i = 0; i < ui::kThemeTokenCount; ++i) {
        o += i ? L",\n" : L"\n";
        o += indent;
        o += L"  \"" + json::Wide(ui::kThemeTokenNames[i]) + L"\": \"" + Hex(theme.*ui::kThemeTokenMembers[i]) + L"\"";
    }
    o += L"\n";
    o += indent;
    o += L"}";
    return o;
}

std::wstring FormatMetric(float value, float lo, float hi) {
    const float clamped = std::isfinite(value) ? std::clamp(value, lo, hi) : lo;
    const long scaled = std::lround(clamped * 100.0f);
    const long whole = scaled / 100;
    const long frac = scaled % 100;
    if (frac == 0) return std::to_wstring(whole);
    wchar_t text[32]{};
    if (frac % 10 == 0) swprintf_s(text, L"%ld.%ld", whole, frac / 10);
    else swprintf_s(text, L"%ld.%02ld", whole, frac);
    return text;
}

std::wstring MetricsObject(const ui::Theme& theme, const wchar_t* indent) {
    std::wstring o = L"{\n";
    o += indent;
    o += L"  \"radiusWindow\": " + FormatMetric(theme.radius_window, ui::kThemeMetricRadiusWindowMin, ui::kThemeMetricRadiusWindowMax) + L",\n";
    o += indent;
    o += L"  \"radiusControl\": " + FormatMetric(theme.radius_control, ui::kThemeMetricRadiusControlMin, ui::kThemeMetricRadiusControlMax) + L",\n";
    o += indent;
    o += L"  \"radiusFlyout\": " + FormatMetric(theme.radius_flyout, ui::kThemeMetricRadiusFlyoutMin, ui::kThemeMetricRadiusFlyoutMax) + L",\n";
    o += indent;
    o += L"  \"focusRing\": " + FormatMetric(theme.focus_ring, ui::kThemeMetricFocusRingMin, ui::kThemeMetricFocusRingMax) + L",\n";
    o += indent;
    o += L"  \"scrollbarWidth\": " + FormatMetric(theme.scrollbar_hover, ui::kThemeMetricScrollbarWidthMin, ui::kThemeMetricScrollbarWidthMax) + L"\n";
    o += indent;
    o += L"}";
    return o;
}

}  // namespace

std::vector<InstalledTheme> InstalledThemes() {
    std::vector<InstalledTheme> out;
    for (size_t package = 0; package < extensions::PackageCount(); ++package) {
        const auto* manifest = extensions::PackageManifest(package);
        if (!manifest || !extensions::PackageEnabled(package)) continue;
        for (const auto& theme : manifest->themes) {
            InstalledTheme item;
            item.key = json::Wide(manifest->id) + L"/" + json::Wide(theme.id);
            item.name = Localized(theme.name);
            item.package_name = json::Wide(manifest->name);
            item.package = package;
            item.theme = &theme;
            out.push_back(std::move(item));
        }
    }
    return out;
}

bool PackageNameRepeatsTheme(const InstalledTheme& theme) {
    if (theme.package_name.empty() || theme.package_name == theme.name) return true;
    if (!theme.theme) return false;
    for (const std::string* name : {&theme.theme->name.zh, &theme.theme->name.en, &theme.theme->name.tw})
        if (!name->empty() && json::Wide(*name) == theme.package_name) return true;
    return false;
}

std::unique_ptr<ui::ThemePalette> ThemePaletteFrom(
    const extensions::ManifestThemeContribution& theme,
    std::wstring key,
    std::wstring package_dir,
    uint64_t package_generation) {
    auto palette = std::make_unique<ui::ThemePalette>();
    palette->key = std::move(key);
    palette->has_accent = theme.has_accent;
    palette->accent = ui::HexColor(theme.accent_rgb);
    palette->has_accent_dark = theme.has_accent && theme.has_accent_dark;
    palette->accent_dark = ui::HexColor(theme.accent_dark_rgb);
    for (const auto& color : theme.light) {
        if (color.token >= ui::kThemeTokenCount) continue;
        palette->light_set[color.token] = true;
        palette->light[color.token] = ui::ThemeColorFromRgba(color.rgba);
    }
    for (const auto& color : theme.dark) {
        if (color.token >= ui::kThemeTokenCount) continue;
        palette->dark_set[color.token] = true;
        palette->dark[color.token] = ui::ThemeColorFromRgba(color.rgba);
    }
    const auto copy_metric = [](const std::optional<float>& src, float lo, float hi) noexcept -> std::optional<float> {
        if (!src || !std::isfinite(*src)) return std::nullopt;
        return std::clamp(*src, lo, hi);
    };
    palette->metrics.radius_window = copy_metric(theme.metrics.radius_window,
        ui::kThemeMetricRadiusWindowMin, ui::kThemeMetricRadiusWindowMax);
    palette->metrics.radius_control = copy_metric(theme.metrics.radius_control,
        ui::kThemeMetricRadiusControlMin, ui::kThemeMetricRadiusControlMax);
    palette->metrics.radius_flyout = copy_metric(theme.metrics.radius_flyout,
        ui::kThemeMetricRadiusFlyoutMin, ui::kThemeMetricRadiusFlyoutMax);
    palette->metrics.focus_ring = copy_metric(theme.metrics.focus_ring,
        ui::kThemeMetricFocusRingMin, ui::kThemeMetricFocusRingMax);
    palette->metrics.scrollbar_width = copy_metric(theme.metrics.scrollbar_width,
        ui::kThemeMetricScrollbarWidthMin, ui::kThemeMetricScrollbarWidthMax);

    palette->appearance = theme.appearance;
    palette->material.generation = package_generation;
    if (!package_dir.empty()) {
        if (!theme.wallpaper.light.empty()) {
            if (auto resolved = extensions::ResolveSafePackageAssetPath(
                    package_dir, theme.wallpaper.light,
                    extensions::kWallpaperAssetExtensions,
                    extensions::kMaxWallpaperAssetBytes)) {
                palette->material.wallpaper_light = std::move(*resolved);
            }
        }
        if (!theme.wallpaper.dark.empty()) {
            if (theme.wallpaper.dark == theme.wallpaper.light && !palette->material.wallpaper_light.empty()) {
                palette->material.wallpaper_dark = palette->material.wallpaper_light;
            } else if (auto resolved = extensions::ResolveSafePackageAssetPath(
                           package_dir, theme.wallpaper.dark,
                           extensions::kWallpaperAssetExtensions,
                           extensions::kMaxWallpaperAssetBytes)) {
                palette->material.wallpaper_dark = std::move(*resolved);
            }
        }
    }
    if (theme.material.effect.has_value()) {
        switch (*theme.material.effect) {
        case extensions::ManifestMaterialEffect::None:
            palette->material.effect = ui::WindowEffect::None;
            break;
        case extensions::ManifestMaterialEffect::Acrylic:
            palette->material.effect = ui::WindowEffect::Acrylic;
            break;
        case extensions::ManifestMaterialEffect::Mica:
            palette->material.effect = ui::WindowEffect::Mica;
            break;
        case extensions::ManifestMaterialEffect::MicaAlt:
            palette->material.effect = ui::WindowEffect::MicaAlt;
            break;
        case extensions::ManifestMaterialEffect::LiquidGlass:
            palette->material.effect = ui::WindowEffect::LiquidGlass;
            break;
        }
    }
    if (const auto& glass = theme.material.glass; glass.Any()) {
        auto& out = palette->material.glass;
        if (glass.style.has_value()) {
            switch (*glass.style) {
            case extensions::ManifestGlassStyle::Clear: out.preset = 5; break;
            case extensions::ManifestGlassStyle::Balanced: out.preset = 1; break;
            case extensions::ManifestGlassStyle::Frosted: out.preset = 3; break;
            case extensions::ManifestGlassStyle::Prism: out.preset = 2; break;
            }
        }
        out.opacity = glass.opacity;
        out.thickness = glass.thickness;
        out.ior = glass.ior;
        out.dispersion = glass.dispersion;
        out.glare = glass.glare;
        out.angle = glass.angle;
        out.frost = glass.frost;
        if (glass.tint_light) out.tint_light = ui::ThemeColorFromRgba(*glass.tint_light);
        if (glass.tint_dark) out.tint_dark = ui::ThemeColorFromRgba(*glass.tint_dark);
    }
    if (theme.material.panel_transparency.has_value()) {
        palette->material.panel_transparency = std::clamp(*theme.material.panel_transparency, 0, 90);
    }
    if (theme.material.wallpaper_blur.has_value()) {
        palette->material.wallpaper_blur = std::clamp(*theme.material.wallpaper_blur, 0, 40);
    }
    if (theme.material.frame_transparency.has_value()) {
        palette->material.frame_transparency = std::clamp(*theme.material.frame_transparency, 0, 100);
    }
    return palette;
}

ui::EffectiveMaterialConfig EffectiveThemeMaterial(const app::AppPrefs& prefs, bool dark) noexcept {
    ui::EffectiveMaterialConfig user_cfg;
    user_cfg.effect = ui::WindowEffectFromId(prefs.window_effect);
    user_cfg.user_effect_override = prefs.ui_theme_effect_override;
    user_cfg.background_image = prefs.background_image;
    user_cfg.panel_transparency = std::clamp(prefs.wallpaper_look, 0, 90);
    user_cfg.wallpaper_blur = std::clamp(prefs.wallpaper_blur, 0, 40);
    user_cfg.frame_transparency = std::clamp(prefs.frame_transparency, 0, 100);
    user_cfg.glass = prefs.window_glass;
    return ui::ResolveEffectiveMaterial(user_cfg, ui::ActiveThemePalette(), dark);
}

ui::WindowGlassSettings EffectiveWindowGlass(const app::AppPrefs& prefs) {
    ui::WindowGlassSettings glass = prefs.window_glass;
    if (const ui::ThemePalette* palette = ui::ActiveThemePalette()) {
        const auto& ov = palette->material.glass;
        if (ov.preset.has_value() || ov.opacity.has_value() || ov.HasOptics()) ov.ApplyTo(glass);
    }
    return glass;
}

ui::WindowEffect EffectiveWindowEffect(const app::AppPrefs& prefs) noexcept {
    return ui::ResolveEffectiveWindowEffect(
        ui::WindowEffectFromId(prefs.window_effect),
        prefs.ui_theme_effect_override,
        ui::ActiveThemePalette());
}

bool SyncThemePack(AppState& s) {
    const auto themes = InstalledThemes();
    const InstalledTheme* chosen = s.appPrefs.ui_theme.empty() ? nullptr : FindTheme(themes, s.appPrefs.ui_theme);
    // Developer mode: the manifest being written shows live until a theme is chosen.
    if (!chosen && s.appPrefs.ui_theme.empty() && extensions::DevelopmentMode())
        for (const auto& theme : themes)
            if (theme.package == 0) { chosen = &theme; break; }
    const std::wstring key = chosen ? chosen->key : std::wstring();
    const uint64_t generation = chosen ? extensions::PackageGeneration(chosen->package) : 0;
    if (key == g_synced_key && generation == g_synced_generation) return false;
    g_synced_key = key;
    g_synced_generation = generation;
    ui::SetActiveThemePalette(chosen
        ? ThemePaletteFrom(*chosen->theme, key, extensions::PackageDirectory(chosen->package), generation)
        : nullptr);
    app::ForEachWindowSharingCore(s, [](AppState& window) {
        ApplyAccentFromPrefs(window, true);
        ApplyAppWindowChrome(window);
        if (window.hwnd) InvalidateRect(window.hwnd, nullptr, FALSE);
    });
    return true;
}

ui::ThemeAppearance EffectiveThemeLook(const app::AppPrefs& p) {
    const ui::ThemePalette* palette = ui::ActiveThemePalette();
    const ui::ThemeAppearance pack = palette ? palette->appearance : ui::ThemeAppearance{};
    ui::ThemeAppearance look;
    look.contrast = p.ui_contrast >= 0 ? p.ui_contrast : pack.contrast.value_or(static_cast<int>(ui::LookContrast::Standard));
    look.selection = p.ui_selection_style >= 0 ? p.ui_selection_style : pack.selection.value_or(0);
    look.tabs = p.ui_tab_style >= 0 ? p.ui_tab_style : pack.tabs.value_or(0);
    // 组合 › 命令图标: 双色 / 线宽 / 分类色 can come from another pack (or Pulse's own).
    ui::ThemeAppearance icons = pack;
    if (p.ui_command_icons == L"pulse") {
        icons = {};
    } else if (!p.ui_command_icons.empty() && (!palette || palette->key != p.ui_command_icons)) {
        for (const auto& theme : InstalledThemes())
            if (theme.key == p.ui_command_icons) { icons = theme.theme->appearance; break; }
    }
    look.icon_two_tone = p.ui_icon_two_tone >= 0 ? p.ui_icon_two_tone != 0 : icons.icon_two_tone.value_or(true);
    look.icon_stroke = p.ui_icon_stroke >= 0 ? p.ui_icon_stroke : icons.icon_stroke.value_or(175);
    look.icon_tones = icons.icon_tones;
    return look;
}

bool SyncThemeLook(AppState& s) {
    const ui::ThemeAppearance look = EffectiveThemeLook(s.appPrefs);
    const bool look_changed = ui::SetLook(*look.contrast, *look.selection, *look.tabs, *look.icon_two_tone, *look.icon_stroke);
    const bool tones_changed = ui::SetLookIconTones(look.icon_tones);
    if (!look_changed && !tones_changed) return false;
    // 对比度 is baked into the theme; the other options are read while painting.
    app::ForEachWindowSharingCore(s, [](AppState& window) {
        ApplyAccentFromPrefs(window, true);
        if (window.hwnd) InvalidateRect(window.hwnd, nullptr, FALSE);
    });
    return true;
}

void ChooseThemePack(AppState& s, const std::wstring& key) {
    const auto themes = InstalledThemes();
    const InstalledTheme* theme = key.empty() ? nullptr : FindTheme(themes, key);
    if (!key.empty() && !theme) return;
    const bool accent_tuned = !s.appPrefs.ui_theme_accent.empty();
    const bool effect_overridden = s.appPrefs.ui_theme_effect_override;
    // The file icons a theme brings (its iconTheme) leave with it, unless the
    // user has since picked other icons in 主题弹窗 › 组合.
    const auto pack_icons = [](const InstalledTheme* t) {
        if (!t || t->theme->icon_theme.empty()) return std::wstring();
        const auto* manifest = extensions::PackageManifest(t->package);
        return manifest ? json::Wide(manifest->id) + L"/" + json::Wide(t->theme->icon_theme) : std::wstring();
    };
    const std::wstring old_icons = pack_icons(FindTheme(themes, s.appPrefs.ui_theme));
    const std::wstring new_icons = pack_icons(theme);
    s.appPrefs.ui_theme = key;
    s.appPrefs.ui_theme_accent.clear();  // a theme brings its own accent (主题弹窗 › 微调 starts over)
    s.appPrefs.ui_theme_effect_override = false;  // follow the chosen pack's material.effect again
    // ...and its own look: 对比度 / 选中样式 / 标签页 / 图标 follow the pack again.
    s.appPrefs.ui_contrast = s.appPrefs.ui_selection_style = s.appPrefs.ui_tab_style = -1;
    s.appPrefs.ui_icon_two_tone = s.appPrefs.ui_icon_stroke = -1;
    s.appPrefs.ui_command_icons.clear();  // the command icons follow the new colours
    if (!s.isolatedTest) s.appPrefs.Save();
    if (!SyncThemePack(s) && (accent_tuned || effect_overridden)) {  // same palette: still drop tuned accent / effect override
        app::ForEachWindowSharingCore(s, [accent_tuned, effect_overridden](AppState& window) {
            if (accent_tuned) ApplyAccentFromPrefs(window, true);
            if (effect_overridden) {
                ApplyAppWindowChrome(window);
                if (window.hwnd) InvalidateRect(window.hwnd, nullptr, FALSE);
            }
        });
    }
    SyncThemeLook(s);
    if (!new_icons.empty()) ChooseIconThemePack(s, new_icons);
    else if (!old_icons.empty() && s.appPrefs.ui_icon_theme == old_icons) ChooseIconThemePack(s, L"");
    if (!theme) return;
    // A theme made for one look switches to it (as the 主题 tiles do).
    const int mode = theme->theme->base == extensions::ManifestThemeBase::Light ? 1
                   : theme->theme->base == extensions::ManifestThemeBase::Dark ? 2 : -1;
    if (mode > 0 && s.appPrefs.theme_mode != mode) SetThemeMode(s, mode);
    // Its layout is offered by 应用主题包 (theme_pack_apply.cpp), with its other parts.
}

std::optional<ThemePackOffer> DescribeThemePack(const std::wstring& key) {
    const auto themes = InstalledThemes();
    const InstalledTheme* theme = FindTheme(themes, key);
    if (!theme) return std::nullopt;
    ThemePackOffer offer;
    offer.key = key;
    offer.name = theme->name;
    const auto* manifest = extensions::PackageManifest(theme->package);
    if (!manifest) return offer;
    if (!theme->theme->icon_theme.empty())
        offer.icon_theme = json::Wide(manifest->id) + L"/" + json::Wide(theme->theme->icon_theme);
    if (!theme->theme->layout.empty()) {
        const auto layout = std::find_if(manifest->layouts.begin(), manifest->layouts.end(),
            [&](const extensions::ManifestLayoutContribution& l) { return l.id == theme->theme->layout; });
        if (layout != manifest->layouts.end()) {
            offer.layout_name = Localized(layout->name);
            offer.layout_profile = json::Wide(layout->profile);
            offer.layout_source = L"pack:" + json::Wide(manifest->id) + L"/" + json::Wide(layout->id);
            for (const std::string& id : layout->optional_extensions) {
                ThemePackOffer::Extension ext;
                ext.name = json::Wide(id);  // not installed: its id
                for (size_t i = 0; i < extensions::PackageCount(); ++i) {
                    const auto* other = extensions::PackageManifest(i);
                    if (!other || other->id != id) continue;
                    if (!other->name.empty()) ext.name = json::Wide(other->name);
                    ext.enabled = extensions::PackageEnabled(i);
                    break;
                }
                offer.extensions.push_back(std::move(ext));
            }
        }
    }
    return offer;
}

ThemeSelection CurrentThemeSelection(const AppState& s) {
    const app::AppPrefs& p = s.appPrefs;
    ThemeSelection sel;
    sel.theme = p.ui_theme;
    sel.accent = p.ui_theme_accent;
    sel.command_icons = p.ui_command_icons;
    sel.icon_theme = p.ui_icon_theme;
    sel.contrast = p.ui_contrast;
    sel.selection = p.ui_selection_style;
    sel.tabs = p.ui_tab_style;
    sel.icon_two_tone = p.ui_icon_two_tone;
    sel.icon_stroke = p.ui_icon_stroke;
    sel.theme_mode = p.theme_mode;
    sel.effect_override = p.ui_theme_effect_override;
    return sel;
}

void RestoreThemeSelection(AppState& s, const ThemeSelection& sel) {
    app::AppPrefs& p = s.appPrefs;
    const bool effect_override_changed = p.ui_theme_effect_override != sel.effect_override;
    p.ui_theme = sel.theme;
    p.ui_theme_accent = sel.accent;
    p.ui_theme_effect_override = sel.effect_override;
    p.ui_command_icons = sel.command_icons;
    p.ui_contrast = sel.contrast;
    p.ui_selection_style = sel.selection;
    p.ui_tab_style = sel.tabs;
    p.ui_icon_two_tone = sel.icon_two_tone;
    p.ui_icon_stroke = sel.icon_stroke;
    if (!s.isolatedTest) p.Save();
    if (!SyncThemePack(s)) {  // same palette: the accent or effect override may still differ
        app::ForEachWindowSharingCore(s, [effect_override_changed](AppState& window) {
            ApplyAccentFromPrefs(window, true);
            if (effect_override_changed) {
                ApplyAppWindowChrome(window);
                if (window.hwnd) InvalidateRect(window.hwnd, nullptr, FALSE);
            }
        });
    }
    SyncThemeLook(s);
    if (p.ui_icon_theme != sel.icon_theme) ChooseIconThemePack(s, sel.icon_theme);
    if (sel.theme_mode > 0 && p.theme_mode != sel.theme_mode) SetThemeMode(s, sel.theme_mode);
}

void ChooseCommandIconPack(AppState& s, const std::wstring& key) {
    if (key != L"pulse" && !FindTheme(InstalledThemes(), key)) return;
    const std::wstring colours = s.appPrefs.ui_theme.empty() ? std::wstring(L"pulse") : s.appPrefs.ui_theme;
    const std::wstring stored = key == colours ? std::wstring() : key;
    if (s.appPrefs.ui_command_icons == stored) return;
    s.appPrefs.ui_command_icons = stored;
    // 线宽 / 双色 tuned in 微调 start from the new set.
    s.appPrefs.ui_icon_two_tone = s.appPrefs.ui_icon_stroke = -1;
    if (!s.isolatedTest) s.appPrefs.Save();
    SyncThemeLook(s);
}

std::wstring ThemePackLabel(const AppState& s) {
    if (const auto* palette = ui::ActiveThemePalette())
        for (const auto& theme : InstalledThemes())
            if (theme.key == palette->key) return theme.name;
    (void)s;
    return l10n::Get(l10n::StringId::ThemePackBuiltin);
}

std::wstring BuildThemeTemplateManifest(const std::wstring& id, const std::wstring& name, unsigned accent_rgb) {
    const D2D1_COLOR_F accent = ui::HexColor(accent_rgb);
    std::wstring escaped_name;
    json::Escape(name, escaped_name);
    wchar_t accent_text[8]{};
    swprintf_s(accent_text, L"#%06X", accent_rgb & 0xFFFFFFu);
    std::wstring o = L"{\n  \"apiVersion\": 1";
    o += L",\n  \"id\": \"" + id + L"\"";
    o += L",\n  \"name\": \"" + escaped_name + L"\"";
    o += L",\n  \"showcase\": { \"version\": \"1.0.0\", \"category\": \"theme\" }";
    o += L",\n  \"contributes\": {\n    \"themes\": [{\n      \"id\": \"main\",\n      \"name\": \"" + escaped_name + L"\"";
    o += L",\n      \"base\": \"system\"";
    o += L",\n      \"accent\": \"" + std::wstring(accent_text) + L"\"";
    const ui::Theme light_theme = ui::MakeTheme(false, accent);
    const ui::Theme dark_theme = ui::MakeTheme(true, accent);
    o += L",\n      \"light\": " + TokenObject(light_theme, L"      ");
    o += L",\n      \"dark\": " + TokenObject(dark_theme, L"      ");
    o += L",\n      \"metrics\": " + MetricsObject(light_theme, L"      ");
    // The look in effect (主题弹窗 › 微调), so the template starts from what is on screen.
    static constexpr const wchar_t* kContrast[] = {L"soft", L"standard", L"high"};
    static constexpr const wchar_t* kSelection[] = {L"bar", L"fill", L"outline"};
    static constexpr const wchar_t* kTabs[] = {L"card", L"line", L"pill"};
    const auto pick = [](const wchar_t* const (&names)[3], int v) { return names[std::clamp(v, 0, 2)]; };
    o += L",\n      \"appearance\": {\n        \"contrast\": \"" +
         std::wstring(pick(kContrast, static_cast<int>(ui::CurrentLookContrast()))) + L"\",\n        \"selection\": \"" +
         pick(kSelection, static_cast<int>(ui::CurrentLookSelection())) + L"\",\n        \"tabs\": \"" +
         pick(kTabs, static_cast<int>(ui::CurrentLookTabs())) + L"\",\n        \"icons\": { \"twoTone\": " +
         (ui::CurrentLookIconTwoTone() ? L"true" : L"false") + L", \"stroke\": " +
         FormatMetric(ui::CurrentLookIconStrokeScale() * ui::kLookIconStrokeDefault, 1.25f, 2.25f) + L" }\n      }";
    o += L"\n    }]\n  }\n}\n";
    return o;
}

bool ExportThemeTemplate(AppState& s) {
    std::wstring parent;
    if (!PickFolder(s, parent, l10n::Get(l10n::StringId::ThemePackExport).c_str(), L"theme_pack") || parent.empty())
        return false;
    SYSTEMTIME t{};
    GetLocalTime(&t);
    wchar_t stamp[32]{};
    swprintf_s(stamp, L"%04u%02u%02u-%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
    const std::wstring name = l10n::Get(l10n::StringId::ThemePackMine);
    if (parent.back() != L'\\') parent += L'\\';
    std::wstring folder = parent + name;
    for (int n = 2; GetFileAttributesW(folder.c_str()) != INVALID_FILE_ATTRIBUTES && n < 100; ++n)
        folder = parent + name + L" (" + std::to_wstring(n) + L")";
    const D2D1_COLOR_F a = s.accentColor;
    const auto byte = [](float v) { return static_cast<unsigned>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
    const unsigned accent_rgb = (byte(a.r) << 16) | (byte(a.g) << 8) | byte(a.b);
    const bool ok = CreateDirectoryW(folder.c_str(), nullptr) &&
        WriteUtf8FileAtomic(folder + L"\\manifest.json",
                            BuildThemeTemplateManifest(std::wstring(L"user.theme-") + stamp, name, accent_rgb));
    if (!ok) {
        MessageBoxW(s.hwnd, l10n::Get(l10n::StringId::ThemePackExportFail).c_str(), L"Pulse", MB_OK | MB_ICONWARNING);
        return false;
    }
    NavigateTo(s, folder);
    return true;
}

}  // namespace pulse
