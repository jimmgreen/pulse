// app_input_press.cpp — left-button presses on the settings page, the tray
// strip, the details panel and the sidebar (split from app_input.cpp's
// DispatchLButtonDown).
#include "../ui/settings_page_ids.h"
#include "extensions/native/command_contributions.h"
#include "pane_layout_controls.h"
#include "../ui/view_zoom.h"
#include "../ui/details_tree_drop.h"
#include "file_click_controller.h"
#include "reopen_closed.h"
#include "closed_tabs.h"
#include "git_ui.h"
#include "ai_settings_ui.h"
#include "ai_assistant.h"
#include "ai_assistant_settings.h"
#include "extension_store_actions.h"
#include "folder_alias.h"
#include "app_wall_hint.h"
#include "app_vfs_ops.h"
#include "arrival_select.h"
#include "pane_column_input.h"
#include "keymap.h"
#include "../ui/breadcrumb_dropdown.h"
#include "../ui/ui_renderer.h"
#include "quick_access.h"
#include "workspace_sidebar.h"
#include "tag_manager.h"
#include "tag_view.h"
#include "filter_tag_complete.h"
#include "sidebar_tag_drag.h"
#include "app_prompts.h"
#include "vertical_tabs.h"
#include "favorites_bar.h"
#include "tab_detach.h"
#include "tab_spring.h"
#include "tab_shortcuts.h"
#include "explorer_shortcuts.h"
#include "window_overview_ui.h"
#include "window_management_ui.h"
#include "window_arrange_ui.h"
#include "app_updates.h"
#include "app_internal.h"
#include "button_press_hover.h"
#include "global_search_controller.h"
#include "selection_caps.h"
#include "app_input.h"
#include "app_input_internal.h"
#include "virtual_drop.h"
#include "app_sidebar_refresh.h"
#include "app_hover.h"
#include "partial_redraw.h"
#include "app_hover_preview.h"
#include "app_column_view.h"
#include "column_header_drag.h"
#include "app_details_tree.h"
#include "details_column_menu.h"
#include "../ui/lumatext_renderer.h"
#include "../ui/fluent_menu.h"
#include "../ui/toolbar_picker.h"
#include "../ui/drag_drop.h"
#include "../ops/virtual_file_drop.h"
#include "../ui/file_operation_dialog.h"
#include "../ui/batch_rename_dialog.h"
#include "../ui/quick_preview_window.h"
#include "../ui/typography.h"
#include "../ui/color_picker.h"
#include "../common/localization.h"
#include "../common/text_format.h"
#include "../common/path_utils.h"
#include "../common/diagnostics_exporter.h"
#include "../common/runtime_log.h"
#include "snapshot_patch.h"
#include "session.h"
#include "context_menu.h"
#include "app_network_page.h"
#include "batch_rename.h"
#include "blank_pane_click.h"
#include "drop_staging.h"
#include "drag_shake_watcher.h"
#include "staging_shelf_controller.h"
#include "link_resolve.h"
#include "toolbar_apps.h"
#include "resource.h"
#include "../ops/clipboard.h"
#include "../ipc/ctx_menu_util.h"
#include "../fs/device_path.h"
#include "device_registry.h"
#include "window_identity_ui.h"
#include "window_switcher_ui.h"
#include <windows.h>
#include <windowsx.h>
#include "title_buttons.h"
#include "ui_layout.h"
#include <commctrl.h>
#include <uxtheme.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <thread>
#include <unordered_set>
#include <utility>
#include "extensions/statusbar_registry.h"
#include "extensions/sidebar_registry.h"
#include "extensions/native/ui_adapter.h"
#include "extension_decorators_ui.h"


using namespace pulse;

