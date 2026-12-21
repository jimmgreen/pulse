#pragma once

#include "actions/action_settings.h"
#include "app_commands.h"
#include "app_hover_preview.h"
#include "app_network_page.h"
#include "app_state.h"
#include "../ui/window_effect_support.h"
#include "../ui/ui_view_model.h"

#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace pulse::app::discovery {

using I = l10n::StringId;

struct SettingValue {
    int current;
    int baseline;
    bool is_switch;
    bool writable;
    bool resettable;
    I prerequisite{};
};

namespace store_detail {

// Never construct a second AppState or load a profile to render a setting.
inline const AppPrefs& Defaults() {
    static const AppPrefs defaults{};
    return defaults;
}

inline const actions::SetDef* Action(I title) {
    for (const auto& def : actions::SettingDefs())
        if (def.label == title) return &def;
    return nullptr;
}

inline std::optional<int> ActionDefault(I title) {
    const auto& p = Defaults();
    switch (title) {
    case I::SettingsTheme: return 0; // The legacy -1 sentinel resolves to follow Windows.
    case I::SettingsLanguage: return 0;
    case I::SettingsWindowEffect: return static_cast<int>(ui::WindowEffectFromId(p.window_effect));
    case I::SettingsTextRender: return p.text_render;
    case I::SettingsUiFontSize: return p.ui_font_scale;
    case I::MenuAcrylic: return p.menu_acrylic;
    case I::SettingsRowHeight: return p.row_height;
    case I::SettingsClickOpen: return p.single_click_open;
    case I::SettingsNameHighlight: return p.name_highlight;
    case I::SettingsHoverSelect: return p.hover_select;
    case I::SettingsItemCheckboxes: return p.item_checkboxes;
    case I::SettingsBlankClickBack: return p.blank_click_action;
    case I::SettingsShowHidden: return p.show_hidden_files;
    case I::SettingsShowProtected: return p.show_protected_os_files;
    case I::SettingsFolderSort: return p.folder_sort_mode;
    case I::ListSmartDate: return p.list_smart_date;
    case I::ListZebraRows: return p.list_zebra_rows;
    case I::ListSizeBar: return p.list_size_bar;
    case I::ListTagNameColor: return p.list_tag_name_color;
    case I::ListSelectionOutline: return p.list_selection_outline;
    case I::ListThumbnailBadges: return p.list_thumbnail_badges;
    case I::FolderCardStyle: return p.folder_card_style;
    case I::FolderCardPhotos: return p.folder_card_photos;
    case I::FolderCardTags: return p.folder_card_tags;
    case I::FolderCardFan: return p.folder_card_fan;
    case I::MediaColumnsTitle: return p.media_columns;
    case I::SettingsTreeSticky: return p.list_tree_sticky;
    case I::SettingsScrollPastEnd: return p.list_scroll_past_end;
    case I::AliasMark: return 0; // AliasStore::Load defaults to no mark.
    case I::ListMtimeHint: return p.list_mtime_hint;
    case I::ListMtimeRange: return p.list_mtime_range;
    case I::ListMtimeFade: return p.list_mtime_fade;
    case I::ListMtimeBold: return p.list_mtime_bold;
    case I::ListMtimeTree: return p.list_mtime_tree;
    case I::ListMtimeOtherViews: return p.list_mtime_other_views;
    case I::ListMtimeFlash: return p.list_mtime_flash;
    case I::SyncOneDrive: return p.sync_onedrive;
    case I::SyncSvn: return p.sync_svn;
    case I::SettingsStartupOpen: return p.startup_open;
    case I::SettingsNewTabOpen: return p.new_tab_open;
    case I::SettingsOpenPulseIcon: return p.open_pulse_icon;
    case I::SettingsNewWindowShows: return p.new_window_shows;
    case I::SettingsThisPc: return p.integration_this_pc ? p.open_this_pc + 1 : 0;
    case I::SettingsWinE: return p.integration_win_e ? p.open_win_e + 1 : 0;
    case I::SettingsExternalOpen: return p.external_open;
    case I::SettingsTabActiveStyle: return p.tab_active_style;
    case I::SettingsVerticalTabs: return p.vertical_tabs;
    case I::PinnedNames: return p.show_pinned_tab_names;
    case I::SettingsCloseTabDoubleClick: return p.close_tab_on_double_click;
    case I::SettingsSidebarNewTab: return p.sidebar_new_tab;
    case I::SettingsCloseLastTab: return p.close_window_with_last_tab;
    case I::SettingsDimInactivePanes: return p.dim_inactive_panes;
    case I::SettingsLaunch: return p.launch_on_startup;
    case I::SettingsStartInTray: return p.start_in_tray;
    case I::SettingsKeepRunning: return p.keep_running_on_close;
    case I::SettingsNotifyIcon: return p.notify_icon_mode;
    case I::SettingsShellTags: return p.shell_tag_menu;
    case I::IntegrationMaster: return p.integration_enabled;
    case I::SettingsTrayIcon: return p.tray_icon_size;
    case I::TrayHideWhenEmpty: return p.tray_hide_when_empty;
    case I::SettingsShelfShake: return p.shelf_shake_enabled;
    case I::SettingsShelfSensitivity: return p.shelf_shake_sensitivity;
    case I::SettingsShelfPosition: return p.shelf_summon_pos;
    case I::SettingsShelfAutoHide: return p.shelf_auto_hide;
    case I::SettingsChangeTracking: return p.change_tracking_enabled;
    case I::SettingsChangeDays: return p.change_tracking_days;
    case I::SettingsLanDiscovery: return p.lan_discovery;
    case I::SettingsNetworkRecent: return p.network_recent_enabled;
    case I::SettingsRecentItems: return p.recent_items_enabled;
    case I::NetworkShowHiddenShares: return p.show_hidden_shares;
    case I::SettingsConfirmDelete: return p.confirm_recycle_delete;
    case I::GlobalSearch: return p.global_search_enabled;
    case I::SearchPinyin: return p.search_pinyin;
    default: return std::nullopt;
    }
}

struct Choice {
    int value;
    I label;
};

struct LocalSetting {
    I title;
    int (*get)(const AppPrefs&);
    void (*set)(AppState&, int index);
    std::span<const Choice> choices{};
};

template<auto Member>
inline int Pref(const AppPrefs& p) { return static_cast<int>(p.*Member); }

// The network page also uses 40–42. Send search and dialog switches straight
// to their controller, regardless of the page hosting the search results.
template<int Index>
inline void Toggle(AppState& s, int) { s.settings.ToggleUi(Index); }

template<auto Setter>
inline void Select(AppState& s, int index) { (s.settings.*Setter)(index); }

template<int First>
inline void Layout(AppState& s, int index) { HandleUiLayoutSetting(s, First + index); }

inline void SetTabRows(AppState& s, int index) {
    ui::HitTestResult hit{};
    hit.region = ui::HitTestResult::SettingsTabRows;
    hit.index = index;
    HandleSettingsControl(s, hit);
}

inline void SetTrigger(AppState& s, int index) {
    s.settings.PreviewTrigger(index);
    if (s.appPrefs.preview_trigger != kPreviewTriggerHover) HideHoverPreview(s);
}

// A separate list option preserves the layout panel's tab_overflow_list bit
// when restoring an earlier selection. 0..2 retain the native tab_layout ids.
inline constexpr Choice kTabLayouts[] = {
    {0, I::TabLayoutScroll}, {1, I::TabLayoutGrid}, {2, I::TabLayoutFit}, {3, I::UilTabList}};
inline constexpr Choice kRows[] = {{2, I::TabRowsTwo}, {3, I::TabRowsThree}, {4, I::TabRowsFour}};
inline constexpr Choice kGaps[] = {{0, I::ArrangeGapNone}, {1, I::ArrangeGapSix}};
inline constexpr Choice kCtrl[] = {{200, I::DoubleCtrlFast}, {300, I::DoubleCtrlNormal}, {400, I::DoubleCtrlSlow}};
inline constexpr Choice kLan[] = {{0, I::LanCache10Min}, {1, I::LanCache1Hour}, {2, I::LanCacheSession}};
inline constexpr Choice kTrigger[] = {{kPreviewTriggerHover, I::Hover}, {kPreviewTriggerSpace, I::Space}};
inline constexpr Choice kDelay[] = {{300, I::S03S}, {500, I::S05S}, {800, I::S08S}};
inline constexpr Choice kHold[] = {{0, I::HoldPreviewOff}, {300, I::S03S}, {500, I::S05S}, {800, I::S08S}};
inline constexpr Choice kCard[] = {{0, I::UiFontSmall}, {1, I::Medium}, {2, I::UiFontLarge}, {3, I::HoverSizeXLarge}};
inline constexpr Choice kSpace[] = {{1, I::PreviewSpaceClose}, {0, I::PreviewSpacePlay}};
inline constexpr Choice kLoop[] = {{0, I::PreviewLoopAnimations}, {1, I::PreviewLoopAll}, {2, I::PreviewLoopNone}};
inline constexpr Choice kPalette[] = {
    {0, I::MtimePaletteAccent}, {1, I::MtimePaletteHeat}, {2, I::MtimePaletteTeal},
    {3, I::MtimePaletteAmber}, {4, I::MtimePaletteAurora}, {5, I::MtimePaletteGraphite}};
inline constexpr Choice kCovers[] = {
    {0, I::FolderCardMix}, {1, I::FolderCardSilver}, {2, I::FolderCardChampagne}, {3, I::FolderCardViolet},
    {4, I::FolderCardCrimson}, {5, I::FolderCardJade}, {6, I::FolderCardMist}, {7, I::FolderCardPlum}};
inline constexpr Choice kDoubleClick[] = {
    {0, I::DoubleClickSystem}, {200, {}}, {300, {}}, {400, {}}, {500, {}},
    {600, {}}, {700, {}}, {800, {}}, {900, {}}, {1000, {}}};
inline constexpr Choice kSidebar[] = {{0, I::LayoutSegDocked}, {1, I::LayoutSegFloating}, {2, I::LayoutSegHidden}};
inline constexpr Choice kCommands[] = {{0, I::LayoutSegFullCommands}, {1, I::LayoutSegInlineCommands}, {2, I::LayoutSegCollapsed}};
inline constexpr Choice kAddress[] = {{0, I::LayoutSegOwnRow}, {1, I::LayoutSegInTitle}};
inline constexpr Choice kAddressSeparator[] = {{0, I::UilSepChevron}, {1, I::UilSepSlash}, {2, I::UilSepBackslash}};
inline constexpr Choice kCopySeparator[] = {{0, I::UilCopyBackslash}, {1, I::UilCopySlash}, {2, I::UilCopyEscaped}};
inline constexpr Choice kLabels[] = {{1, I::UilSegShowText}, {0, I::UilSegIconOnly}};

inline constexpr LocalSetting kLocalSettings[] = {
    {I::SettingsTabLayout, [](const AppPrefs& p) { return p.tab_overflow_list ? 3 : p.tab_layout; },
        [](AppState& s, int i) { HandleUiLayoutSetting(s, i == 3 ? 36 : 37 + i); }, kTabLayouts},
    {I::SettingsTabRows, Pref<&AppPrefs::tab_max_rows>, SetTabRows, kRows},
    {I::SettingsArrangeGap, Pref<&AppPrefs::arrange_gap>, Select<&SettingsController::ArrangeGap>, kGaps},
    {I::SettingsArrangeMinimized, Pref<&AppPrefs::arrange_include_minimized>, Select<&SettingsController::ArrangeMinimized>},
    {I::SettingsLanCache, Pref<&AppPrefs::lan_cache_mode>, SetLanCacheMode, kLan},
    {I::SettingsDoubleClickInterval, Pref<&AppPrefs::double_click_interval_ms>,
        [](AppState& s, int i) { s.settings.DoubleClickInterval(kDoubleClick[i].value); }, kDoubleClick},
    {I::ListMtimePalette, Pref<&AppPrefs::list_mtime_palette>, Select<&SettingsController::MtimePalette>, kPalette},
    {I::FolderCardLook, Pref<&AppPrefs::folder_card_preset>, Select<&SettingsController::FolderCardPreset>, kCovers},
    {I::GlobalSearchDoubleCtrl, Pref<&AppPrefs::global_search_double_ctrl>, Toggle<40>},
    {I::GlobalSearchDoubleCtrlGap, Pref<&AppPrefs::global_search_double_ctrl_ms>, Select<&SettingsController::DoubleCtrlGap>, kCtrl},
    {I::GlobalSearchApps, Pref<&AppPrefs::global_search_apps>, Toggle<43>},
    {I::GlobalSearchAppsFirst, Pref<&AppPrefs::global_search_apps_first>, Toggle<47>},
    {I::DialogJumpBar, Pref<&AppPrefs::dialog_jump_bar>, Toggle<41>},
    {I::DialogJumpAuto, Pref<&AppPrefs::dialog_jump_auto>, Toggle<42>},
    {I::JumpHistory, Pref<&AppPrefs::jump_history>, Toggle<44>},
    {I::PreviewTrigger, Pref<&AppPrefs::preview_trigger>, SetTrigger, kTrigger},
    {I::HoverDelay, Pref<&AppPrefs::hover_preview_delay_ms>, Select<&SettingsController::HoverPreviewDelay>, kDelay},
    {I::CardSize, Pref<&AppPrefs::hover_card_size>, Select<&SettingsController::HoverCardSize>, kCard},
    {I::HoldPreviewTitle, Pref<&AppPrefs::hold_preview_ms>, Select<&SettingsController::HoldPreview>, kHold},
    {I::PreviewSpaceTitle, Pref<&AppPrefs::preview_space_closes>, Select<&SettingsController::PreviewSpace>, kSpace},
    {I::PreviewLoopTitle, Pref<&AppPrefs::preview_loop>, Select<&SettingsController::PreviewLoop>, kLoop},
    {I::LayoutRowSidebar, Pref<&AppPrefs::ui_sidebar_mode>, Layout<10>, kSidebar},
    {I::LayoutRowCommands, Pref<&AppPrefs::ui_command_mode>, Layout<13>, kCommands},
    {I::LayoutRowAddress, Pref<&AppPrefs::ui_address_in_title>, Layout<16>, kAddress},
    {I::UilAddressSeparator, Pref<&AppPrefs::address_separator>, Layout<320>, kAddressSeparator},
    {I::UilCopySeparator, Pref<&AppPrefs::copy_path_separator>, Layout<323>, kCopySeparator},
    {I::UilToolbarLabels, Pref<&AppPrefs::ui_toolbar_labels>, Layout<34>, kLabels},
    {I::LayoutTglTabs, Pref<&AppPrefs::ui_show_tabs>, [](AppState& s, int) { HandleUiLayoutSetting(s, 300); }},
    {I::LayoutTglStatus, Pref<&AppPrefs::ui_status_bar>, [](AppState& s, int) { HandleUiLayoutSetting(s, 303); }},
    {I::SettingsShowPerformance, Pref<&AppPrefs::show_status_performance>, Toggle<4>},
    {I::SettingsHints, Pref<&AppPrefs::show_hints>, Toggle<24>},
    {I::SettingsAutoUpdate, Pref<&AppPrefs::auto_check_updates>, Toggle<31>},
    // The originals include association recovery or service and index removal.
    {I::SearchSwitch, Pref<&AppPrefs::search_enabled>, nullptr},
    {I::SettingsIntegration, Pref<&AppPrefs::integration_enabled>, nullptr},
    {I::SettingsDefaultManager, Pref<&AppPrefs::integration_enabled>, nullptr},
    {I::SettingsOpenFolders, Pref<&AppPrefs::integration_folders>, nullptr},
    {I::SettingsRecycleBin, Pref<&AppPrefs::integration_recycle_bin>, nullptr},
    {I::SettingsExplorerWindows, Pref<&AppPrefs::take_over_explorer_windows>, nullptr},
};

inline const LocalSetting* Local(I title) {
    for (const auto& def : kLocalSettings)
        if (def.title == title) return &def;
    return nullptr;
}

inline int ChoiceIndex(const LocalSetting& def, int value) {
    if (def.choices.empty()) return value == 0 || value == 1 ? value : -1;
    for (size_t i = 0; i < def.choices.size(); ++i)
        if (def.choices[i].value == value) return static_cast<int>(i);
    return -1;
}

inline I Prerequisite(const AppPrefs& p, I title) {
    switch (title) {
    case I::SettingsShowProtected: if (!p.show_hidden_files) return I::SettingsShowHidden; break;
    case I::SettingsNameHighlight:
    case I::SettingsHoverSelect: if (!p.single_click_open) return I::SettingsClickOpen; break;
    case I::FolderCardLook:
    case I::FolderCardPhotos:
    case I::FolderCardTags:
    case I::FolderCardFan: if (!p.folder_card_style) return I::FolderCardStyle; break;
    case I::ListMtimePalette:
    case I::ListMtimeRange:
    case I::ListMtimeTree:
    case I::ListMtimeFade:
    case I::ListMtimeBold:
    case I::ListMtimeOtherViews:
    case I::ListMtimeFlash:
        if (!p.list_mtime_hint) return I::ListMtimeHint;
        if (title == I::ListMtimeTree && !p.change_tracking_enabled) return I::SettingsChangeTracking;
        break;
    case I::SettingsStartInTray: if (!p.launch_on_startup) return I::SettingsLaunch; break;
    case I::SettingsTabLayout:
    case I::SettingsTabRows:
        if (p.vertical_tabs) return I::SettingsVerticalTabs;
        if (!p.ui_show_tabs) return I::LayoutTglTabs;
        if (title == I::SettingsTabRows && (!p.tab_layout || p.tab_overflow_list)) return I::SettingsTabLayout;
        break;
    case I::LayoutRowAddress:
        if (p.vertical_tabs) return I::SettingsVerticalTabs;
        if (p.ui_show_tabs) return I::LayoutTglTabs;
        break;
    case I::UilToolbarLabels: if (p.ui_command_mode) return I::LayoutRowCommands; break;
    case I::SettingsShelfSensitivity: if (!p.shelf_shake_enabled) return I::SettingsShelfShake; break;
    case I::SettingsChangeDays: if (!p.change_tracking_enabled) return I::SettingsChangeTracking; break;
    case I::SettingsLanCache: if (!p.lan_discovery) return I::SettingsLanDiscovery; break;
    case I::DialogJumpAuto: if (!p.dialog_jump_bar) return I::DialogJumpBar; break;
    case I::GlobalSearch:
    case I::JumpHistory:
    case I::SearchPinyin: if (!p.search_enabled) return I::SearchSwitch; break;
    case I::GlobalSearchDoubleCtrl:
    case I::GlobalSearchDoubleCtrlGap:
    case I::GlobalSearchApps:
    case I::GlobalSearchAppsFirst:
        if (!p.search_enabled) return I::SearchSwitch;
        if (!p.global_search_enabled) return I::GlobalSearch;
        if (title == I::GlobalSearchDoubleCtrlGap && !p.global_search_double_ctrl) return I::GlobalSearchDoubleCtrl;
        if (title == I::GlobalSearchAppsFirst && !p.global_search_apps) return I::GlobalSearchApps;
        break;
    case I::HoverDelay:
    case I::CardSize: if (p.preview_trigger != kPreviewTriggerHover) return I::PreviewTrigger; break;
    case I::SettingsOpenFolders:
    case I::SettingsRecycleBin:
    case I::SettingsExplorerWindows:
    case I::SettingsThisPc:
    case I::SettingsWinE: if (!p.integration_enabled) return I::SettingsIntegration; break;
    default: break;
    }
    return {};
}

inline std::wstring ChoiceText(const Choice& choice) {
    if (choice.label == I{}) return std::to_wstring(choice.value) + L" ms";
    return l10n::Get(choice.label);
}

} // namespace store_detail

