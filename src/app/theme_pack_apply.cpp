// theme_pack_apply.cpp - 应用主题包 (concept v6): choosing a theme pack asks what it
// should bring, lists how its layout would change the window, and can try it
// for 15 seconds before going back (the trial capsule's 保留 / 恢复).
#include "theme_pack_apply.h"

#include "app_commands.h"
#include "app_messages.h"
#include "app_state.h"
#include "icon_themes.h"
#include "layout_sources.h"
#include "theme_packs.h"
#include "../common/localization.h"
#include "../ui/confirm_dialog.h"

#include <algorithm>
#include <initializer_list>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace pulse {
namespace {

using l10n::StringId;

constexpr UINT_PTR kTrialTimer = 0x54525931;  // "TRY1"
constexpr UINT kTrialMs = 15000;
constexpr size_t kListedChanges = 9;  // then "还有 N 处…"

// Which parts of a pack the dialog's ticks take.
struct ThemeApplyScope {
    bool colors = true;
    bool command_icons = true;
    bool file_icons = true;
    bool layout = false;
};

// A pack being tried: what to put back when it ends.
struct Trial {
    HWND hwnd = nullptr;
    ThemeSelection before;
    std::wstring layout_before;  // the 界面方案 from before; empty while the layout is untouched
    std::wstring layout_source_before;
};
std::optional<Trial> g_trial;

std::wstring Fill(StringId id, std::initializer_list<std::pair<std::wstring_view, std::wstring>> fields) {
    std::wstring text = l10n::Get(id);
    for (const auto& [field, value] : fields)
        if (const size_t at = text.find(field); at != std::wstring::npos) text.replace(at, field.size(), value);
    return text;
}

void CALLBACK TrialTimer(HWND hwnd, UINT, UINT_PTR id, DWORD) {
    KillTimer(hwnd, id);
    PostMessageW(hwnd, WM_THEME_TRIAL, 1, 0);
}

void ApplyScoped(AppState& s, const ThemePackOffer& offer, const ThemeApplyScope& scope) {
    const std::wstring command_icons_before = !s.appPrefs.ui_command_icons.empty() ? s.appPrefs.ui_command_icons
        : s.appPrefs.ui_theme.empty() ? std::wstring(L"pulse") : s.appPrefs.ui_theme;
    const std::wstring file_icons_before = s.appPrefs.ui_icon_theme;
    if (scope.colors) ChooseThemePack(s, offer.key);
    if (!offer.icon_theme.empty()) {
        if (scope.file_icons) {
            if (s.appPrefs.ui_icon_theme != offer.icon_theme) ChooseIconThemePack(s, offer.icon_theme);
        } else if (s.appPrefs.ui_icon_theme != file_icons_before) {
            ChooseIconThemePack(s, file_icons_before);  // the colours without their file icons
        }
    }
    // The colours bring their command icons; unticked, the earlier set stays.
    ChooseCommandIconPack(s, scope.command_icons ? (offer.key.empty() ? L"pulse" : offer.key) : command_icons_before);
    if (!scope.layout || offer.layout_profile.empty()) return;
    if (offer.key.empty()) {
        ApplyFactoryThemeLayout(s);
        return;
    }
    // As 组合 › 布局: the pack's layout becomes the base 界面布局 › 恢复 returns to.
    const auto sources = AvailableLayoutSources(s);
    const bool listed = std::any_of(sources.begin(), sources.end(),
                                    [&](const LayoutSource& source) { return source.key == offer.layout_source; });
    if (listed) ApplyLayoutSource(s, offer.layout_source);
    else ApplyUiProfile(s, offer.layout_profile);
}

void StartTrial(AppState& s, const ThemePackOffer& offer, const ThemeApplyScope& scope) {
    // Trying another pack while one is on trial still goes back to the start.
    if (!g_trial) {
        Trial trial;
        trial.before = CurrentThemeSelection(s);
        g_trial = std::move(trial);
    } else if (g_trial->hwnd && IsWindow(g_trial->hwnd)) {
        KillTimer(g_trial->hwnd, kTrialTimer);
    }
    g_trial->hwnd = s.hwnd;
    if (scope.layout && !offer.layout_profile.empty() && g_trial->layout_before.empty()) {
        g_trial->layout_before = BuildUiProfile(s);
        g_trial->layout_source_before = s.appPrefs.ui_layout_source;
    }
    ApplyScoped(s, offer, scope);
    SetTimer(s.hwnd, kTrialTimer, kTrialMs, TrialTimer);
    std::vector<ui::SnackAction> actions;
    actions.push_back({l10n::Get(StringId::ThemeTrialKeep), WM_THEME_TRIAL, 0});
    actions.push_back({l10n::Get(StringId::ThemeTrialRevert), WM_THEME_TRIAL, 1});
    s.notification_toast.ShowSnack(s.hwnd, ui::SnackIcon::Undo, Fill(StringId::ThemeTrialText, {{L"{theme}", offer.name}}),
                                   l10n::Get(StringId::ThemeTrialDetail), std::move(actions), {}, kTrialMs);
}

}  // namespace

