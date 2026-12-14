#include "../ui/window_glass_controls.h"
#include "app_internal.h"
#include "extension_store_ui.h"
#include "dialog_management_ui.h"
#include "dialog_management_controller.h"
#include "picker_appearance.h"
#include "app_messages.h"
#include "../common/windows_compat.h"
#include "../common/localization.h"
#include "../ui/settings_page_ids.h"
#include "about_info.h"
#include "app_hover_preview.h"
#include "../ui/preview_format_catalog.h"
#include "../ui/folder_picker_dialog.h"
#include "../common/preview_packs.h"
#include "system_ctx_model.h"
#include "settings_context_tree.h"
#include "settings_context_extension.h"
#include "shortcut_page.h"
#include "content_scope_mode.h"
#include "content_pack_ui.h"
#include "ai_pack_ui.h"
#include "ai_settings_ui.h"
#include "download_source_probe.h"
#include "ai_assistant_settings.h"
#include "update_transport.h"
#include "theme_packs.h"
#include "theme_pack_apply.h"
#include "icon_themes.h"
#include "../ui/ui_renderer.h"
#include "../ui/color_picker.h"
#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>
#include <cwctype>
#include <cmath>

namespace pulse {
namespace {
using I=l10n::StringId;
using H=ui::HitTestResult;
ui::FluentMenuItem Item(int command,I title,bool checked=false) {
    ui::FluentMenuItem item;item.command=command;item.text=l10n::Get(title);item.checked=checked;
    return item;
}

int Popup(AppState& s,std::vector<ui::FluentMenuItem> items) {
    if(!EnsureMenu(s)) return 0;
    s.menu->SetTheme(s.darkMode,s.accentColor);
    POINT pt{};GetCursorPos(&pt);return s.menu->TrackPopup(pt,std::move(items));
}
int Dropdown(AppState& s, int index, std::vector<ui::FluentMenuItem> items) {
    if(!EnsureMenu(s)) return 0;
    s.menu->SetTheme(s.darkMode,s.accentColor);
    const auto r=s.renderer.SettingsDropdownBounds(BuildVm(s,false),index,
        static_cast<float>(s.compositor.Width()),static_cast<float>(s.compositor.Height()));
    POINT corners[]={{static_cast<LONG>(std::lround(r.left)),static_cast<LONG>(std::lround(r.top))},
        {static_cast<LONG>(std::lround(r.right)),static_cast<LONG>(std::lround(r.bottom))}};
    MapWindowPoints(s.hwnd,nullptr,corners,2);
#ifdef PULSE_WITH_SELFTEST
    wchar_t snapshot[32768]{};
    if(s.isolatedTest && GetEnvironmentVariableW(L"PULSE_TEST_DROPDOWN_SHOT",snapshot,ARRAYSIZE(snapshot))) {
        s.menu->SetDropdownRect({corners[0].x,corners[0].y,corners[1].x,corners[1].y});
        for(auto& item:items) if(item.checked) item.glyph=L"\xE73E";
        s.menu->SaveDebugSnapshot(snapshot,items);
    }
#endif
    return s.menu->TrackDropdown(
        {corners[0].x,corners[0].y,corners[1].x,corners[1].y},std::move(items));
}
struct SettingDestination { I title;int page;unsigned expanded; };
constexpr SettingDestination destinations[]={
    // 0 外观
    {I::SettingsTheme,0,0},{I::SettingsThemePack,0,0},{I::SettingsIconTheme,0,0},{I::SettingsThemeColor,0,0},{I::AccentCustomTitle,0,32},{I::SettingsWindowEffect,0,0},{I::SettingsFrameLook,0,0},{I::MenuAcrylic,0,0},
    {I::SettingsWallpaper,0,0},{I::SettingsWallpaperLook,0,0},{I::SettingsWallpaperBlur,0,0},
    {I::SettingsLanguage,0,0},{I::SettingsTextRender,0,0},{I::SettingsUiFontSize,0,0},
    {I::NativeExtensionSettingsTitle,ui::kSettingsPageNativeExtensions,0},
    // 16 界面布局
    {I::SettingsPageUiLayout,ui::kSettingsPageUiLayout,0},{I::UilSecStart,ui::kSettingsPageUiLayout,0},{I::LayoutRowSidebar,ui::kSettingsPageUiLayout,0},
    {I::LayoutTglTabs,ui::kSettingsPageUiLayout,0},{I::LayoutRowAddress,ui::kSettingsPageUiLayout,0},{I::LayoutRowCommands,ui::kSettingsPageUiLayout,0},
    {I::UilToolbarLabels,ui::kSettingsPageUiLayout,0},{I::LayoutTglStatus,ui::kSettingsPageUiLayout,0},{I::UilView,ui::kSettingsPageUiLayout,0},
    {I::UilSecTitle,ui::kSettingsPageUiLayout,0},
    {I::UilSizeSidebar,ui::kSettingsPageUiLayout,0},{I::UilSizeSearch,ui::kSettingsPageUiLayout,0},
    // 9 文件列表
    {I::SettingsDoubleClickInterval,9,0},{I::SettingsClickOpen,9,0},{I::SettingsItemCheckboxes,9,0},{I::SettingsBlankClickBack,9,0},
    {I::SettingsShowHidden,9,0},{I::SettingsShowProtected,9,0},{I::SettingsFolderSort,9,0},
    {I::SettingsRowHeight,9,0},{I::ListZebraRows,9,0},{I::ListSmartDate,9,0},{I::ListSizeBar,9,0},{I::ListTagNameColor,9,0},
    {I::ListSelectionOutline,9,0},{I::ListThumbnailBadges,9,0},{I::MediaColumnsTitle,9,0},{I::FolderCardStyle,9,0},{I::FolderCardLook,9,0},{I::FolderCardPhotos,9,0},{I::FolderCardGlass,9,0},{I::FolderCardTags,9,0},{I::FolderCardFan,9,0},{I::ThumbCache,9,0},{I::AliasMark,9,0},{I::SettingsTreeSticky,9,0},{I::SettingsScrollPastEnd,9,0},
    {I::ListMtimeHint,9,0},{I::ListMtimeRange,9,0},{I::ListMtimePalette,9,0},{I::SyncOneDrive,9,0},{I::SyncSvn,9,0},
    // 10 标签页与窗口
    {I::SettingsOpenPulseIcon,10,0},
    {I::SettingsNewWindowShows,10,0},
    {I::SettingsArrangeMinimized,10,0},
    {I::SettingsArrangeGap,10,0},
    {I::SettingsTabActiveStyle,10,0},{I::SettingsTabLayout,10,0},{I::SettingsTabRows,10,0},
    {I::SettingsHomeFolder,10,0},{I::SettingsStartupOpen,10,0},{I::SettingsNewTabOpen,10,0},{I::SettingsExternalOpen,10,0},
    {I::SettingsVerticalTabs,10,0},{I::PinnedNames,10,0},{I::SettingsCloseTabDoubleClick,10,0},{I::SettingsSidebarNewTab,10,0},{I::SettingsCloseLastTab,10,0},{I::SettingsDimInactivePanes,10,0},
    // 11 启动与集成
    {I::StartupDialogsTitle,11,0},{I::SettingsIntegration,11,0},{I::SettingsDefaultManager,11,0},{I::SettingsOpenFolders,11,0},{I::SettingsWinE,11,0},{I::SettingsThisPc,11,0},
    {I::SettingsRecycleBin,11,0},{I::SettingsExplorerWindows,11,0},
    {I::SettingsLaunch,11,0},{I::SettingsStartInTray,11,0},{I::SettingsKeepRunning,11,0},{I::SettingsNotifyIcon,11,0},{I::SettingsShellTags,11,0},
    // 12 文件操作
    {I::SettingsConfirmDelete,12,0},{I::SettingsShelfShake,12,0},{I::SettingsShelfSensitivity,12,0},{I::SettingsShelfPosition,12,0},{I::SettingsShelfAutoHide,12,0},{I::SettingsTrayIcon,12,0},{I::TrayHideWhenEmpty,12,0},
    {I::SettingsLanDiscovery,12,0},{I::SettingsLanCache,12,0},{I::SettingsNetworkRecent,12,0},{I::SettingsRecentItems,12,0},{I::NetworkShowHiddenShares,12,0},
    {I::SettingsClearNetwork,12,0},{I::SettingsChangeTracking,12,0},
    {I::GlobalSearch,1,0},{I::GlobalSearchHotkey,1,0},{I::GlobalSearchDoubleCtrl,1,0},{I::GlobalSearchDoubleCtrlGap,1,0},{I::GlobalSearchApps,1,0},{I::GlobalSearchAppsFirst,1,0},{I::DialogJumpBar,11,0},{I::DialogJumpAuto,11,0},{I::SearchPinyin,1,0},{I::JumpHistory,1,0},{I::ContentIndexManage,1,0},{I::IndexLocation,1,2},{I::LocalDrives,1,2},
    {I::Exclusions,1,2},{I::ServerFolders,1,2},{I::SettingsContextMenu,2,0},{I::SettingsContextLargeIcons,2,0},{I::SettingsOpenWithMru,2,0},{I::SettingsDuplicates,4,0},{I::QuickPreview,5,4},{I::PreviewPacks,8,0},{I::DownloadSourceTitle,8,0},
    {I::SettingsAboutDiagnostics,3,0},{I::SettingsShowPerformance,3,0},{I::SettingsHints,3,0},{I::SettingsHintsReset,3,0},{I::SettingsTransfer,3,0},{I::SettingsAutoUpdate,3,0},
};
std::vector<ui::FluentMenuItem> FilterSettings(const std::wstring& query) {
    std::wstring needle=query;std::transform(needle.begin(),needle.end(),needle.begin(),towlower);
    std::vector<std::wstring> tokens;
    for (size_t start = 0; start < needle.size();) {
        while (start < needle.size() && iswspace(needle[start])) ++start;
        size_t end = start;
        while (end < needle.size() && !iswspace(needle[end])) ++end;
        if (end > start) tokens.push_back(needle.substr(start, end - start));
        start = end;
    }
    std::vector<ui::FluentMenuItem> items;
    const I pages[]={I::SettingsAppearance,I::SettingsSearchIndex,I::SettingsContextMenu,I::SettingsAboutDiagnostics,I::SettingsDuplicates,I::QuickPreview,
                     I::SettingsContextMenu,I::KeyboardShortcuts,I::PreviewPacks,I::SettingsFileList,I::SettingsPageTabs,
                     I::SettingsPageSystem,I::SettingsPageFileOps};
    for(size_t i=0;i<std::size(destinations);++i) {
        auto item=Item(static_cast<int>(i)+1,destinations[i].title);
        item.shortcut=l10n::Get(destinations[i].page == ui::kSettingsPageNativeExtensions ? I::PreviewPacks
            : destinations[i].page == ui::kSettingsPageUiLayout ? I::SettingsPageUiLayout : pages[destinations[i].page]);
        std::wstring haystack=item.text+L" "+item.shortcut;
        switch (destinations[i].title) {
        case I::SettingsTheme: haystack += L" " + l10n::Get(I::SettingsThemeDesc); break;
        case I::SettingsThemeColor: haystack += L" " + l10n::Get(I::SettingsThemeColorDesc); break;
        case I::SettingsThemePack: haystack += L" " + l10n::Get(I::SettingsThemePackDesc); break;
        case I::SettingsIconTheme: haystack += L" " + l10n::Get(I::SettingsIconThemeDesc); break;
        case I::SettingsWindowEffect: haystack += L" " + l10n::Get(I::SettingsWindowEffectDesc); break;
        case I::SettingsFrameLook: haystack += L" " + l10n::Get(I::SettingsFrameLookDesc); break;
        case I::MenuAcrylic: haystack += L" " + l10n::Get(I::MenuAcrylicDesc); break;
        case I::SettingsWallpaper: haystack += L" " + l10n::Get(I::SettingsWallpaperDesc); break;
        case I::SettingsWallpaperLook: haystack += L" " + l10n::Get(I::SettingsWallpaperLookDesc); break;
        case I::SettingsWallpaperBlur: haystack += L" " + l10n::Get(I::SettingsWallpaperBlurDesc); break;
        case I::SettingsLanguage: haystack += L" " + l10n::Get(I::SettingsLanguageDesc); break;
        case I::SettingsTextRender: haystack += L" " + l10n::Get(I::SettingsTextRenderDesc); break;
        case I::SettingsUiFontSize: haystack += L" " + l10n::Get(I::SettingsUiFontSizeDesc); break;
        case I::SettingsClickOpen: haystack += L" " + l10n::Get(I::SettingsClickOpenDesc); break;
        case I::SettingsItemCheckboxes: haystack += L" " + l10n::Get(I::SettingsItemCheckboxesDesc); break;
        case I::SettingsDoubleClickInterval: haystack += L" " + l10n::Get(I::SettingsDoubleClickIntervalDesc); break;
        case I::SettingsBlankClickBack: haystack += L" " + l10n::Get(I::SettingsBlankClickBackDesc); break;
        case I::SettingsShowHidden: haystack += L" " + l10n::Get(I::SettingsShowHiddenDesc); break;
        case I::SettingsShowProtected: haystack += L" " + l10n::Get(I::SettingsShowProtectedDesc); break;
        case I::SettingsFolderSort: haystack += L" " + l10n::Get(I::SettingsFolderSortDesc); break;
        case I::SettingsRowHeight: haystack += L" " + l10n::Get(I::SettingsRowHeightDesc); break;
        case I::ListZebraRows: haystack += L" " + l10n::Get(I::ListZebraRowsDesc); break;
        case I::ListSmartDate: haystack += L" " + l10n::Get(I::ListSmartDateDesc); break;
        case I::ListSizeBar: haystack += L" " + l10n::Get(I::ListSizeBarDesc); break;
        case I::ListTagNameColor: haystack += L" " + l10n::Get(I::ListTagNameColorDesc); break;
        case I::ListSelectionOutline: haystack += L" " + l10n::Get(I::ListSelectionOutlineDesc); break;
        case I::ListThumbnailBadges: haystack += L" " + l10n::Get(I::ListThumbnailBadgesDesc); break;
        case I::FolderCardStyle: haystack += L" " + l10n::Get(I::FolderCardStyleDesc); break;
        case I::FolderCardLook:
            haystack += L" " + l10n::Get(I::FolderCardLookDesc);
            for (const I name : {I::FolderCardMix, I::FolderCardSilver, I::FolderCardChampagne, I::FolderCardViolet,
                                 I::FolderCardCrimson, I::FolderCardJade, I::FolderCardMist, I::FolderCardPlum})
                haystack += L" " + l10n::Get(name);
            break;
        case I::FolderCardPhotos: haystack += L" " + l10n::Get(I::FolderCardPhotosDesc); break;
        case I::FolderCardTags: haystack += L" " + l10n::Get(I::FolderCardTagsDesc); break;
        case I::FolderCardFan: haystack += L" " + l10n::Get(I::FolderCardFanDesc); break;
        case I::FolderCardGlass: haystack += L" " + l10n::Get(I::FolderCardGlassDesc); break;
        case I::ThumbCache: haystack += L" " + l10n::Get(I::ThumbCacheDesc); break;
        case I::AliasMark: haystack += L" " + l10n::Get(I::AliasMarkDesc); break;
        case I::SettingsTreeSticky: haystack += L" " + l10n::Get(I::SettingsTreeStickyDesc); break;
        case I::SettingsScrollPastEnd: haystack += L" " + l10n::Get(I::SettingsScrollPastEndDesc); break;
        case I::ListMtimeHint: haystack += L" " + l10n::Get(I::ListMtimeHintDesc); break;
        case I::ListMtimeRange: haystack += L" " + l10n::Get(I::ListMtimeRangeDesc); break;
        case I::ListMtimePalette: haystack += L" " + l10n::Get(I::ListMtimePaletteDesc); break;
        case I::SyncOneDrive: haystack += L" " + l10n::Get(I::SyncOneDriveDesc); break;
        case I::SyncSvn: haystack += L" " + l10n::Get(I::SyncSvnDesc); break;
        case I::SettingsOpenPulseIcon: haystack += L" " + l10n::Get(I::SettingsOpenPulseIconDesc); break;
        case I::SettingsNewWindowShows: haystack += L" " + l10n::Get(I::SettingsNewWindowShowsDesc); break;
        case I::SettingsArrangeMinimized: haystack += L" " + l10n::Get(I::SettingsArrangeMinimizedDesc); break;
        case I::SettingsArrangeGap: haystack += L" " + l10n::Get(I::SettingsArrangeGapDesc); break;
        case I::SettingsStartupOpen: haystack += L" " + l10n::Get(I::SettingsStartupOpenDesc); break;
        case I::SettingsTabActiveStyle: haystack += L" " + l10n::Get(I::SettingsTabActiveStyleDesc) + L" " + l10n::Get(I::TabActiveStyleLift) + L" " + l10n::Get(I::TabActiveStyleGradient) + L" 渐变 托起 active tab style gradient"; break;
        case I::SettingsTabLayout: haystack += L" " + l10n::Get(I::SettingsTabLayoutDesc) + L" 多排 多行 换行 两排 wrap multi row tab"; break;
        case I::SettingsTabRows: haystack += L" " + l10n::Get(I::SettingsTabRowsDesc) + L" 多排 多行 rows"; break;
        case I::SettingsNewTabOpen: haystack += L" " + l10n::Get(I::SettingsNewTabOpenDesc); break;
        case I::SettingsExternalOpen: haystack += L" " + l10n::Get(I::SettingsExternalOpenDesc); break;
        case I::SettingsVerticalTabs: haystack += L" " + l10n::Get(I::SettingsVerticalTabsDesc); break;
        case I::PinnedNames: haystack += L" " + l10n::Get(I::PinnedNamesDesc); break;
        case I::SettingsCloseTabDoubleClick: haystack += L" " + l10n::Get(I::SettingsCloseTabDoubleClickDesc); break;
        case I::SettingsSidebarNewTab: haystack += L" " + l10n::Get(I::SettingsSidebarNewTabDesc); break;
        case I::SettingsDimInactivePanes: haystack += L" " + l10n::Get(I::SettingsDimInactivePanesDesc); break;
        case I::SettingsContextLargeIcons: haystack += L" " + l10n::Get(I::SettingsContextLargeIconsDesc); break;
        case I::SettingsOpenWithMru: haystack += L" " + l10n::Get(I::SettingsOpenWithMruDesc); break;
        case I::SettingsCloseLastTab: haystack += L" " + l10n::Get(I::SettingsCloseLastTabDesc); break;
        case I::SettingsDefaultManager: haystack += L" " + l10n::Get(I::SettingsDefaultManagerDesc); break;
        case I::SettingsOpenFolders: haystack += L" " + l10n::Get(I::SettingsOpenFoldersDesc); break;
        case I::SettingsWinE: haystack += L" " + l10n::Get(I::SettingsWinEDesc); break;
        case I::SettingsThisPc: haystack += L" " + l10n::Get(I::SettingsThisPcDesc); break;
        case I::SettingsRecycleBin: haystack += L" " + l10n::Get(I::SettingsRecycleBinDesc); break;
        case I::SettingsExplorerWindows: haystack += L" " + l10n::Get(I::SettingsExplorerWindowsDesc); break;
        case I::SettingsLaunch: haystack += L" " + l10n::Get(I::SettingsLaunchDesc); break;
        case I::SettingsStartInTray: haystack += L" " + l10n::Get(I::SettingsStartInTrayDesc); break;
        case I::SettingsKeepRunning: haystack += L" " + l10n::Get(I::SettingsKeepRunningDesc); break;
        case I::SettingsNotifyIcon: haystack += L" " + l10n::Get(I::SettingsNotifyIconDesc); break;
        case I::SettingsShellTags: haystack += L" " + l10n::Get(I::SettingsShellTagsDesc); break;
        case I::SettingsConfirmDelete: haystack += L" " + l10n::Get(I::SettingsConfirmDeleteDesc); break;
        case I::SettingsTrayIcon: haystack += L" " + l10n::Get(I::SettingsTrayIconDesc); break;
        case I::TrayHideWhenEmpty: haystack += L" " + l10n::Get(I::TrayHideWhenEmptyDesc); break;
        case I::SettingsShelfShake: haystack += L" " + l10n::Get(I::SettingsShelfShakeDesc) + L" dropshelf shake 浮动架 晃一晃"; break;
        case I::SettingsShelfSensitivity: haystack += L" " + l10n::Get(I::SettingsShelfSensitivityDesc); break;
        case I::SettingsShelfPosition: haystack += L" " + l10n::Get(I::SettingsShelfPositionDesc); break;
        case I::SettingsShelfAutoHide: haystack += L" " + l10n::Get(I::SettingsShelfAutoHideDesc); break;
        case I::SettingsLanDiscovery: haystack += L" " + l10n::Get(I::SettingsLanDiscoveryDesc); break;
        case I::SettingsLanCache: haystack += L" " + l10n::Get(I::SettingsLanCacheDesc); break;
        case I::SettingsNetworkRecent: haystack += L" " + l10n::Get(I::SettingsNetworkRecentDesc); break;
        case I::SettingsRecentItems: haystack += L" " + l10n::Get(I::SettingsRecentItemsDesc); break;
        case I::SettingsClearNetwork: haystack += L" " + l10n::Get(I::SettingsClearNetworkDesc); break;
        case I::SettingsChangeTracking: haystack += L" " + l10n::Get(I::SettingsChangeTrackingDesc); break;
        case I::GlobalSearch: haystack += L" " + l10n::Get(I::GlobalSearchDesc); break;
        case I::GlobalSearchHotkey: haystack += L" " + l10n::Get(I::GlobalSearchHotkeyDesc); break;
        case I::GlobalSearchDoubleCtrl: haystack += L" " + l10n::Get(I::GlobalSearchDoubleCtrlDesc); break;
        case I::GlobalSearchDoubleCtrlGap: haystack += L" " + l10n::Get(I::GlobalSearchDoubleCtrlGapDesc); break;
        case I::GlobalSearchApps: haystack += L" " + l10n::Get(I::GlobalSearchAppsDesc); break;
        case I::GlobalSearchAppsFirst: haystack += L" " + l10n::Get(I::GlobalSearchAppsFirstDesc); break;
        case I::DialogJumpBar: haystack += L" " + l10n::Get(I::DialogJumpBarDesc); break;
        case I::DialogJumpAuto: haystack += L" " + l10n::Get(I::DialogJumpAutoDesc); break;
        case I::SearchPinyin: haystack += L" " + l10n::Get(I::SearchPinyinDesc); break;
        case I::JumpHistory: haystack += L" " + l10n::Get(I::JumpHistoryDesc); break;
        case I::SettingsShowPerformance: haystack += L" " + l10n::Get(I::SettingsShowPerformanceDesc); break;
        case I::SettingsHints: haystack += L" " + l10n::Get(I::SettingsHintsDesc); break;
        case I::SettingsHintsReset: haystack += L" " + l10n::Get(I::SettingsHintsResetDesc); break;
        case I::SettingsTransfer: haystack += L" " + l10n::Get(I::SettingsTransferDesc); break;
        case I::SettingsAutoUpdate: haystack += L" " + l10n::Get(I::SettingsAutoUpdateDesc); break;
        default: break;
        }
        // Search aliases are accepted input tokens, not additional UI labels.
        if ((needle == L"多开" || needle == L"多開" || needle == L"multiwindow" || needle == L"multi window") &&
            (destinations[i].title == I::SettingsOpenPulseIcon || destinations[i].title == I::SettingsNewWindowShows))
            haystack += L" " + needle;
        if ((needle == L"win+e" || needle == L"win + e") && destinations[i].title == I::SettingsWinE)
            haystack += L" " + needle;
        if (destinations[i].page == 10) {
            for (I alias : {I::SettingsSecOpenWindows, I::SettingsSecArrangeWindows,
                    I::ExternalOpenWindow, I::ExternalOpenTab, I::OpenWindowActivate,
                    I::SettingsArrangeMinimized, I::SettingsArrangeGap})
                haystack += L" " + l10n::Get(alias);
        }

        if (destinations[i].page == 5 || destinations[i].page == 8) {
            // Translate each visible heading separately: the Traditional Chinese
            // phrase table deliberately does not translate unknown concatenations.
            const std::wstring aliases[] = {
                l10n::Get(l10n::StringId::SupportedFormats).c_str(),
                l10n::Get(l10n::StringId::PreviewPacks).c_str(),
                l10n::Get(l10n::StringId::SystemExtensions).c_str(),
                l10n::Get(l10n::StringId::ModernImageFormats).c_str(),
                l10n::Get(l10n::StringId::RAWCameraPhotos).c_str(),
                l10n::Get(l10n::StringId::ArcFamArchive).c_str()};
            for (const auto& alias : aliases) haystack += L" " + alias;
        }
        std::transform(haystack.begin(),haystack.end(),haystack.begin(),towlower);
        if (std::all_of(tokens.begin(), tokens.end(), [&](const std::wstring& token) {
            return haystack.find(token) != std::wstring::npos;
        })) items.push_back(std::move(item));
    }
    if(items.empty()) {auto item=Item(0,I::SettingsNoMatches);item.enabled=false;items.push_back(std::move(item));}
    return items;
}
void FindSetting(AppState& s) {
    StartSettingsSearch(s);
}

void ContentOptions(AppState& s) {
    auto config = s.contentSearch.GetConfig();
    if (config.roots.empty()) return;
    const I encodings[]={I::ContentIndexAutoEncoding,I::ContentIndexUtf8Encoding,I::ContentIndexSystemEncoding,I::ContentIndexGbEncoding};
    std::vector<ui::FluentMenuItem> items;
    // Where unscoped searches look (content_scope_mode.h). Only the shared
    // all-drives configuration has a choice; picked roots are the scope.
    if (config.shared_scope) {
        auto zh=[](const wchar_t* chinese,const wchar_t* english) {
            return l10n::IsChinese() ? l10n::HantText(chinese) : std::wstring(english);
        };
        auto scope=[&](int command,std::wstring text,bool selected) {
            ui::FluentMenuItem item;item.command=command;item.text=std::move(text);
            item.radio_group=true;item.radio=selected;items.push_back(std::move(item));
        };
        const bool all=s.appPrefs.content_scope==static_cast<int>(app::ContentScopeMode::AllDrives);
        scope(11,zh(L"搜索个人文件夹（桌面、文档、下载）",L"Search personal folders (Desktop, Documents, Downloads)"),!all);
        scope(12,zh(L"搜索所有驱动器",L"Search all drives"),all);
        items.back().separator_after=true;
    }
    for(int i=0;i<4;++i) items.push_back(Item(i+1,encodings[i],std::all_of(config.roots.begin(), config.roots.end(),
        [&](const auto& root) { return static_cast<int>(root.encoding) == i; })));
    const int command=Popup(s,std::move(items));
    if(command==11 || command==12) {
        s.appPrefs.content_scope=command==11 ? static_cast<int>(app::ContentScopeMode::UserFolders)
                                             : static_cast<int>(app::ContentScopeMode::AllDrives);
        if(!s.isolatedTest) s.appPrefs.Save();
        app::SetContentScopeMode(s.appPrefs.content_scope);
        InvalidateRect(s.hwnd,nullptr,FALSE);
        return;
    }
    if(command<1 || command>4) return;
    config=s.contentSearch.GetConfig();
    config.default_encoding=static_cast<text::Encoding>(command-1);
    for (auto& root : config.roots) root.encoding=static_cast<text::Encoding>(command-1);
    s.contentSearch.Configure(config);
}
// 系统右键菜单 "只在 Pulse 隐藏": ContextMenuPrefs only, Windows is unchanged.
// Queued with the registry switches; SysCtxApply saves it.
void SysCtxTogglePulse(AppState& s,int row) {
    s.settings.SystemCtx().TogglePulseRow(row);
    InvalidateRect(s.hwnd,nullptr,FALSE);
}
// 应用更改: Pulse's own switches go to ContextMenuPrefs (the same calls as the
// Pulse menu's rows, SettingsController::ToggleUi), the registry ones to the job.
void SysCtxApply(AppState& s) {
    auto& model=s.settings.SystemCtx();
    const auto pulse=model.TakePulseChanges();
    if(!pulse.empty()) {
        for(const auto& [key,hidden]:pulse.hidden) s.ctxMenuPrefs.SetItemEnabled(key,!hidden);
        for(const auto& clsid:pulse.skipped) s.ctxMenuPrefs.SetComDisabled(ipc::HandlerCatalogKey(clsid),true);
        s.ctxMenuPrefs.Save();
    }
    model.ApplyPending();
}
// The observed submenu editor changes only Pulse preferences, independently
// of the queued Windows switches. Keep the popup anchor stable while browsing.
void SysCtxOrganizeTree(AppState& s, const std::wstring& root_key = {}) {
    const HWND owner = s.hwnd;
    POINT anchor{}; GetCursorPos(&anchor);
    std::wstring parent;
    std::wstring notice;
    for (;;) {
        auto page = app::BuildSettingsContextTreePage(s.ctxMenuPrefs, parent, root_key);
        if (!notice.empty()) {
            ui::FluentMenuItem row; row.text = notice; row.enabled = false; row.separator_after = true;
            page.items.insert(page.items.begin(), std::move(row));
        }
        if (!EnsureMenu(s)) return;
        s.menu->SetTheme(s.darkMode, s.accentColor);
        const int command = s.menu->TrackPopup(anchor, std::move(page.items));
        if (!IsWindow(owner) || GetAppState(owner) != &s || command == 0) return;
        const auto found = page.actions.find(command);
        if (found == page.actions.end()) return;
        auto previous = s.ctxMenuPrefs;
        const auto result = app::ApplySettingsContextTreeAction(s.ctxMenuPrefs, found->second, parent);
        notice.clear();
        if (result == app::ContextTreeActionResult::Changed) {
            if (!s.ctxMenuPrefs.Save()) {
                s.ctxMenuPrefs = std::move(previous);
                notice = l10n::Get(I::ContextTreeSaveFailed);
            }
            InvalidateRect(owner, nullptr, FALSE);
        } else if (result == app::ContextTreeActionResult::Rejected) {
            notice = l10n::Get(I::ContextTreeChanged);
        }
    }
}
// 系统右键菜单 row "…": copy the registry path, open the program's folder,
// hide it in Pulse only, delete a leftover (queued like the switches).
// row -1: the selected entry (details panel).
void SysCtxRowMenu(AppState& s,int row) {
    auto& model=s.settings.SystemCtx();
    const std::wstring key=model.RowRegistryPath(row),file=model.RowFile(row);
    const std::wstring pulse_key=model.RowPulseKey(row);
    const std::wstring tree_root=model.RowPulseTreeRoot(row);
    std::vector<ui::FluentMenuItem> items;
    auto add=[&](int command,const wchar_t* text,bool enabled) {
        ui::FluentMenuItem item;item.command=command;item.text=text;item.enabled=enabled;items.push_back(std::move(item));
    };
    const size_t slash=file.find_last_of(L"\\/");
    const std::wstring folder=slash==std::wstring::npos ? std::wstring() : file.substr(0,slash);
    add(1,l10n::Get(l10n::StringId::CopyRegistryPath).c_str(),!key.empty());
    add(2,l10n::Get(l10n::StringId::CopyProgramPath).c_str(),!file.empty());
    add(3,l10n::Get(l10n::StringId::OpenItsFolderInANewTab).c_str(),!folder.empty());
    if(!tree_root.empty()) {
        items.back().separator_after=true;
        add(6,l10n::Get(I::ContextTreeRowEntry).c_str(),true);
    }
    if(!pulse_key.empty()) {
        items.back().separator_after=true;
        add(4,l10n::Get(model.RowPulseHidden(row) ? l10n::StringId::SysCtxRestoreInPulse
                                               : l10n::StringId::SysCtxHideInPulse).c_str(),true);
    }
    if(model.RowDeletable(row)) {
        items.back().separator_after=true;
        const bool deleting=model.RowDeleting(row);
        add(5,deleting ? l10n::Get(l10n::StringId::KeepIt).c_str()
                       : l10n::Get(l10n::StringId::DeleteLeftoverOnApplyChanges).c_str(),true);
    }
    const int command=Popup(s,std::move(items));
    if(command==1) app::CopyTextToClipboard(s.hwnd,key);
    else if(command==2) app::CopyTextToClipboard(s.hwnd,file);
    else if(command==3 && GetFileAttributesW(folder.c_str())!=INVALID_FILE_ATTRIBUTES) NewTab(s,folder);
    else if(command==4) SysCtxTogglePulse(s,row);
    else if(command==5) {model.DeleteRow(row);InvalidateRect(s.hwnd,nullptr,FALSE);}
    else if(command==6) SysCtxOrganizeTree(s,tree_root);
}
void SysCtxOpenFolder(AppState& s,const std::wstring& file) {
    const size_t slash=file.find_last_of(L"\\/");
    if(slash==std::wstring::npos) return;
    const std::wstring folder=file.substr(0,slash);
    if(GetFileAttributesW(folder.c_str())!=INVALID_FILE_ATTRIBUTES) NewTab(s,folder);
}
// 全部还原…: confirm in a menu first; it may need one UAC.
void SysCtxRestoreAll(AppState& s) {
    std::vector<ui::FluentMenuItem> items;
    ui::FluentMenuItem item;item.command=1;
    item.text=l10n::Get(l10n::StringId::UndoEveryChangeMadeSincePulseStarted).c_str();
    items.push_back(std::move(item));
    ui::FluentMenuItem cancel;cancel.command=0;cancel.text=l10n::Get(l10n::StringId::Cancel).c_str();items.push_back(std::move(cancel));
    if(Popup(s,std::move(items))==1) s.settings.SystemCtx().RestoreAll();
}
void SysCtxAction(AppState& s,int index) {
    auto& model=s.settings.SystemCtx();
    if(index==ui::kSysCtxOtherType) {ShowSystemContextExtension(s);return;}
    if(index==ui::kSysCtxTree) {SysCtxOrganizeTree(s);return;}
    if(index==ui::kSysCtxLocalLayer) {OpenSettingsTab(s,2);return;}
    if(index==ui::kSysCtxDetailPulse) {SysCtxTogglePulse(s,-1);return;}
    if(index==ui::kSysCtxLog) {
        const std::wstring dir=model.DataDirectory();
        if(!dir.empty() && SHCreateDirectoryExW(nullptr,dir.c_str(),nullptr)<=ERROR_ALREADY_EXISTS) NewTab(s,dir);
        return;
    }
    if(index>=ui::kSysCtxPulseBase) {SysCtxTogglePulse(s,index-ui::kSysCtxPulseBase);return;}
    if(index>=ui::kSysCtxRemoveBase) {
        // A leftover row's own 删除 / 撤回 button: queued like its switch.
        model.DeleteRow(index-ui::kSysCtxRemoveBase);
        InvalidateRect(s.hwnd,nullptr,FALSE);
        return;
    }
    if(index>=ui::kSysCtxSlowSkipBase) {
        // 概览 buttons. Pulse 跳过 only stops Pulse loading the handler; Windows is unchanged.
        if(index>=ui::kSysCtxMarkRestoreBase) model.RestoreMarkRow(index-ui::kSysCtxMarkRestoreBase);
        else if(index>=ui::kSysCtxSlowToggleBase) model.ToggleSlowRow(index-ui::kSysCtxSlowToggleBase);
        else model.QueueSlowSkip(index-ui::kSysCtxSlowSkipBase);  // saved by 应用更改
        InvalidateRect(s.hwnd,nullptr,FALSE);
        return;
    }
    if(index>=ui::kSysCtxPreviewBase) {
        // Live preview item: arm a drag; a release without moving selects it.
        const int item=index-ui::kSysCtxPreviewBase;
        const auto vm=BuildVm(s,false);
        const auto rect=D2D1::RectF(0,0,static_cast<float>(s.compositor.Width()),static_cast<float>(s.compositor.Height()));
        POINT pt{};GetCursorPos(&pt);ScreenToClient(s.hwnd,&pt);
        const float top=s.renderer.SysCtxPreviewItemTop(vm,rect,item);
        if(std::isnan(top)) return;
        model.BeginPreviewDrag(item,static_cast<float>(pt.y),static_cast<float>(pt.y)-top);
        SetCapture(s.hwnd);
        InvalidateRect(s.hwnd,nullptr,FALSE);
        return;
    }
    if(index>=ui::kSysCtxMoreBase) {SysCtxRowMenu(s,index-ui::kSysCtxMoreBase);return;}
    if(index==ui::kSysCtxDetailCopy) {app::CopyTextToClipboard(s.hwnd,model.RowRegistryPath(-1));return;}
    if(index==ui::kSysCtxDetailFolder) {SysCtxOpenFolder(s,model.RowFile(-1));return;}
    if(index==ui::kSysCtxDetailDelete) model.DeleteRow(-1);
    else if(index==ui::kSysCtxClean) model.DeleteSceneLeftovers();
    else if(index==ui::kSysCtxRestoreAll) SysCtxRestoreAll(s);
    else if(index==ui::kSysCtxRefresh) model.Refresh();
    else if(index==ui::kSysCtxApply) SysCtxApply(s);
    else if(index==ui::kSysCtxDiscard) model.DiscardPending();
    else if(index==ui::kSysCtxUndo) model.Undo();
    else if(index==ui::kSysCtxTabPreview || index==ui::kSysCtxTabDetail) model.SetSideTab(index==ui::kSysCtxTabDetail ? 1 : 0);
    else if(index==ui::kSysCtxDetailSwitch) model.ToggleRow(-1);
    else if(index==ui::kSysCtxOverview) model.ShowOverview();
    else if(index>=ui::kSysCtxSelectBase) model.SelectRow(index-ui::kSysCtxSelectBase);
    else if(index>=ui::kSysCtxRowBase) model.ToggleRow(index-ui::kSysCtxRowBase);
    else if(index>=ui::kSysCtxSceneBase) model.SelectScene(index-ui::kSysCtxSceneBase);
    else if(index>=ui::kSysCtxSubBase) model.SelectSub(index-ui::kSysCtxSubBase);
    else if(index>=ui::kSysCtxFilterBase) model.SetFilter(index-ui::kSysCtxFilterBase);
    // Scenes, filters and details change the page height.
    auto vm=BuildVm(s,false);
    const float maximum=s.renderer.SettingsMaxScroll(vm,static_cast<float>(s.compositor.Width()),static_cast<float>(s.compositor.Height()));
    s.settings.SetScroll(s.settings.scroll(),maximum);
    InvalidateRect(s.hwnd,nullptr,FALSE);
}
}

void FillSettingsSearchVm(AppState& s, ui::WindowViewModel& vm) {
    vm.settings_search_query = s.settingsSearchQuery;
    vm.settings_search_edit_visible = s.hwndSettingsSearchEdit && IsWindowVisible(s.hwndSettingsSearchEdit);
    vm.settings_search_selected = s.settingsSearchSelected;
    const auto now = GetTickCount64();
    {
        // Elastic (back-out) spring over 340 ms, overshooting about 8 percent.
        const auto spring = [now](ULONGLONG at) {
            const double p = at ? (std::min)(1.0, static_cast<double>(now - at) / 340.0) : 1.0;
            const double c1 = 1.3, c3 = c1 + 1.0, q = p - 1.0;
            return 1.0 + c3 * q * q * q + c1 * q * q;
        };
        const double e = spring(s.settingsNavToggleAt);
        const double en = spring(s.settingsNavNarrowToggleAt);
        vm.settings_nav_open_t = static_cast<float>(s.settingsNavNarrowOpen ? en : 1.0 - en);
        vm.settings_nav_collapsed = s.appPrefs.settings_nav_collapsed;
        vm.settings_nav_collapse_t = static_cast<float>(s.appPrefs.settings_nav_collapsed ? e : 1.0 - e);
        // Shot hook: PULSE_SHOT_NAV_COLLAPSED=<t> renders the nav at spring position t (1: folded rail).
        static const float shot_t = [] {
            wchar_t v[16]{};
            return GetEnvironmentVariableW(L"PULSE_SHOT_NAV_COLLAPSED", v, ARRAYSIZE(v)) ? static_cast<float>(_wtof(v)) : -1.0f;
        }();
        if (shot_t >= 0.0f && !s.settingsNavToggleAt) { vm.settings_nav_collapsed = shot_t >= 0.5f; vm.settings_nav_collapse_t = shot_t; }
        // PULSE_SHOT_NAV_OPEN=<t>: a narrow window's rail opened to t.
        static const float shot_open = [] {
            wchar_t v[16]{};
            return GetEnvironmentVariableW(L"PULSE_SHOT_NAV_OPEN", v, ARRAYSIZE(v)) ? static_cast<float>(_wtof(v)) : -1.0f;
        }();
        if (shot_open >= 0.0f && !s.settingsNavNarrowToggleAt) vm.settings_nav_open_t = shot_open;
    }
    if (now < s.settingsSearchTargetUntil) {
        vm.settings_search_target = s.settingsSearchTarget;
        vm.settings_search_target_alpha = static_cast<float>(s.settingsSearchTargetUntil-now) / 1500.0f;
    }
    if (s.settingsSearchQuery.empty()) return;
    for (const auto& item : FilterSettings(s.settingsSearchQuery)) {
        if (item.command <= 0) continue;
        vm.settings_search_results.push_back({item.text, item.shortcut, destinations[item.command-1].page, item.command});
    }
}
namespace {
// Opens the page a destination is on, scrolled to it, and flashes its row (as a search result does).
void RevealSettingsDestination(AppState& s, const SettingDestination& target) {
    s.settingsSearchTarget = static_cast<int>(target.title);
    s.settingsSearchTargetUntil = GetTickCount64()+1500;
    SetTimer(s.hwnd, 0x5352, 40, [](HWND hwnd, UINT, UINT_PTR id, DWORD) {
        InvalidateRect(hwnd, nullptr, FALSE);
        auto* state = reinterpret_cast<AppState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!state || GetTickCount64() >= state->settingsSearchTargetUntil) KillTimer(hwnd, id);
    });
    OpenSettingsTab(s, target.page);
    s.settingsExpanded |= target.expanded;
    auto vm = BuildVm(s, false);
    const float width = static_cast<float>(s.compositor.Width()), height = static_cast<float>(s.compositor.Height());
    s.settings.SetScroll(s.renderer.SettingsDestinationOffset(vm, static_cast<int>(target.title), width, height),
                         s.renderer.SettingsMaxScroll(vm, width, height));
    InvalidateRect(s.hwnd, nullptr, FALSE);
}
} // namespace

