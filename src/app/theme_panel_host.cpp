#include "theme_panel_host.h"

#include "app_commands.h"
#include "app_navigation.h"
#include "app_state.h"
#include "extension_store_ui.h"
#include "icon_themes.h"
#include "layout_sources.h"
#include "theme_packs.h"
#include "theme_pack_apply.h"
#include "window_registry.h"
#include "extensions/manifest.h"
#include "extensions/runtime.h"
#include "../common/json_value.h"
#include "../common/localization.h"
#include "../ui/layout_panel.h"
#include "../ui/ui_view_model.h"
#include "../ui/ui_renderer.h"

#include <algorithm>
#include <array>

namespace pulse {
namespace {

using Sid = l10n::StringId;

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

// A theme card's second line: the looks it is made for and its material
// ("深色 · 亚克力"), then the package when it is named differently from the
// theme (a pack's English name under its Chinese theme name says nothing new).
std::wstring ThemeCardDetail(const InstalledTheme& installed) {
    const extensions::ManifestThemeContribution& theme = *installed.theme;
    // A theme with both looks names them (晨雾 · 夜潮) instead of “浅色和深色”.
    const bool named = theme.base == extensions::ManifestThemeBase::System && !theme.variant_light.zh.empty();
    std::wstring text = named ? Localized(theme.variant_light) + L" · " + Localized(theme.variant_dark)
                      : l10n::Get(theme.base == extensions::ManifestThemeBase::Dark    ? Sid::SettingsThemeDark
                                : theme.base == extensions::ManifestThemeBase::Light ? Sid::SettingsThemeLight
                                                                                     : Sid::ThemeFlyBothLooks);
    if (theme.material.effect && *theme.material.effect != extensions::ManifestMaterialEffect::None) {
        const auto effect = *theme.material.effect;
        text += L" · " + l10n::Get(effect == extensions::ManifestMaterialEffect::Acrylic       ? Sid::ThemeFlyAcrylic
                                   : effect == extensions::ManifestMaterialEffect::LiquidGlass ? Sid::EffectLiquidGlass
                                                                                               : Sid::ThemeFlyMica);
    }
    if (!PackageNameRepeatsTheme(installed)) text += L" · " + installed.package_name;
    return text;
}

// The accent without a theme pack: the settings' custom one, else Windows' (or Pulse's green).
D2D1_COLOR_F SettingsAccent(const app::AppPrefs& p, bool dark) {
    uint32_t rgb = 0;
    if (app::ParseAccentRgb(p.accent_rgb, rgb)) return ui::HexColor(rgb);
    return dark || p.accent_follow_system ? ui::GetAccentColor() : ui::HexColor(0x527D70);
}

ui::ThemePanelCard CardFrom(const ui::Theme& t, std::wstring name, std::wstring by, std::wstring note, bool selected) {
    ui::ThemePanelCard card;
    card.name = std::move(name);
    card.by = std::move(by);
    card.note = std::move(note);
    card.selected = selected;
    card.accent = t.accent;
    card.text = t.text;
    card.secondary = t.text_secondary;
    // Tokens may be translucent (mica, acrylic): the preview draws each over what it sits on,
    // down to a solid window base that matches the theme's text (light text, dark base).
    const auto over = [](D2D1_COLOR_F c, D2D1_COLOR_F under) {
        const float a = std::clamp(c.a, 0.0f, 1.0f);
        return D2D1::ColorF(c.r * a + under.r * (1 - a), c.g * a + under.g * (1 - a), c.b * a + under.b * (1 - a), 1.0f);
    };
    const bool light_text = t.text.r + t.text.g + t.text.b > 1.5f;
    const D2D1_COLOR_F base = over(t.bg, light_text ? D2D1::ColorF(0.11f, 0.11f, 0.12f) : D2D1::ColorF(0.96f, 0.96f, 0.97f));
    card.title = over(t.surface_title, base);
    card.sheet = over(t.surface_sheet, base);
    card.card = over(t.surface_card, card.sheet);
    const D2D1_COLOR_F card_bg = card.card;
    card.tab = over(t.tab_active_bg, card.title);
    card.folder = over(t.icon_folder, card_bg);
    card.file = over(t.icon_file, card_bg);
    card.selection = over(t.list_selected_start.a > 0.01f ? t.list_selected_start : t.selection_bg, card_bg);
    card.divider = over(t.stroke_divider, card_bg);
    return card;
}

// 对比度 / 选中样式 / 标签页 / 图标: saved, then made current in every window.
void SaveLook(AppState& s) {
    if (!s.isolatedTest) s.appPrefs.Save();
    SyncThemeLook(s);
}

void Tune(AppState& s, int row, int value) {
    app::AppPrefs& p = s.appPrefs;
    value = std::clamp(value, 0, 2);
    switch (row) {
    case ui::kTuneMode:  // 浅 / 深 / 跟随系统
        SetThemeMode(s, value == 0 ? 1 : value == 1 ? 2 : 0);
        break;
    case ui::kTuneMaterial: {  // 纯色 / 云母 / 亚克力
        static constexpr std::wstring_view kEffects[] = {L"none", L"mica", L"acrylic-material"};
        s.settings.WindowEffect(kEffects[value]);
        break;
    }
    case ui::kTuneContrast: p.ui_contrast = value; SaveLook(s); break;
    case ui::kTuneSelection: p.ui_selection_style = value; SaveLook(s); break;
    case ui::kTuneTabs: p.ui_tab_style = value; SaveLook(s); break;
    case ui::kTuneFont:  // 小 / 标准 / 大 (设置 › 外观's 90 / 100 / 112 %)
        s.settings.UiFontSize(value);
        break;
    case ui::kTuneIcons: p.ui_icon_two_tone = value == 0 ? 1 : 0; SaveLook(s); break;
    default: return;
    }
    app::ForEachWindowSharingCore(s, [](AppState& window) { if (window.hwnd) InvalidateRect(window.hwnd, nullptr, FALSE); });
}

void SetIconStroke(AppState& s, int hundredths, bool done) {
    s.appPrefs.ui_icon_stroke = ui::NormalizeLookIconStroke(hundredths);
    if (done && !s.isolatedTest) s.appPrefs.Save();
    if (SyncThemeLook(s) || done)
        app::ForEachWindowSharingCore(s, [](AppState& window) { if (window.hwnd) InvalidateRect(window.hwnd, nullptr, FALSE); });
}

constexpr Sid kPresetNames[] = {Sid::SetupModeZen, Sid::SetupModeStandard, Sid::SetupModePro};

int ModeIndexOf(const std::wstring& mode) {
    return mode == L"zen" ? 0 : mode == L"standard" ? 1 : 2;  // as layout_sources.cpp
}

// 组合 › 布局: the three starting points, then pack and saved layouts.
void ChooseMixLayout(AppState& s, int chip) {
    if (chip < 0) return;
    if (chip < 3) {
        SwitchUiMode(s, chip);
        return;
    }
    const auto sources = AvailableLayoutSources(s);
    if (const size_t i = static_cast<size_t>(chip - 3); i < sources.size()) ApplyLayoutSource(s, sources[i].key);
}

void ChooseMix(AppState& s, int row, int chip) {
    if (row == 0) {  // 颜色: as the 主题包 cards
        const auto themes = InstalledThemes();
        if (chip == 0) ChooseThemePack(s, L"");
        else if (chip > 0 && chip <= static_cast<int>(themes.size())) ChooseThemePack(s, themes[static_cast<size_t>(chip - 1)].key);
    } else if (row == 1) {  // 命令图标: Pulse's set, then each pack's (as the 颜色 chips)
        const auto themes = InstalledThemes();
        if (chip == 0) ChooseCommandIconPack(s, L"pulse");
        else if (chip > 0 && chip <= static_cast<int>(themes.size())) ChooseCommandIconPack(s, themes[static_cast<size_t>(chip - 1)].key);
    } else if (row == 2) {  // 文件图标
        const auto icons = InstalledIconThemes();
        if (chip == 0) ChooseIconThemePack(s, L"");
        else if (chip > 0 && chip <= static_cast<int>(icons.size())) ChooseIconThemePack(s, icons[static_cast<size_t>(chip - 1)].key);
    } else if (row == 3) {
        ChooseMixLayout(s, chip);
    }
}

}  // namespace

ui::ThemePanelState ThemePanelStateFor(const AppState& s) {
    const app::AppPrefs& p = s.appPrefs;
    ui::ThemePanelState st;
    st.tab = std::clamp(s.themePanelTab, 0, 2);
    const bool dark = s.darkMode;
    const ui::ThemePalette* active = ui::ActiveThemePalette();
    const D2D1_COLOR_F settings_accent = SettingsAccent(p, dark);
    // 主题包: Pulse's colors, then each installed theme in its own colors.
    st.cards.push_back(CardFrom(ui::MakeThemeWith(dark, settings_accent, nullptr), l10n::Get(Sid::ThemePackBuiltin),
                                l10n::Get(Sid::ThemeFlyBuiltin), l10n::Get(Sid::SetupModeStandard), active == nullptr));
    for (const auto& theme : InstalledThemes()) {
        const auto palette = ThemePaletteFrom(*theme.theme, theme.key);
        // A light or dark theme previews in the look it switches to; a system one in the current look.
        const bool own_dark = theme.theme->base == extensions::ManifestThemeBase::Dark ? true
                            : theme.theme->base == extensions::ManifestThemeBase::Light ? false : dark;
        const D2D1_COLOR_F accent = palette->has_accent ? ui::ThemePaletteAccent(*palette, own_dark) : SettingsAccent(p, own_dark);
        std::wstring note;
        if (!theme.theme->layout.empty())
            if (const auto* manifest = extensions::PackageManifest(theme.package))
                for (const auto& layout : manifest->layouts)
                    if (layout.id == theme.theme->layout) note = Localized(layout.name);
        st.cards.push_back(CardFrom(ui::MakeThemeWith(own_dark, accent, palette.get()), theme.name,
                                    ThemeCardDetail(theme), note,
                                    active && active->key == theme.key));
    }
    // 深浅 / 材质 / 字号.
    st.tune[0] = p.theme_mode == 1 ? 0 : p.theme_mode == 2 ? 1 : 2;
    const ui::WindowEffect eff = EffectiveWindowEffect(p);
    st.tune[1] = eff == ui::WindowEffect::None ? 0 : eff == ui::WindowEffect::Acrylic ? 2 : 1;
    st.tune_disabled[1] = static_cast<uint8_t>((ui::WindowEffectSupported(ui::WindowEffect::Mica) ? 0u : 2u) |
                                               (ui::WindowEffectSupported(ui::WindowEffect::Acrylic) ? 0u : 4u));
    // 对比度 / 选中样式 / 标签页 / 图标: as drawn (the pack's look where not tuned).
    const ui::ThemeAppearance look = EffectiveThemeLook(p);
    st.tune[ui::kTuneContrast] = *look.contrast;
    st.tune[ui::kTuneSelection] = *look.selection;
    st.tune[ui::kTuneTabs] = *look.tabs;
    st.tune[ui::kTuneFont] = p.ui_font_scale <= 90 ? 0 : p.ui_font_scale == 100 ? 1 : p.ui_font_scale == 112 ? 2 : -1;
    st.tune[ui::kTuneIcons] = *look.icon_two_tone ? 0 : 1;
    st.icon_stroke = ui::NormalizeLookIconStroke(*look.icon_stroke);
    // 组合: 颜色 as the cards, 命令图标 from the same packs, then 文件图标 and 布局.
    for (const auto& card : st.cards)
        st.mix[0].push_back({card.name, true, card.accent, card.selected});
    const std::wstring command_icons = !p.ui_command_icons.empty() ? p.ui_command_icons
        : active ? active->key : std::wstring(L"pulse");
    const auto themes = InstalledThemes();
    for (size_t i = 0; i < st.cards.size(); ++i) {
        const bool on = i == 0 ? command_icons == L"pulse" : i - 1 < themes.size() && themes[i - 1].key == command_icons;
        st.mix[1].push_back({st.cards[i].name, true, st.cards[i].accent, on});
    }
    st.mix[2].push_back({l10n::Get(Sid::IconThemeBuiltin), false, {}, p.ui_icon_theme.empty()});
    for (const auto& icons : InstalledIconThemes())
        st.mix[2].push_back({icons.name, false, {}, icons.key == p.ui_icon_theme});
    const bool from_preset = p.ui_layout_source.empty();
    for (int k = 0; k < 3; ++k)
        st.mix[3].push_back({l10n::Get(kPresetNames[k]), false, {}, from_preset && ModeIndexOf(p.ui_mode) == k});
    for (const auto& source : AvailableLayoutSources(s))
        st.mix[3].push_back({source.label, source.has_dot, source.dot, source.key == p.ui_layout_source});
    return st;
}

void RefreshThemePanel(AppState& s) {
    if (s.themePanel && s.themePanel->IsOpen())
        s.themePanel->UpdateTheme(ThemePanelStateFor(s), s.darkMode, s.accentColor);
}

void ToggleThemePanel(AppState& s, const POINT* anchor) {
    if (!s.themePanel) s.themePanel = std::make_unique<ui::LayoutPanel>();
    if (s.themePanel->IsOpen()) {
        s.themePanel->Hide();
        return;
    }
    // The click on 主题 that took the activation away has just closed it.
    if (anchor && GetTickCount64() - s.themePanel->LastHideTick() < 300) return;
    POINT at{};
    if (anchor) {
        at = *anchor;
    } else {
        RECT client{};
        GetClientRect(s.hwnd, &client);
        at = {client.right - static_cast<LONG>(96.0f * s.scale), static_cast<LONG>(s.renderer.TitleBarHeight() + 4.0f * s.scale)};
        ClientToScreen(s.hwnd, &at);
    }
    ui::LayoutPanelCallbacks cb;
    cb.on_theme_tab = [&s](int tab) { s.themePanelTab = tab; RefreshThemePanel(s); };
    cb.on_theme_card = [&s](int card) {
        const auto themes = InstalledThemes();
        if (card == 0) AskApplyThemePack(s, L"");
        else if (card > 0 && card <= static_cast<int>(themes.size())) AskApplyThemePack(s, themes[static_cast<size_t>(card - 1)].key);
        RefreshThemePanel(s);
    };
    cb.on_tune = [&s](int row, int value) { Tune(s, row, value); RefreshThemePanel(s); };
    cb.on_icon_stroke = [&s](int hundredths, bool done) { SetIconStroke(s, hundredths, done); RefreshThemePanel(s); };
    cb.on_mix = [&s](int row, int chip) { ChooseMix(s, row, chip); RefreshThemePanel(s); };
    cb.on_install = [&s] { ExtensionStoreAction(s, static_cast<int>(ui::PackAction::StoreBrowseThemes)); };
    cb.on_edit = [&s] { OpenSettingsTab(s, 0); };   // 更多外观设置: 设置 › 外观
    cb.on_closed = [hwnd = s.hwnd] { if (IsWindow(hwnd)) InvalidateRect(hwnd, nullptr, FALSE); };
    s.themePanel->ShowTheme(s.hwnd, at, s.darkMode, s.accentColor, ThemePanelStateFor(s), std::move(cb));
}

}  // namespace pulse