inline std::optional<SettingValue> Read(AppState& s, I title) {
    const I prerequisite = store_detail::Prerequisite(s.appPrefs, title);
    const bool enabled = prerequisite == I{} && !s.appPrefs.load_failed;
    if (const auto* d = store_detail::Action(title)) {
        const auto baseline = store_detail::ActionDefault(title);
        if (!baseline) return std::nullopt;
        const int current = d->get(s);
        const bool writable = enabled && (!(d->flags & actions::kSetSys) ||
            title == I::SettingsLaunch || title == I::GlobalSearch);
        const bool resettable = writable && actions::ChoiceIndex(*d, current) >= 0 &&
            actions::ChoiceIndex(*d, *baseline) >= 0;
        return SettingValue{current, *baseline, actions::IsSwitch(*d), writable, resettable, prerequisite};
    }
    if (const auto* d = store_detail::Local(title)) {
        const int current = d->get(s.appPrefs);
        const int baseline = d->get(store_detail::Defaults());
        const bool writable = enabled && d->set;
        const bool resettable = writable && store_detail::ChoiceIndex(*d, current) >= 0 &&
            store_detail::ChoiceIndex(*d, baseline) >= 0;
        return SettingValue{current, baseline, d->choices.empty(), writable, resettable, prerequisite};
    }
    return std::nullopt;
}