void OpenSettingsSearchResult(AppState& s, int index) {
    const auto items = FilterSettings(s.settingsSearchQuery);
    if (index < 0 || index >= static_cast<int>(items.size()) || items[index].command <= 0) return;
    const auto target = destinations[items[index].command-1];
    if (s.hwndSettingsSearchEdit) {
        SetWindowTextW(s.hwndSettingsSearchEdit, L"");
        ShowWindow(s.hwndSettingsSearchEdit, SW_HIDE);
    }
    SetFocus(s.hwnd);
    s.settingsSearchQuery.clear();
    s.settingsSearchSelected = 0;
    RevealSettingsDestination(s, target);
}

bool OpenSettingsDestination(AppState& s, l10n::StringId title) {
    for (const auto& target : destinations) {
        if (target.title != title) continue;
        RevealSettingsDestination(s, target);
        return true;
    }
    return false;
}

#if defined(PULSE_WITH_SELFTEST) || defined(PULSE_WITH_TEST_HOOKS)
bool TestSettingsFilter(const std::wstring& query,I expected) {
    const auto items=FilterSettings(query);
    for(const auto& item:items) if(item.command>0 && destinations[item.command-1].title==expected) return true;
    return false;
}
#endif

bool HandleSettingsControl(AppState& s,const H& hit) {
    if(hit.region==H::SettingsToggle && hit.index>=ui::kGlassPresetHit && hit.index<ui::kGlassSliderHit+7) {
        if(hit.index<ui::kGlassSliderHit) s.settings.GlassChoice(hit.index);
        else {
            const int which=ui::kGlassSliderDrag+hit.index-ui::kGlassSliderHit;
            s.settings.BeginSlider(which);
            s.settings.SliderValue(which,hit.sub_index);
            SetCapture(s.hwnd);
        }
        InvalidateRect(s.hwnd,nullptr,FALSE);
        return true;
    }
    // 设置 › 界面布局 toggles (300 + LayoutPanelToggle, 308 按钮文字).
    if(hit.region==H::SettingsToggle && hit.index>=300 && hit.index<313) {HandleUiLayoutSetting(s,hit.index);return true;}
    switch(hit.region) {
    case H::SettingsUiLayout: HandleUiLayoutSetting(s,hit.index);break;
    case H::SettingsUiSidebar: HandleUiLayoutSetting(s,10+hit.index);break;
    case H::SettingsUiCommands: HandleUiLayoutSetting(s,13+hit.index);break;
    case H::SettingsUiAddress: HandleUiLayoutSetting(s,16+hit.index);break;
    case H::SettingsUiDensity: HandleUiLayoutSetting(s,19+hit.index);break;
    case H::SettingsUiView: HandleUiLayoutSetting(s,22+hit.index);break;
    case H::SettingsUiLite: HandleUiLayoutSetting(s,30+hit.index);break;
    case H::SettingsUiSide: HandleUiLayoutSetting(s,40+hit.index);break;
    case H::SettingsUiDetails: HandleUiLayoutSetting(s,42+hit.index);break;
    case H::SettingsUiExtDock: HandleUiLayoutSetting(s,44+hit.index);break;
    case H::SettingsUiCmdDock: HandleUiLayoutSetting(s,46+hit.index);break;
    case H::SettingsUiFull: HandleUiLayoutSetting(s,48+hit.index);break;
    case H::SettingsUiCards: HandleUiLayoutSetting(s,50+hit.index);break;
    case H::SettingsUiAddrTitle: HandleUiLayoutSetting(s,52+hit.index);break;
    case H::SettingsUiTabLayout: HandleUiLayoutSetting(s,36+hit.index);break;
    case H::SettingsUiTray: HandleUiLayoutSetting(s,32+hit.index);break;
    case H::SettingsUiLabels: HandleUiLayoutSetting(s,34+hit.index);break;
    case H::SettingsOpenPulseIcon: s.settings.OpenPulseIcon(hit.index);break;
    case H::SettingsNewWindowShows: s.settings.NewWindowShows(hit.index);break;
    case H::SettingsArrangeGap: s.settings.ArrangeGap(hit.index);break;
    case H::SettingsStartupOpen: s.settings.StartupOpen(hit.index);break;
    case H::SettingsTabActiveStyle:
        if (hit.index >= 0 && hit.index < 2) { s.appPrefs.tab_active_style = hit.index; s.appPrefs.Save(); }
        break;
    case H::SettingsTabLayout:
        if (!s.appPrefs.vertical_tabs && hit.index>=0 && hit.index<3) { s.appPrefs.tab_layout=hit.index; s.appPrefs.tab_overflow_list=false; s.appPrefs.Save(); }
        break;
    case H::SettingsTabRows:
        if (!s.appPrefs.vertical_tabs && s.appPrefs.tab_layout && hit.index>=0 && hit.index<3) { s.appPrefs.tab_max_rows=hit.index+2; s.appPrefs.Save(); }
        break;
    case H::SettingsNewTabOpen: s.settings.NewTabOpen(hit.index);break;
    case H::SettingsExternalOpen: s.settings.ExternalOpen(hit.index);break;
    case H::SettingsDensity: s.settings.RowHeight(hit.index);break;
    case H::SettingsTextRender: s.settings.TextRendering(hit.index);break;
    case H::SettingsSearchResult: OpenSettingsSearchResult(s, hit.index); break;
    case H::SettingsSearchClear:
        if (s.hwndSettingsSearchEdit) SetWindowTextW(s.hwndSettingsSearchEdit, L"");
        s.settingsSearchQuery.clear(); s.settingsSearchSelected = 0; s.settings.SetScroll(0,0);
        StartSettingsSearch(s);
        InvalidateRect(s.hwnd,nullptr,FALSE); break;
    case H::SettingsNavToggle:
        if (hit.index == 1) {
            s.settingsNavNarrowOpen = !s.settingsNavNarrowOpen;
            s.settingsNavNarrowToggleAt = GetTickCount64();
        } else {
            s.appPrefs.settings_nav_collapsed = !s.appPrefs.settings_nav_collapsed;
            if (!s.isolatedTest) s.appPrefs.Save();
            s.settingsNavToggleAt = GetTickCount64();
        }
        SetTimer(s.hwnd, 0x534E, 15, [](HWND hwnd, UINT, UINT_PTR id, DWORD) {
            InvalidateRect(hwnd, nullptr, FALSE);
            auto* state = reinterpret_cast<AppState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (!state || GetTickCount64() >= (std::max)(state->settingsNavToggleAt, state->settingsNavNarrowToggleAt) + 360) KillTimer(hwnd, id);
        });
        InvalidateRect(s.hwnd,nullptr,FALSE); break;
    case H::SettingsFind: FindSetting(s);break;
    case H::SettingsToggle: {
        // Pulse menu preview: pressing a movable row arms a drag (app_input
        // follows the pointer and drops); the fixed rows do nothing.
        if(hit.index==45) {  // 清除记录 beside 记住常去的位置
            s.core.jumpHistory->Clear();
            InvalidateRect(s.hwnd,nullptr,FALSE);
            return true;
        }
        if(hit.index<ui::kSettingsMenuFixedHit) return false;
        if(hit.index<ui::kSettingsMenuRowHit) return true;
        const auto vm=BuildVm(s,false);
        const auto rect=D2D1::RectF(0,0,static_cast<float>(s.compositor.Width()),static_cast<float>(s.compositor.Height()));
        POINT pt{};GetCursorPos(&pt);ScreenToClient(s.hwnd,&pt);
        const float pos=static_cast<float>(vm.settings_context_tab==2 ? pt.x : pt.y);
        const int item=hit.index-ui::kSettingsMenuRowHit;
        const float start=s.renderer.SettingsMenuRowStart(vm,rect,item);
        if(std::isnan(start)) return true;
        s.settings.BeginMenuDrag(item,pos,pos-start);
        SetCapture(s.hwnd);
        break;
    }
    case H::SettingsDisclosure: {
        if((hit.index<0 || hit.index>3) && (hit.index<8 || hit.index>ui::kGlassAdvancedBit)) return true; // 8-13: 右键菜单 cards
        s.settingsExpanded^=1u<<hit.index;
        if (hit.index == 2 && (s.settingsExpanded & 4u)) ui::DetectPreviewCodecs(true, s.hwnd);
        auto vm=BuildVm(s,false);
        const float maximum=s.renderer.SettingsMaxScroll(vm,static_cast<float>(s.compositor.Width()),static_cast<float>(s.compositor.Height()));
        s.settings.SetScroll(s.settings.scroll(),maximum);break;
    }
    case H::SettingsDialogManagement: DialogManagementAction(s,hit.index);break;
    case H::SettingsIntegration: s.settings.IntegrationAction(hit.index);break;
    case H::SettingsAccentCustom: {
        const auto c = s.accentColor;
        const auto channel = [](float v) { return static_cast<uint32_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
        const uint32_t initial = (channel(c.r) << 16) | (channel(c.g) << 8) | channel(c.b);
        if (hit.index == 1) {
            POINT anchor{};
            GetCursorPos(&anchor);
            uint32_t rgb = initial;
            if (ui::ColorPickerPopup::Pick(s.hwnd, &s.compositor, s.menu.get(), s.scale,
                                           anchor, initial, s.darkMode, rgb))
                s.settings.AccentChoice(false, rgb);
            break;
        }
        s.settingsExpanded ^= 32u;
        if (s.settingsExpanded & 32u) s.settings.SyncCustomAccent(initial);
        auto vm=BuildVm(s,false);
        const float maximum=s.renderer.SettingsMaxScroll(vm,static_cast<float>(s.compositor.Width()),static_cast<float>(s.compositor.Height()));
        s.settings.SetScroll(s.settings.scroll(),maximum);break;
    }
    case H::SettingsPreviewStore: ui::OpenPreviewCodecStore(s.hwnd,hit.index);break;
    case H::SettingsSysCtx: SysCtxAction(s,hit.index);break;
    case H::SettingsShortcuts: ShortcutsAction(s,hit.index);break;
    case H::SettingsAi: pulse::AiSettingsAction(s,hit.index);break;
    case H::SettingsAssistant: pulse::AssistantSettingsClick(s,hit.index);break;
    case H::SettingsPackAction: {
        if (ExtensionStoreAction(s, hit.index)) return true;
        bool refresh=false;
        switch(static_cast<ui::PackAction>(hit.index)) {
        case ui::PackAction::Install: refresh=s.settings.InstallMediaPack(s.hwnd);break;
        case ui::PackAction::Remove: refresh=s.settings.RemoveMediaPack();break;
        case ui::PackAction::Enable: refresh=s.settings.ToggleMediaPack();break;
        case ui::PackAction::ImagesInstall: refresh=s.settings.InstallImagePack(s.hwnd);break;
        case ui::PackAction::ImagesRemove: refresh=s.settings.RemoveImagePack();break;
        case ui::PackAction::ImagesEnable: refresh=s.settings.ToggleImagePack();break;
        case ui::PackAction::RawInstall: refresh=s.settings.InstallRawPack(s.hwnd);break;
        case ui::PackAction::RawRemove: refresh=s.settings.RemoveRawPack();break;
        case ui::PackAction::RawEnable: refresh=s.settings.ToggleRawPack();break;
        case ui::PackAction::Update: refresh=s.settings.UpdatePack(packs::PackId::Media,s.hwnd);break;
        case ui::PackAction::ImagesUpdate: refresh=s.settings.UpdatePack(packs::PackId::Images,s.hwnd);break;
        case ui::PackAction::RawUpdate: refresh=s.settings.UpdatePack(packs::PackId::Raw,s.hwnd);break;
        case ui::PackAction::UseCustom: refresh=s.settings.ToggleCustomFfmpeg();break;
        case ui::PackAction::UseDetected: refresh=s.settings.UseDetectedFfmpeg();break;
        case ui::PackAction::RemoveOnUninstall: s.settings.ToggleRemovePacksOnUninstall();break;
        case ui::PackAction::AutoUpdate: s.settings.ToggleAutoUpdatePacks();break;
        case ui::PackAction::UpdateAll: {
            const auto state=s.settings.Packs();   // a copy: each update refreshes it
            if(!state.update_version.empty()) refresh|=s.settings.UpdatePack(packs::PackId::Media,s.hwnd);
            if(!state.images_update_version.empty()) refresh|=s.settings.UpdatePack(packs::PackId::Images,s.hwnd);
            if(!state.raw_update_version.empty()) refresh|=s.settings.UpdatePack(packs::PackId::Raw,s.hwnd);
            break;
        }
        case ui::PackAction::NativeSettings: OpenSettingsTab(s,ui::kSettingsPageNativeExtensions); return true;
        case ui::PackAction::ManagePacks: s.settings_store_browse = false; s.settings_store_installed = false; OpenSettingsTab(s,8); return true;
        case ui::PackAction::ContentInstall: OfferContentPack(s); return true;
        case ui::PackAction::ContentManage: OpenSettingsTab(s,1); return true;
        case ui::PackAction::AiInstall: OfferAiPack(s); InvalidateRect(s.hwnd,nullptr,FALSE); return true;
        case ui::PackAction::AiRemove: ConfirmRemoveAiPack(s); InvalidateRect(s.hwnd,nullptr,FALSE); return true;
        case ui::PackAction::AiCancel: CancelAiPackInstall(); return true;
        case ui::PackAction::AiManage: OpenSettingsTab(s,ui::kSettingsPageAi); return true;
        case ui::PackAction::DownloadSource: {
            // 自动, 镜像 1, 镜像 2, GitHub (stored values 0, 2, 3, 1); a tested source shows its time.
            const uint32_t order[]={0,2,3,1};
            const int probe_row[]={-1,2,0,1};   // by stored value: the 测速 row
            const I names[]={I::UpdateSourceAuto,I::UpdateSourceGitHub,I::UpdateSourceMirror1,I::UpdateSourceMirror2};
            const I descs[]={I::UpdateSourceAutoDesc,I::UpdateSourceGitHubDesc,I::UpdateSourceMirror1Desc,I::UpdateSourceMirror2Desc};
            const uint32_t current=s.settings.Packs().download_source;
            std::vector<ui::FluentMenuItem> items;
            for(const uint32_t value:order) {
                auto item=Item(static_cast<int>(value)+1,names[value],value==current);
                const int ms=probe_row[value]>=0 ? app::SourceProbeResult(probe_row[value]) : app::kSourceProbeNotRun;
                if(ms>=0) item.shortcut=ms<1000 ? std::to_wstring(ms)+L" ms" : std::to_wstring(ms/1000)+L"."+std::to_wstring(ms%1000/100)+L" s";
                else item.shortcut=l10n::Get(descs[value]);
                items.push_back(std::move(item));
            }
            const int command=Dropdown(s,2,std::move(items));
            if(command>=1 && command<=static_cast<int>(app::kUpdateSourceCount)) s.settings.SetDownloadSource(static_cast<uint32_t>(command-1));
            InvalidateRect(s.hwnd,nullptr,FALSE);
            return true;
        }
        case ui::PackAction::SpeedTest:
            if(!app::SourceProbeRunning()) app::StartSourceProbe(s.hwnd);
            InvalidateRect(s.hwnd,nullptr,FALSE);
            return true;
        case ui::PackAction::TriggerHover:
        case ui::PackAction::TriggerSpace:
            s.settings.PreviewTrigger(hit.index-static_cast<int>(ui::PackAction::TriggerHover));
            if(s.appPrefs.preview_trigger!=app::kPreviewTriggerHover) HideHoverPreview(s);
            break;
        case ui::PackAction::HoverDelayShort:
        case ui::PackAction::HoverDelayMedium:
        case ui::PackAction::HoverDelayLong:
            s.settings.HoverPreviewDelay(hit.index-static_cast<int>(ui::PackAction::HoverDelayShort));break;
        case ui::PackAction::HoverSizeSmall:
        case ui::PackAction::HoverSizeMedium:
        case ui::PackAction::HoverSizeLarge:
        case ui::PackAction::HoverSizeXLarge:
            s.settings.HoverCardSize(hit.index-static_cast<int>(ui::PackAction::HoverSizeSmall));break;
        case ui::PackAction::PreviewSizeFit:
        case ui::PackAction::PreviewSizeStandard:
        case ui::PackAction::PreviewSizeLarge:
        case ui::PackAction::PreviewSizeMaximized:
        case ui::PackAction::PreviewSizeFullScreen:
            s.settings.PreviewSize(hit.index-static_cast<int>(ui::PackAction::PreviewSizeFit));break;
        case ui::PackAction::PreviewRememberSize: s.settings.TogglePreviewRememberSize();break;
        case ui::PackAction::SpaceClose:
        case ui::PackAction::SpacePlayPause:
            s.settings.PreviewSpace(hit.index-static_cast<int>(ui::PackAction::SpaceClose));break;
        case ui::PackAction::LoopAnimations:
        case ui::PackAction::LoopAll:
        case ui::PackAction::LoopNone:
            s.settings.PreviewLoop(hit.index-static_cast<int>(ui::PackAction::LoopAnimations));break;
        case ui::PackAction::HoldOff:
        case ui::PackAction::HoldShort:
        case ui::PackAction::HoldMedium:
        case ui::PackAction::HoldLong:
            s.settings.HoldPreview(hit.index-static_cast<int>(ui::PackAction::HoldOff));break;
        case ui::PackAction::Browse: {
            ui::FolderPickerSpec spec;spec.mode=ui::PickerMode::File;
            spec.title=l10n::Get(l10n::StringId::ChooseFfmpegExe).c_str();
            spec.filters={{L"ffmpeg.exe",L"ffmpeg.exe"}};
            const auto& state=s.settings.Packs();
            const std::wstring& current=!state.custom_path.empty() ? state.custom_path : state.detected_path;
            if(!current.empty()) spec.initial_path=packs::DirectoryOf(current);
            ui::FilePickerResult picked;
            if(ui::ShowFilePicker(s.hwnd,spec,s.darkMode,s.accentColor,picked) && !picked.paths.empty())
                refresh=s.settings.SetCustomFfmpeg(picked.paths.front());
            break;
        }
        case ui::PackAction::OpenFolder: {
            const std::wstring root=s.settings.Packs().root;
            if(!root.empty() && packs::CreateDirectoryChain(root)) NewTab(s,root);
            return true;
        }
        }
        // Thumbnails that failed (or came from the other FFmpeg) are decoded again.
        if(refresh) s.renderer.EvictThumbnails();
        auto vm=BuildVm(s,false);
        const float maximum=s.renderer.SettingsMaxScroll(vm,static_cast<float>(s.compositor.Width()),static_cast<float>(s.compositor.Height()));
        s.settings.SetScroll(s.settings.scroll(),maximum);break;
    }
    case H::SettingsGlobalSearchHotkey: SetFocus(s.hwnd);s.settings.BeginGlobalSearchHotkeyCapture();break;
    case H::SettingsTheme: SetThemeMode(s,hit.index);break;
    case H::SettingsDropdown: {
        std::vector<ui::FluentMenuItem> items;
        if(hit.index==ui::kSettingsDropdownOpenWithMru) {
            const int active=s.ctxMenuPrefs.open_with_mru;
            items.push_back(Item(1,I::ChangeAll,active==-1));
            items.push_back(Item(2,I::Off,active==0));
            for(int cap=1;cap<=8;++cap) {
                ui::FluentMenuItem item;
                item.command=cap+2; item.text=std::to_wstring(cap); item.checked=cap==active;
                items.push_back(std::move(item));
            }
            const int command=Dropdown(s,hit.index,std::move(items));
            if(command>=1 && command<=10 && !s.ctxMenuPrefs.SetOpenWithMruCap(command-2))
                MessageBoxW(s.hwnd,l10n::Get(I::GlobalSearchSaveFailed).c_str(),l10n::Get(I::SettingsOpenWithMru).c_str(),MB_OK | MB_ICONWARNING);
        } else if(hit.index==15) {
            // 图标主题: system icons, then each installed icon theme.
            const auto themes=InstalledIconThemes();
            const std::wstring active=s.appPrefs.ui_icon_theme;
            items.push_back(Item(1,I::IconThemeBuiltin,active.empty()));
            for(size_t i=0;i<themes.size();++i) {
                ui::FluentMenuItem item;item.command=static_cast<int>(i)+2;item.checked=themes[i].key==active;
                item.text=themes[i].name==themes[i].package_name ? themes[i].name : themes[i].name+L"  ·  "+themes[i].package_name;
                items.push_back(std::move(item));
            }
            if(themes.empty()) {auto none=Item(1000,I::IconThemeNoneInstalled);none.enabled=false;items.push_back(std::move(none));}
            const int command=Dropdown(s,hit.index,std::move(items));
            if(command==1) ChooseIconThemePack(s,L"");
            else if(command>=2 && command<static_cast<int>(themes.size())+2) ChooseIconThemePack(s,themes[static_cast<size_t>(command-2)].key);
        } else if(hit.index==14) {
            // 主题包: Pulse's colors, each installed theme, then the developer's starting point.
            const auto themes=InstalledThemes();
            const std::wstring active=s.appPrefs.ui_theme;
            items.push_back(Item(1,I::ThemePackBuiltin,active.empty()));
            for(size_t i=0;i<themes.size();++i) {
                ui::FluentMenuItem item;item.command=static_cast<int>(i)+2;item.checked=themes[i].key==active;
                item.text=PackageNameRepeatsTheme(themes[i]) ? themes[i].name : themes[i].name+L"  ·  "+themes[i].package_name;
                items.push_back(std::move(item));
            }
            if(themes.empty()) {auto none=Item(1000,I::ThemePackNoneInstalled);none.enabled=false;items.push_back(std::move(none));}
            items.back().separator_after=true;
            items.push_back(Item(1001,I::ThemePackExport));
            const int command=Dropdown(s,hit.index,std::move(items));
            if(command==1) AskApplyThemePack(s,L"");
            else if(command>=2 && command<static_cast<int>(themes.size())+2) AskApplyThemePack(s,themes[static_cast<size_t>(command-2)].key);
            else if(command==1001) ExportThemeTemplate(s);
        } else if(hit.index==13) {
            constexpr int values[] = {0,200,300,400,500,600,700,800,900,1000};
            for (int i=0;i<static_cast<int>(std::size(values));++i) {
                auto item=Item(i+1,I::DoubleClickSystem,s.appPrefs.double_click_interval_ms==values[i]);
                if (values[i]) item.text=std::to_wstring(values[i])+L" ms";
                items.push_back(std::move(item));
            }
            const int command=Dropdown(s,hit.index,std::move(items));
            if(command>=1 && command<=static_cast<int>(std::size(values))) s.settings.DoubleClickInterval(values[command-1]);
        } else if(hit.index>=10 && hit.index<=12) {
            if(!s.appPrefs.integration_enabled) break;
            const int kind=hit.index-10;
            const bool enabled=kind==0 ? s.appPrefs.integration_folders : kind==1 ? s.appPrefs.integration_this_pc : s.appPrefs.integration_win_e;
            const int value=!enabled ? 0 : kind==0 ? 1 : 1+(kind==1 ? s.appPrefs.open_this_pc : s.appPrefs.open_win_e);
            items.push_back(Item(1,I::IntegrationHandlerExplorer,value==0));
            items.push_back(Item(2,kind==0 ? I::IntegrationHandlerPulse : I::ExternalOpenWindow,value==1));
            if(kind!=0) items.push_back(Item(3,I::ExternalOpenTab,value==2));
            if(kind==2) items.push_back(Item(4,I::OpenWindowActivate,value==3));
            const int command=Dropdown(s,hit.index,std::move(items));
            if(command>=1 && command<=(kind==0 ? 2 : kind==2 ? 4 : 3)) {
                if(kind==0) { if(s.appPrefs.integration_folders!=(command==2)) s.settings.IntegrationAction(1); }
                else if(kind==1) s.settings.OpenThisPc(command-1);
                else s.settings.OpenWinE(command-1);
            }
        } else if(hit.index==0) {
            const I labels[]={I::EffectNone,I::EffectAcrylic,I::EffectMica,I::EffectMicaAlt, I::EffectLiquidGlass};
            for(int i=0;i<ui::kWindowEffectCount;++i) {
                auto item=Item(i+1,labels[i],s.appPrefs.window_effect==ui::WindowEffectId(static_cast<ui::WindowEffect>(i)));
                item.enabled=ui::WindowEffectSupported(static_cast<ui::WindowEffect>(i));items.push_back(std::move(item));
            }
            int command=Dropdown(s,hit.index,std::move(items));if(command>=1 && command<=ui::kWindowEffectCount) s.settings.WindowEffect(ui::WindowEffectId(static_cast<ui::WindowEffect>(command-1)));
        } else {
            const I labels[]={I::LanguageSystem,I::LanguageZhCN,I::LanguageZhTW,I::LanguageEnUS};const wchar_t* ids[]={L"system",L"zh-CN",L"zh-TW",L"en-US"};
            constexpr int count=static_cast<int>(std::size(ids));
            for(int i=0;i<count;++i) items.push_back(Item(i+1,labels[i],s.appPrefs.language==ids[i]));
            int command=Dropdown(s,hit.index,std::move(items));if(command>=1 && command<=count) s.settings.Language(ids[command-1]);
        }
        break;
    }
    case H::SettingsContentAction:
        if(hit.index==1 && !s.contentSearch.InstantMode()) s.contentSearch.Pause(!s.contentSearch.GetStatus().paused);
        else if(hit.index==2) ContentOptions(s);
        else if(hit.index==3 && !s.contentSearch.InstantMode() && !s.contentSearch.GetConfig().roots.empty()) s.contentSearch.Rebuild();
        break;
    case H::SettingsAboutAction:
        if(hit.index==0) {
            if(app::CopyTextToClipboard(s.hwnd,app::AboutRowsText(BuildVm(s,false).settings_about_rows)))
                s.renderer.NotifyCopied(static_cast<int>(H::SettingsAboutAction),0);
        } else if(hit.index>=1 && hit.index<=4) {
            static constexpr const wchar_t* kPages[]={app::kPulseHomepage,app::kPulseReleasesPage,
                                                      app::kLumenPdfHomepage,app::kLumaShotHomepage};
            ShellExecuteW(s.hwnd,L"open",kPages[hit.index-1],nullptr,nullptr,SW_SHOWNORMAL);
        }
        break;
    case H::SettingsReleaseNote: {
        s.settingsReleaseExpanded=s.settingsReleaseExpanded==hit.index?-1:hit.index;
        auto vm=BuildVm(s,false);
        const float maximum=s.renderer.SettingsMaxScroll(vm,static_cast<float>(s.compositor.Width()),static_cast<float>(s.compositor.Height()));
        s.settings.SetScroll(s.settings.scroll(),maximum);break;
    }
    default: return false;
    }
    InvalidateRect(s.hwnd,nullptr,FALSE);return true;
}
// 系统右键菜单 live preview drag, from app_input (pointer captured on press).
bool SysCtxPreviewDragMove(AppState& s,int x,int y,WPARAM buttons) {
    (void)x;
    auto& model=s.settings.SystemCtx();
    if(model.PreviewDragItem()<0) return false;
    if(!(buttons&MK_LBUTTON)) {  // capture lost without WM_LBUTTONUP
        model.EndPreviewDrag();
        if(GetCapture()==s.hwnd) ReleaseCapture();
        InvalidateRect(s.hwnd,nullptr,FALSE);
        return true;
    }
    if(model.PreviewDragMove(static_cast<float>(y))) InvalidateRect(s.hwnd,nullptr,FALSE);
    // Captured: no WM_SETCURSOR arrives, so set the drag cursor here.
    if(model.PreviewDragLive()) SetCursor(LoadCursorW(nullptr,IDC_SIZENS));
    return true;
}

bool SysCtxPreviewDragEnd(AppState& s,int x,int y) {
    auto& model=s.settings.SystemCtx();
    const int item=model.PreviewDragItem();
    if(item<0) return false;
    if(model.PreviewDragLive()) {
        const auto vm=BuildVm(s,false);
        const auto rect=D2D1::RectF(0,0,static_cast<float>(s.compositor.Width()),static_cast<float>(s.compositor.Height()));
        const int zone=s.renderer.SysCtxDropZone(vm,rect,static_cast<float>(x),static_cast<float>(y));
        model.EndPreviewDrag();
        if(zone!=ui::kSysCtxZoneNone) model.DropPreview(item,zone);
    } else {
        model.EndPreviewDrag();
        model.SelectPreview(item);
    }
    if(GetCapture()==s.hwnd) ReleaseCapture();
    InvalidateRect(s.hwnd,nullptr,FALSE);
    return true;
}

bool SysCtxPreviewDragCancel(AppState& s) {
    auto& model=s.settings.SystemCtx();
    if(model.PreviewDragItem()<0) return false;
    model.EndPreviewDrag();
    if(GetCapture()==s.hwnd) ReleaseCapture();
    InvalidateRect(s.hwnd,nullptr,FALSE);
    return true;
}
} // namespace pulse