void AskApplyThemePack(AppState& s, const std::wstring& key, std::function<void(HWND)> on_open) {
    auto offer = DescribeThemePack(key);
    const bool builtin = key.empty();
    if (builtin) {
        offer.emplace();
        offer->name = L"Pulse";
        offer->layout_name = l10n::Get(StringId::SetupModeStandard);
        offer->layout_profile = BuildFactoryThemeLayoutProfile();
    }
    if (!offer) return;
    // The built-in tile brings the factory layout; the Colors mix skips this dialog.
    enum class Part { Colors, CommandIcons, FileIcons, Layout };
    std::vector<Part> parts{Part::Colors, Part::CommandIcons};
    if (!offer->icon_theme.empty()) parts.push_back(Part::FileIcons);
    const int changes = offer->layout_profile.empty() ? 0 : UiProfileChangeCount(s, offer->layout_profile);
    if (changes > 0 || builtin) parts.push_back(Part::Layout);

    ui::ConfirmDialogSpec spec;
    spec.title = Fill(StringId::ThemeApplyTitle, {{L"{theme}", offer->name}});
    if (changes > 0) {
        spec.message = Fill(StringId::ThemeApplyLayoutChanges,
                            {{L"{layout}", offer->layout_name}, {L"{n}", std::to_wstring(changes)}});
        const std::vector<std::wstring> names = UiProfileChangeNames(s, offer->layout_profile);
        const size_t listed = (std::min)(names.size(), kListedChanges);
        const wchar_t* separator = l10n::effective_language() == l10n::Language::EnUS ? L", " : L"\u3001";
        // Each name stays on one line (CJK may break between any two characters,
        // so \u201c\u95f4\u8ddd\u201d could end one line and start the next): the list wraps at the
        // separators only. WORD JOINER between a name's characters, not at spaces.
        const auto whole = [](const std::wstring& name) {
            std::wstring out;
            for (size_t k = 0; k < name.size(); ++k) {
                out += name[k];
                const bool high_surrogate = name[k] >= 0xD800 && name[k] <= 0xDBFF;  // never split a pair
                if (k + 1 < name.size() && !high_surrogate && name[k] != L' ' && name[k + 1] != L' ') out += L'\u2060';
            }
            return out;
        };
        for (size_t i = 0; i < listed; ++i) spec.message += (i == 0 ? L"\n" : separator) + whole(names[i]);
        if (changes > static_cast<int>(listed))
            spec.message += L"\n" + Fill(StringId::ThemeApplyLayoutMore,
                                         {{L"{n}", std::to_wstring(changes - static_cast<int>(listed))}});
    } else {
        spec.message = l10n::Get(builtin ? StringId::SetupModeStandardLine : StringId::ThemeApplyNoLayout);
    }
    for (const Part part : parts) {
        switch (part) {
        case Part::Colors: spec.items.push_back(l10n::Get(StringId::ThemeFlyMixColors)); break;
        case Part::CommandIcons: spec.items.push_back(l10n::Get(StringId::ThemeFlyMixCommandIcons)); break;
        case Part::FileIcons: spec.items.push_back(l10n::Get(StringId::ThemeFlyMixIcons)); break;
        case Part::Layout:
            if (builtin) spec.items.push_back(l10n::Get(StringId::ThemeFlyMixLayout) + L" · " + offer->layout_name);
            else spec.items.push_back(Fill(StringId::ThemeApplyScopeLayout, {{L"{n}", std::to_wstring(changes)}}));
            break;
        }
    }
    std::vector<bool> ticks(parts.size(), true);
    spec.item_checks = &ticks;
    // The layout's extensions (set up with it, or their places left empty), and what 恢复 does.
    if (changes > 0) {
        for (const auto& ext : offer->extensions)
            spec.note += Fill(ext.enabled ? StringId::ThemeApplyExtensionReady : StringId::ThemeApplyExtensionOff,
                              {{L"{name}", ext.name}}) + L"\n";
        spec.note += l10n::Get(StringId::ThemeApplyNote);
    }
    spec.confirm_text = l10n::Get(StringId::ThemeApplyConfirm);
    if (!builtin) spec.secondary_text = l10n::Get(StringId::ThemeApplyTry);
    spec.tone = ui::ConfirmTone::Question;
    spec.on_open = std::move(on_open);
    const ui::ConfirmChoice choice = ui::ShowConfirmDialogEx(s.hwnd, spec, s.darkMode, s.accentColor);
    if (choice == ui::ConfirmChoice::Cancel) return;

    ThemeApplyScope scope;
    for (size_t i = 0; i < parts.size(); ++i) {
        const bool on = i < ticks.size() && ticks[i];
        switch (parts[i]) {
        case Part::Colors: scope.colors = on; break;
        case Part::CommandIcons: scope.command_icons = on; break;
        case Part::FileIcons: scope.file_icons = on; break;
        case Part::Layout: scope.layout = on; break;
        }
    }
    if (choice == ui::ConfirmChoice::Secondary) {
        StartTrial(s, *offer, scope);
        return;
    }
    if (g_trial) EndThemeTrial(s, false);  // a pack applied outright ends the trial
    ApplyScoped(s, *offer, scope);
}

void EndThemeTrial(AppState& s, bool revert) {
    if (!g_trial) return;
    const Trial trial = std::move(*g_trial);
    g_trial.reset();
    if (trial.hwnd && IsWindow(trial.hwnd)) KillTimer(trial.hwnd, kTrialTimer);
    if (!revert) return;
    RestoreThemeSelection(s, trial.before);
    if (!trial.layout_before.empty()) {
        ApplyUiProfile(s, trial.layout_before);
        s.appPrefs.ui_layout_source = trial.layout_source_before;
        if (!s.isolatedTest) s.appPrefs.Save();
    }
    s.notification_toast.ReplaceNextSnack();
    s.notification_toast.ShowSnack(s.hwnd, ui::SnackIcon::Undo, l10n::Get(StringId::ThemeTrialReverted), {}, {}, {}, 2500);
}

}  // namespace pulse