inline std::wstring ValueText(I title, int value) {
    if (const auto* d = store_detail::Action(title)) return actions::SettingText(*d, value);
    if (const auto* d = store_detail::Local(title)) {
        if (d->choices.empty()) return l10n::Get(value ? I::AiSetOn : I::AiSetOff);
        for (const auto& choice : d->choices)
            if (choice.value == value) return store_detail::ChoiceText(choice);
        if (title == I::SettingsDoubleClickInterval) return std::to_wstring(value) + L" ms";
        return std::to_wstring(value);
    }
    return {};
}

inline std::vector<std::pair<int, std::wstring>> Choices(I title) {
    std::vector<std::pair<int, std::wstring>> result;
    if (const auto* d = store_detail::Action(title)) {
        for (const auto& choice : d->choices)
            if (choice.key) result.emplace_back(choice.value, actions::SettingText(*d, choice.value));
    } else if (const auto* local = store_detail::Local(title)) {
        for (const auto& choice : local->choices)
            result.emplace_back(choice.value, store_detail::ChoiceText(choice));
    }
    return result;
}

inline bool Apply(AppState& s, I title, int value) {
    // A popup or a history row may outlive the setting it depends on.
    const auto before = Read(s, title);
    if (!before || !before->writable || before->current == value) return false;
    if (before->is_switch && value != 0 && value != 1) return false;
    if (const auto* d = store_detail::Action(title)) {
        const int index = actions::ChoiceIndex(*d, value);
        if (index < 0) return false;
        actions::ApplySetting(s, *d, index);
        // ToggleUi updates the in-memory flag even if Windows rejected the
        // Run key write. Only check that key on an explicit change.
        if (title == I::SettingsLaunch && s.appPrefs.persist && !s.isolatedTest)
            s.appPrefs.launch_on_startup = s.appPrefs.ReadLaunchOnStartup();
        return d->get(s) == value;
    }
    const auto* d = store_detail::Local(title);
    if (!d || !d->set) return false;
    const int index = store_detail::ChoiceIndex(*d, value);
    if (index < 0) return false;
    d->set(s, index);
    return d->get(s.appPrefs) == value;
}

} // namespace pulse::app::discovery