namespace pulse {

// 设置页: the settings button, its navigation and every settings control.
bool PressSettingsPage(AppState* s, HWND hwnd, const ui::HitTestResult& hit) {
    if (hit.region == ui::HitTestResult::SettingsButton) {
        // The button is settings' tab: it opens where you left off and
        // closes again on a second click.
        if (IsSettingsTab(ActiveTab(*s))) CloseSettings(*s);
        else OpenSettingsTab(*s, s->settings.page());
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsNav ||
        hit.region == ui::HitTestResult::SettingsCtxPivot) {
        app::SelectSettingsPlace(*s, hit.index);
        return true;
    }
    struct TrackSettingsClick {
        AppState& state;
        std::vector<std::pair<int, int>> before;
        ~TrackSettingsClick() {
            if (!before.empty()) app::ObserveSettingsChanges(state, before);
        }
    } changes{*s, IsSettingsTab(ActiveTab(*s)) && hit.region != ui::HitTestResult::SettingsHub &&
        hit.region != ui::HitTestResult::SettingsSearchResult && hit.region != ui::HitTestResult::SettingsFind
        ? app::SettingsSnapshot(*s) : std::vector<std::pair<int, int>>{}};
    if (HandleSettingsControl(*s, hit)) {
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsToggle) {
        // Search master switch: asks before turning off, so it is handled here.
        if (hit.index == 38) ToggleSearchSwitch(*s);
        else if (hit.index == 39) {
            // 别名旁显示小图标: kept with the aliases (aliases.json), not app prefs.
            auto& aliases = app::AliasStore::Instance();
            aliases.SetShowMark(!aliases.ShowMark());
        } else ToggleSetting(*s, hit.index);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsAccent) {
        s->bloom_accent.SetPressed(hit.index);
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsEffect) {
        if (hit.index >= 0 && hit.index < ui::kWindowEffectCount)
            s->settings.WindowEffect(
                ui::WindowEffectId(static_cast<ui::WindowEffect>(hit.index)));
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsFolderSort ||
        hit.region == ui::HitTestResult::SettingsFolderPlacementScope ||
        hit.region == ui::HitTestResult::SettingsFolderLook ||
        hit.region == ui::HitTestResult::SettingsMtimeStyle ||
        hit.region == ui::HitTestResult::SettingsMtimeRange ||
        hit.region == ui::HitTestResult::SettingsMtimePalette ||
        hit.region == ui::HitTestResult::SettingsClickMode ||
        hit.region == ui::HitTestResult::SettingsNameBand ||
        hit.region == ui::HitTestResult::SettingsUiFontSize ||
        hit.region == ui::HitTestResult::SettingsNotifyIcon ||
        hit.region == ui::HitTestResult::SettingsBlankClick ||
        hit.region == ui::HitTestResult::SettingsHomeFolder ||
        hit.region == ui::HitTestResult::SettingsLanCache ||
        hit.region == ui::HitTestResult::SettingsThumbCache) {
        switch (hit.region) {
        case ui::HitTestResult::SettingsUiFontSize: s->settings.UiFontSize(hit.index); break;
        case ui::HitTestResult::SettingsNotifyIcon: s->settings.NotifyIcon(hit.index); break;
        case ui::HitTestResult::SettingsBlankClick: s->settings.BlankClick(hit.index); break;
        case ui::HitTestResult::SettingsHomeFolder: s->settings.HomeFolder(hit.index); break;
        case ui::HitTestResult::SettingsLanCache: SetLanCacheMode(*s, hit.index); break;
        case ui::HitTestResult::SettingsThumbCache: s->settings.ClearThumbCache(); break;
        case ui::HitTestResult::SettingsMtimeStyle: s->settings.MtimeStyle(hit.index); break;
        case ui::HitTestResult::SettingsMtimeRange: s->settings.MtimeRange(hit.index); break;
        case ui::HitTestResult::SettingsMtimePalette: s->settings.MtimePalette(hit.index); break;
        case ui::HitTestResult::SettingsClickMode: s->settings.ClickMode(hit.index); break;
        case ui::HitTestResult::SettingsNameBand: s->settings.ClickMode(2 + hit.index); break;
        case ui::HitTestResult::SettingsFolderLook: s->settings.FolderCardPreset(hit.index); break;
        case ui::HitTestResult::SettingsFolderPlacementScope: s->settings.FolderPlacementScope(hit.index); break;
        default: s->settings.FolderSort(hit.index); break;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsTrayIcon || hit.region == ui::HitTestResult::SettingsDoubleCtrlGap ||
        hit.region == ui::HitTestResult::SettingsShelfSensitivity ||
        hit.region == ui::HitTestResult::SettingsShelfPosition) {
        // 暂存区: 晃动灵敏度 / 浮动架出现在 were hit-tested and drawn but never applied.
        if (hit.region == ui::HitTestResult::SettingsTrayIcon) s->settings.TrayIconSize(hit.index);
        else if (hit.region == ui::HitTestResult::SettingsShelfSensitivity) s->settings.ShelfShakeSensitivity(hit.index);
        else if (hit.region == ui::HitTestResult::SettingsShelfPosition) s->settings.ShelfSummonPosition(hit.index);
        else s->settings.DoubleCtrlGap(hit.index);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsWallpaperLook ||
        hit.region == ui::HitTestResult::SettingsWallpaperBlur ||
        hit.region == ui::HitTestResult::SettingsFrameLook ||
        hit.region == ui::HitTestResult::SettingsFolderGlass ||
        hit.region == ui::HitTestResult::SettingsAccentSlider ||
        hit.region == ui::HitTestResult::SettingsUiSidebarWidth ||
        hit.region == ui::HitTestResult::SettingsUiRowHeight ||
        hit.region == ui::HitTestResult::SettingsUiSearchWidth) {
        const int which = hit.region == ui::HitTestResult::SettingsWallpaperLook ? 0
            : hit.region == ui::HitTestResult::SettingsWallpaperBlur ? 1
            : hit.region == ui::HitTestResult::SettingsFrameLook ? 5
            : hit.region == ui::HitTestResult::SettingsFolderGlass ? 6
            : hit.region == ui::HitTestResult::SettingsUiSidebarWidth ? 7
            : hit.region == ui::HitTestResult::SettingsUiRowHeight ? 8
            : hit.region == ui::HitTestResult::SettingsUiSearchWidth ? 9 : 2 + std::clamp(hit.sub_index, 0, 2);
        s->settings.BeginSlider(which);
        s->settings.SliderValue(which, hit.index);
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsLanguage) {
        static constexpr const wchar_t* languages[] = {L"system", L"zh-CN", L"zh-TW", L"en-US"};
        if (hit.index >= 0 && hit.index < static_cast<int>(std::size(languages)))
            s->settings.Language(languages[hit.index]);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsWallpaper) {
        s->settings.Wallpaper(hit.index);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsIndexVolume) {
        s->settings.ToggleVolume(hit.index);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsIndexAction) {
        s->settings.IndexAction(hit.index);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsIndexExcludeAction) {
        if (hit.index == 0) s->settings.AddExclude();
        else s->settings.SystemExclusionAction(hit.index);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsIndexExcludeRemove) {
        s->settings.RemoveExclude(hit.index);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsNetworkAction) {
        s->settings.NetworkAction(hit.index);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsNetworkRemove) {
        s->settings.RemoveNetwork(hit.index);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsRestore) {
        s->ctxMenuPrefs.ResetToDefaults();
        s->ctxMenuPrefs.Save();
        s->renderer.SetRowActions(app::RowActionMask(s->ctxMenuPrefs.builtin_hidden));
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsDiagnosticsAction) {
        s->settings.DiagnosticsAction(hit.index);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsUpdateAction) {
        if (hit.index == 0) CheckForUpdates(*s);
        else if (hit.index == 1) InstallUpdate(*s);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsDupScope) {
        if (!s->duplicateScan.scanning && hit.index >= 0 && hit.index <= 2) {
            s->duplicateScan.scope = static_cast<app::DuplicateScanScope>(hit.index);
            s->duplicateScan.minimum_file_bytes =
                app::DuplicateScanSession::DefaultMinimumBytes(s->duplicateScan.scope);
            PersistDuplicateScanPrefs(*s);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsDupDrive) {
        if (!s->duplicateScan.scanning && hit.index >= 0) {
            int n = 0;
            for (const auto& volume : s->dup_volume_cache) {
                if (volume.mount_point.empty()) continue;
                if (n == hit.index) {
                    s->duplicateScan.drive_root =
                        app::DuplicateScanSession::NormalizeDriveRoot(volume.mount_point);
                    PersistDuplicateScanPrefs(*s);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    break;
                }
                ++n;
            }
        }
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsDupBrowse) {
        if (!s->duplicateScan.scanning) {
            std::wstring path;
            if (PickFolder(*s, path, l10n::Get(l10n::StringId::DupFolderPlaceholder).c_str(), L"duplicates")) {
                s->duplicateScan.folder_path = std::move(path);
                PersistDuplicateScanPrefs(*s);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsDupMinSize) {
        static constexpr uint64_t kBytes[] = {1024ull, 1024ull * 1024ull, 10ull * 1024ull * 1024ull};
        if (!s->duplicateScan.scanning && hit.index >= 0 && hit.index < 3) {
            s->duplicateScan.minimum_file_bytes = kBytes[hit.index];
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsDupScan) {
        StartDuplicateScan(*s);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsDupCancel) {
        CancelDuplicateScan(*s);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsDupKeep) {
        if (!s->duplicateScan.scanning)
            s->duplicateScan.SetKeep(static_cast<size_t>(hit.index),
                                     static_cast<size_t>(hit.sub_index));
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsDupOpen) {
        OpenDuplicateLocation(*s, static_cast<size_t>(hit.index),
                              static_cast<size_t>(hit.sub_index));
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsDupGroupDelete) {
        RecycleDuplicateGroup(*s, static_cast<size_t>(hit.index));
        return true;
    }
    if (hit.region == ui::HitTestResult::SettingsDupDeleteAll) {
        RecycleAllDuplicateExtras(*s);
        return true;
    }
    return false;
}

// 暂存区 strip and folder compare buttons.
bool PressTrayStrip(AppState* s, HWND hwnd, const ui::HitTestResult& hit) {
    if (hit.region == ui::HitTestResult::TrayCompare) {
        if (hit.index == 0) TrayToggleCompare(*s);
        else if (hit.index == 2) TrayOpenTextDiff(*s);
        else TrayStartContentCompare(*s);
        return true;
    }
    if (hit.region == ui::HitTestResult::TrayStale) {
        if (hit.index == 0) TrayFindStale(*s);
        else TrayRemoveStale(*s);
        return true;
    }
    if (hit.region == ui::HitTestResult::TrayDest) {
        // Recent destination chip: copy the whole tray there; Shift moves.
        SendTrayToDest(*s, hit.path, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
        return true;
    }
    if (hit.region == ui::HitTestResult::TrayRelease) {
        ReleaseTrayBatch(*s, (size_t)hit.index);
        return true;
    }
    if (hit.region == ui::HitTestResult::CompareDiffToggle) {
        ToggleCompareDiffOnly(*s);
        return true;
    }
    if (hit.region == ui::HitTestResult::CompareExit) {
        SetFolderCompare(*s, false);
        return true;
    }
    if (hit.region == ui::HitTestResult::TrayIntent) {
        const auto& batches = s->tray.batches();
        if (hit.index >= 0 && hit.index < static_cast<int>(batches.size())) {
            const bool to_move = !batches[(size_t)hit.index].move_intent;
            s->tray.SetMoveIntent((size_t)hit.index, to_move);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;
    }
    if (hit.region == ui::HitTestResult::TrayClose) {
        s->tray.RemoveBatch((size_t)hit.index);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::TrayItemRemove) {
        // Dismiss: the card tumbles off in a puff of smoke.
        const auto& batches = s->tray.batches();
        if (hit.index >= 0 && hit.index < static_cast<int>(batches.size()) &&
            hit.sub_index >= 0 &&
            hit.sub_index < static_cast<int>(batches[(size_t)hit.index].items.size())) {
            MarkTrayExit(*s, { batches[(size_t)hit.index].items[(size_t)hit.sub_index].path },
                         false);
            SpawnTrayPuffs(*s);
        }
        s->tray.RemoveItem((size_t)hit.index, (size_t)hit.sub_index);
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::TrayClear) {
        // Clear: the visible cards tumble off one after another.
        std::vector<std::wstring> all;
        for (const auto& b : s->tray.batches())
            for (const auto& item : b.items) all.push_back(item.path);
        if (!all.empty()) {
            MarkTrayExit(*s, all, true);
            SpawnTrayPuffs(*s);
        }
        s->tray.Clear();
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    return false;
}

// 详细信息 panel: open, star, more, copy path, attributes, tags.
bool PressDetailsPanel(AppState* s, HWND hwnd, const ui::HitTestResult& hit, const ui::WindowViewModel& vm, int mx, int my) {
    if (hit.region == ui::HitTestResult::DetailsOpen) {
        OpenSelected(*s);
        return true;
    }
    if (hit.region == ui::HitTestResult::DetailsStar) {
        const std::wstring p = SelectedFullPath(*s);
        if (!p.empty()) ToggleStarred(*s, p, vm.details.is_dir
            ? app::PlaceItemKind::Folder : app::PlaceItemKind::File);
        return true;
    }
    if (hit.region == ui::HitTestResult::DetailsMore) {
        if (EnsureMenu(*s)) {
            std::vector<ui::FluentMenuItem> items;
            ui::FluentMenuItem terminal;
            terminal.command = app::CmdOpenTerminal;
            terminal.text = l10n::Get(l10n::StringId::OpenInTerminal);
            terminal.glyph = L"\xE756";
            items.push_back(std::move(terminal));
            if (vm.details.is_dir) {
                ui::FluentMenuItem size;
                size.command = app::CmdDetailsComputeSize;
                size.text = l10n::Get(l10n::StringId::ComputeSize);
                size.glyph = L"\xE8EF";
                items.push_back(std::move(size));
            }
            ui::FluentMenuItem props;
            props.command = app::CmdProperties;
            props.text = l10n::Get(l10n::StringId::Properties);
            props.glyph = L"\xE946";
            props.separator_after = true;
            items.push_back(std::move(props));
            ui::FluentMenuItem shell;
            shell.command = app::CmdDetailsShellMenu;
            shell.text = l10n::Get(l10n::StringId::SystemMenu);
            shell.glyph = L"\xE712";
            items.push_back(std::move(shell));
            POINT point{ mx, my };
            ClientToScreen(hwnd, &point);
            const int cmd = s->menu->TrackPopup(point, std::move(items));
            if (cmd == app::CmdOpenTerminal) {
                std::wstring p = vm.details.path;
                if (!p.empty() && !vm.details.is_dir) p = fs::ParentPath(p);
                if (!p.empty()) s->ops.OpenTerminal(ClipboardPath(p));
            } else if (cmd == app::CmdDetailsComputeSize) {
                if (!vm.details.path.empty()) StartDetailsSizeWalk(*s, vm.details.path);
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (cmd == app::CmdProperties) {
                DispatchMenuCommand(*s, app::CmdProperties);
            } else if (cmd == app::CmdDetailsShellMenu) {
                ShowItemContextMenu(*s, point);
            }
        }
        return true;
    }
    if (hit.region == ui::HitTestResult::DetailsNewTab) {
        if (!vm.details.path.empty()) {
            const std::wstring target = vm.details.path;
            if (vm.details.is_dir) {
                OpenFolderTab(*s, target);
            } else {
                OpenFolderTab(*s, fs::ParentPath(target));
                if (app::Tab* tab = ActiveTab(*s)) {
                    std::wstring leaf = target;
                    if (leaf.starts_with(L"\\\\?\\UNC\\")) leaf = L"\\\\" + leaf.substr(8);
                    else if (leaf.starts_with(L"\\\\?\\")) leaf = leaf.substr(4);
                    const auto slash = leaf.find_last_of(L"\\/");
                    if (slash != std::wstring::npos) leaf = leaf.substr(slash + 1);
                    SelectNameInTab(*s, *tab, leaf);
                }
            }
        }
        return true;
    }
    if (hit.region == ui::HitTestResult::DetailsCopyPath) {
        if (!vm.details.path.empty()) {
            ops::WriteClipboardText(ClipboardPath(vm.details.path));
            s->renderer.NotifyCopied(static_cast<int>(ui::HitTestResult::DetailsCopyPath), 0);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;
    }
    if (hit.region == ui::HitTestResult::DetailsSection) {
        if (app::ToggleDetailsExtensionCollapsed(s->detailsExtensionCollapsed, vm.details.extension_sections, hit.index)) {
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        if (hit.index >= 0 && hit.index < 32) {
            s->detailsCollapsedMask ^= (1u << hit.index);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;
    }
    if (hit.region == ui::HitTestResult::DetailsAttrToggle) {
        if (hit.index == 2) {
            DispatchMenuCommand(*s, app::CmdProperties);
        } else if (!vm.details.path.empty() &&
                   (hit.index == 0 || hit.index == 1)) {
            const DWORD flag = hit.index == 0 ? FILE_ATTRIBUTE_READONLY
                                              : FILE_ATTRIBUTE_HIDDEN;
            DWORD attrs = GetFileAttributesW(vm.details.path.c_str());
            DWORD error = ERROR_SUCCESS;
            if (attrs == INVALID_FILE_ATTRIBUTES) {
                error = GetLastError();
            } else {
                attrs = (attrs ^ flag) & ~FILE_ATTRIBUTE_NORMAL;
                if (SetFileAttributesW(vm.details.path.c_str(), attrs ? attrs : FILE_ATTRIBUTE_NORMAL))
                    RefreshActiveTab(*s, RefreshReason::FileChange);
                else
                    error = GetLastError();
            }
            if (error == ERROR_ACCESS_DENIED || error == ERROR_PRIVILEGE_NOT_HELD)
                s->ops.ShowProperties(vm.details.path);
        }
        return true;
    }
    if (hit.region == ui::HitTestResult::DetailsSecurityChange) {
        DispatchMenuCommand(*s, app::CmdProperties);
        return true;
    }
    if (hit.region == ui::HitTestResult::DetailsRename) {
        RenameSelected(*s);
        return true;
    }
    if (hit.region == ui::HitTestResult::DetailsTagAdd) {
        POINT point{ mx, my };
        ClientToScreen(hwnd, &point);
        ShowTagPicker(*s, point);
        return true;
    }
    if (hit.region == ui::HitTestResult::DetailsPresetTag) {
        if (hit.index >= 0 && hit.index < static_cast<int>(s->places.tags.size()) &&
            !vm.details.path.empty()) {
            const bool assigned = s->places.PathHasTag(vm.details.path, hit.index);
            std::vector<app::TagAdsUpdate> ads_updates;
            s->places.SetTaggedBatch(hit.index, { vm.details.path }, !assigned,
                                     &ads_updates);
            QueueTagAds(*s, std::move(ads_updates));
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;
    }
    return false;
}

// 侧栏: vertical tabs, section headers, rows and their actions.
bool PressSidebar(AppState* s, HWND hwnd, const ui::HitTestResult& hit, const ui::WindowViewModel& vm, int mx, int my) {
    if (hit.region == ui::HitTestResult::ExtensionDockTab) {
        if (hit.index >= 0 && extensions::native::UiAdapter::ActivateDockTab(hwnd, static_cast<size_t>(hit.index))) {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;
    }
    if (hit.region == ui::HitTestResult::ExtensionDockTabClose) {
        if (hit.index >= 0 && extensions::native::UiAdapter::CloseDockTab(hwnd, static_cast<size_t>(hit.index))) {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;
    }
    if (HandleVerticalTabPress(*s, hit)) {
        // Tab rows, the tabs header and the sidebar toggle.
        return true;
    }
    if (hit.region == ui::HitTestResult::SidebarHeaderAction) {
        if (hit.sidebar_action == ui::SidebarAddAction::SaveWorkspace) {
            SaveCurrentWorkspace(*s);
        } else if (hit.sidebar_action == ui::SidebarAddAction::AddNetwork) {
            RunConnectServerDialog(*s);  // 连接服务器
        } else if (hit.sidebar_action == ui::SidebarAddAction::CreateTag) {
            POINT point{ mx, my };
            ClientToScreen(hwnd, &point);
            ShowCreateTagPicker(*s, point);
        } else if (hit.sidebar_action == ui::SidebarAddAction::AddQuickAccess) {
            POINT point{ mx, my };
            ClientToScreen(hwnd, &point);
            ShowQuickAccessAddMenu(*s, point);
        }
        return true;
    }
    if (hit.region == ui::HitTestResult::SidebarHeader) {
        if (extensions::sidebar::IsExtensionSidebarSectionId(hit.sidebar_section)) {
            if (extensions::sidebar::Registry::Instance().ToggleSectionCollapsedBySectionId(
                    extensions::sidebar::WindowKeyFromHandle(hwnd), hit.sidebar_section)) {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return true;
        }
        // Arm the header drag; a release without movement still folds the
        // section, which keeps the header behaving like a plain toggle.
        if (hit.index >= 0 && hit.index < static_cast<int>(vm.sidebar.size())) {
            s->groupDragPending = true;
            s->groupDragActive = false;
            s->groupDragId = vm.sidebar[static_cast<size_t>(hit.index)].id;
            // #80: the This PC title opens This PC (the empty path) on a
            // plain click; the chevron and the rest of the header fold.
            s->groupDragNavigate = hit.sub_index == 1 &&
                vm.sidebar[static_cast<size_t>(hit.index)].navigable;
            s->groupDragPath = s->groupDragNavigate
                ? vm.sidebar[static_cast<size_t>(hit.index)].navigation_path : std::wstring{};
            s->groupDragStartPt = POINT{ mx, my };
            s->groupDragToIndex = -1;
            s->groupGapVisible = false;
            s->groupGapLineY = 0.0f;
            SetCapture(hwnd);
        }
        return true;
    }
    if (hit.region == ui::HitTestResult::SidebarItemAction) {
        std::wstring kind, rest;
        if (app::ParsePulsePath(hit.path, &kind, &rest) && kind == L"workspace")
            s->places.UnpinWorkspace(_wtoi(rest.c_str()));
        InvalidateRect(hwnd, nullptr, FALSE);
        return true;
    }
    if (hit.region == ui::HitTestResult::SidebarItemExpand) {
        if (hit.extension_item_handle != 0) {
            if (extensions::sidebar::Registry::Instance().ToggleExpand(hit.extension_item_handle)) {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return true;
        }
        const int workspace = WorkspaceIndexFromPath(hit.path);
        // 库: a quick-access library row opens to list its folders.
        const auto library = std::find_if(s->sidebar.quick_access.begin(), s->sidebar.quick_access.end(),
            [&](const app::SidebarEntry& entry) {
                return entry.expandable && entry.builtin >= 0 && !entry.library_folders.empty() &&
                       _wcsicmp(entry.path.c_str(), hit.path.c_str()) == 0;
            });
        if (workspace < 0 && library != s->sidebar.quick_access.end()) {
            s->places.library_expanded_mask ^= 1u << library->builtin;
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (workspace >= 0 && workspace < static_cast<int>(s->places.workspaces.size())) {
            auto& item = s->places.workspaces[static_cast<size_t>(workspace)];
            item.expanded = !item.expanded;
            s->places.Save();
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (hit.path == app::MakeStarredPath()) {
            s->starredExpanded = !s->starredExpanded;
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (app::IsTagGroupPath(hit.path)) {
            ToggleTagGroupRow(*s, hit.path);
        }
        return true;
    }
    if (hit.region == ui::HitTestResult::SidebarItem) {
        if (hit.extension_item_handle != 0) {
            const auto res = extensions::sidebar::Registry::Instance().ActivateItem(hit.extension_item_handle);
            if (res.kind == extensions::sidebar::ActivationKind::Navigate && !res.target_path.empty()) {
                OpenSidebarPath(*s, res.target_path);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return true;
        }
        // A section whose rows are the section itself (the starred root, the
        // OneDrive accounts) has no header to grab: dragging a row moves the
        // whole section, and a plain click still navigates on release.
        const bool headerless_row =
            hit.sidebar_section == static_cast<int>(app::SidebarSectionId::Cloud) ||
            (hit.sidebar_section == static_cast<int>(app::SidebarSectionId::Starred) &&
             hit.path == app::MakeStarredPath());
        const app::StarredItem* starred = s->places.FindStarred(hit.path);
        const bool in_starred =
            hit.sidebar_section == static_cast<int>(app::SidebarSectionId::Starred);
        if (in_starred && starred && starred->kind == app::PlaceItemKind::File) {
            OpenPath(*s, hit.path);
            return true;
        }
        if (headerless_row) {
            s->groupDragPending = true;
            s->groupDragActive = false;
            s->groupDragId = hit.sidebar_section;
            s->groupDragPath = hit.path;
            s->groupDragStartPt = POINT{ mx, my };
            s->groupDragToIndex = -1;
            s->groupGapVisible = false;
            s->groupGapLineY = 0.0f;
            SetCapture(hwnd);
        } else if (in_starred && starred) {
            // Defer opening until release. Folder shortcuts can reorder or
            // be pinned; file shortcuts have no Quick access drop action.
            s->starDragPending = true;
            s->starDragActive = false;
            s->starDragStartPt = POINT{ mx, my };
            s->starDragPath = hit.path;
            s->starDragGroup.clear();
            const auto folders = s->places.StarredFolderPaths();
            const auto found = std::find_if(folders.begin(), folders.end(), [&](const auto& p) {
                return _wcsicmp(p.c_str(), hit.path.c_str()) == 0;
            });
            s->starDragTarget = found == folders.end()
                ? 0 : static_cast<size_t>(found - folders.begin());
            SetCapture(hwnd);
        } else if (std::wstring qa_row_key = QuickAccessRowKey(*s, vm, hit.sidebar_section,
                                                               hit.sidebar_item);
                   !qa_row_key.empty()) {
            // Quick-access rows (built-in links and pins) reorder inside the
            // section; navigation waits for the release so a press can
            // become a drag.
            s->pinDragPending = true;
            s->pinDragActive = false;
            s->pinDragStartPt = POINT{ mx, my };
            s->pinDragPath = hit.path;
            s->pinDragKey = std::move(qa_row_key);
            s->pinDragRun = hit.index;
            s->pinDragToIndex = -1;
            s->pinGapVisible = false;
            s->pinGapLineY = 0.0f;
            SetCapture(hwnd);
        } else if (IsSidebarTagPath(hit.path)) {
            // Tags defer navigation to release too: a press may become the
            // same reorder drag as the quick-access rows above.
            s->pinDragPending = true;
            s->pinDragActive = false;
            s->pinDragStartPt = POINT{ mx, my };
            s->pinDragPath = hit.path;
            s->pinDragKey.clear();
            s->pinDragRun = hit.index;
            s->pinDragToIndex = -1;
            s->pinGapVisible = false;
            s->pinGapLineY = 0.0f;
            SetCapture(hwnd);
        } else if (const auto* row = WorkspacePaneRow(vm, hit)) {
            ResetSidebarPinDrag(*s);
            s->workspacePaneDragParent = row->workspace_parent_index;
            s->workspacePaneDragFrom = row->workspace_child_number - 1;
            s->pinDragPending = true;
            s->pinDragStartPt = POINT{mx, my};
            s->pinDragPath = hit.path;
            s->pinDragRun = hit.index;
            SetCapture(hwnd);
        } else if (hit.path.starts_with(L"pulse:workspace:")) {
            s->pinDragPending = true;
            s->pinDragActive = false;
            s->pinDragStartPt = POINT{mx, my};
            s->pinDragPath = hit.path;
            s->pinDragKey.clear();
            s->pinDragRun = hit.index;
            s->pinDragToIndex = -1;
            s->pinGapVisible = false;
            SetCapture(hwnd);
        } else if (!hit.path.empty()) {
            OpenSidebarPath(*s, hit.path);  // 磁盘 / 网络位置 / 云盘 / 已保存的搜索
        }
        return true;
    }
    return false;
}

} // namespace pulse
